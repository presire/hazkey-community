/**
 * @file hazkey_state_test.cpp
 * @brief IBusフロントエンドの候補インデックス計算のテスト
 *
 * fcitx5-hazkey/src/hazkey_candidate_selection_test.cppのIBus側対応版:
 * IBusLookupTableはページ内選択インデックス (数字キーと候補クリック) で候補を持ち、一方サーバのprefix-complete RPCは全体インデックスを受け取る
 * HazkeyState::pageLocalToGlobalIndex()は、candidateKeyEvent()とcandidateClickedGlobal()が使用する単一の純粋な写像である
 *
 * IBusデーモン、エンジンインスタンス、hazkey-serverは不要:
 * 純粋なstatic写像だけを実行するため、実行中のセッションを妨げることはない
 * 周辺テキストの配線テストと転送の対応付けテストだけは、一時ディレクトリの模擬サーバに接続する (XDG_RUNTIME_DIRを差し替える)
 * 転送の対応付けテストは、IBusデーモンの代わりにsocketpairのピア間D-Bus接続へ実際のIBusEngineを置く
 */
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>
#include "hazkey_frontend.h"
#include "hazkey_frontend_hooks.h"
#include "hazkey_candidate_selection.h"
#include "hazkey_state.h"
#include "live_convert_mode.h"
#include "serial_task_executor.h"

namespace {

using hazkey::ibus::HazkeyFrontend;
using hazkey::ibus::HazkeyState;

/** @brief テンキーの入力方法の既定値 (素通し) */
constexpr hazkey::config::Profile::KeypadInputMode kPassthrough =
    hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;


/**
 * @brief ページ内位置から全体位置への写像を、通常・suggest・最終ページ・不正入力で検証する
 *
 * 13候補を5件ずつ表示する前提でページ0/1/最終部分ページを確認し、非suggestの10件では[0]が
 * 10件目を選ばないこと、1ページに収まるsuggestの形状、不正な入力の拒否も同じ表で確認する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testMultiPageResolution() {
    struct PageCase {
        int pageSize;
        int total;
        int cursor;
        int local;
        int expected;
    };
    const PageCase cases[] = {
        // 13候補を5件ずつ (ページは 5/5/3件)
        {5, 13, 0, 0, 0},   {5, 13, 0, 4, 4},   {5, 13, 0, 5, -1},
        {5, 13, 7, 0, 5},   {5, 13, 7, 2, 7},   {5, 13, 7, 4, 9},  {5, 13, 7, 5, -1},
        {5, 13, 12, 0, 10}, {5, 13, 12, 2, 12}, {5, 13, 12, 3, -1},
        {5, 13, 13, 0, -1},
        // 非suggest (page_size 9) の10件では、[0] (ページ内9) が10件目を選ばない
        {9, 10, 0, 8, 8},   {9, 10, 0, 9, -1},  {9, 10, 9, 0, 9},  {9, 10, 9, 1, -1},
        // 1ページにちょうど収まるsuggest (page_size 3)
        {3, 3, 0, 2, 2},    {3, 3, 0, 3, -1},
        // 不正な寸法・カーソル・位置は折り返さず拒否する
        {0, 5, 0, 0, -1},   {-1, 5, 0, 0, -1},  {5, 0, 0, 0, -1},  {5, -1, 0, 0, -1},
        {5, 5, -1, 0, -1},  {5, 5, 0, -1, -1},
    };
    for (const auto& c : cases) {
        assert(HazkeyState::pageLocalToGlobalIndex(
                   c.pageSize, c.total, c.cursor, c.local) == c.expected);
    }
    assert(hazkey::ibus::clampCandidatePageSize(0) == 1);
    assert(hazkey::ibus::clampCandidatePageSize(10) == 10);
    assert(hazkey::ibus::clampCandidatePageSize(16) ==
           hazkey::ibus::kCandidateSelectionLabelCount);
    const int clampedPageSize = hazkey::ibus::clampCandidatePageSize(16);
    assert(HazkeyState::pageLocalToGlobalIndex(clampedPageSize, 20, 0, 9) == 9);
    assert(HazkeyState::pageLocalToGlobalIndex(clampedPageSize, 20, 0, 10) == -1);
    std::cout << "[PASS] page-local -> global resolution\n";
}

/**
 * @brief ライブ変換トグルが直前のONモードを記憶・復元することを検証する
 *
 * OFFへのトグルで現在のONモードを記憶し、ONへのトグルで記憶したモードを復元する
 * ALWAYSはFOR_MULTIPLE_CHARSとは独立に復元される
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLiveConvertModeTransition() {
    using M = hazkey::config::Profile_AutoConvertMode;
    using hazkey::ibus::computeNextAutoConvertMode;
    struct Case {
        M current;
        M rememberedBefore;
        M expectedNext;
        M expectedRemembered;
    };
    const Case cases[] = {
        {M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS},
        {M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS},
        {M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS},
    };
    for (const auto& c : cases) {
        M remembered = c.rememberedBefore;
        assert(computeNextAutoConvertMode(c.current, remembered) == c.expectedNext);
        assert(remembered == c.expectedRemembered);
    }
    std::cout << "[PASS] live-convert mode toggle transition\n";
}

/**
 * @brief Fcitx 5形式ホットキー文字列のパースと照合を検証する
 *
 * 大文字小文字を区別せず、Mod4はSuperへ畳み、モディファイアは完全一致で比較する
 * 空のプロファイル値は既定文字列へフォールバックし、不正なspecは決して一致しない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testHotkeyParsingAndMatching() {
    const auto live = HazkeyState::parseHotkey("Control+Shift+L", "F5");
    assert(live.keyval == IBUS_KEY_l);
    assert(live.modifiers == (IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK, live));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_L, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK, live));
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_CONTROL_MASK, live));
    assert(!HazkeyState::hotkeyMatches(
        IBUS_KEY_l, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK | IBUS_MOD1_MASK, live));
    // ロックキーは無視する
    assert(HazkeyState::hotkeyMatches(
        IBUS_KEY_l, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK | IBUS_LOCK_MASK, live));

    // 空のプロファイル値は既定文字列へフォールバックする
    const auto accept = HazkeyState::parseHotkey("", "F5");
    assert(accept.keyval == IBUS_KEY_F5);
    assert(accept.modifiers == 0);
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_F5, 0, accept));
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_F4, 0, accept));

    const auto zenzai = HazkeyState::parseHotkey("Control+Alt+Z", "F5");
    assert(zenzai.modifiers == (IBUS_CONTROL_MASK | IBUS_MOD1_MASK));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_z, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, zenzai));

    // クライアントがSUPERと報告してもMod4と報告してもSuperに一致する
    const auto super = HazkeyState::parseHotkey("Super+L", "F5");
    assert(super.modifiers == IBUS_SUPER_MASK);
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_MOD4_MASK, super));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_SUPER_MASK, super));

    // モディファイアトークンとkeysymの別名を解決する
    const auto lower = HazkeyState::parseHotkey("ctrl+shift+l", "F5");
    assert(lower.keyval == IBUS_KEY_l);
    assert(lower.modifiers == (IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
    assert(HazkeyState::parseHotkey("Space", "F5").keyval == IBUS_KEY_space);
    assert(HazkeyState::parseHotkey("PgUp", "F5").keyval == IBUS_KEY_Page_Up);
    assert(HazkeyState::parseHotkey("Esc", "F5").keyval == IBUS_KEY_Escape);
    const auto meta = HazkeyState::parseHotkey("Meta+L", "F5");
    assert(meta.modifiers == IBUS_META_MASK);
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_META_MASK, meta));

    // 不明トークン・キー2つ以上・キー欠落・パース不能は決して一致しないspecを作る
    assert(HazkeyState::parseHotkey("Bogus+L", "F5").keyval == 0);
    assert(HazkeyState::parseHotkey("L+M", "F5").keyval == 0);
    assert(HazkeyState::parseHotkey("Control+Shift", "F5").keyval == 0);
    const auto unset = HazkeyState::parseHotkey("", "");
    assert(unset.keyval == 0);
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_l, 0, unset));

    std::cout << "[PASS] hotkey parse/match\n";
}

/**
 * @brief 候補数字キーの写像を主キー・テンキー・修飾・ナビゲーションで検証する
 *
 * ページ内index 0..9を主キーとテンキーの両方で解決し、NumLockとCapsLockとリピートと
 * XKBグループのビットは無視する
 * Shift/Ctrl/Alt/Super/Mod5/Mod3付きと、KP_End/KP_Home等のナビゲーションkeysymは対象外
 * あわせてFcitxのisAltDigitKeyEvent()に対応する[Alt]+数字の判定表も検証し、
 * [Alt]+[1]..[9]だけを選択とし[Alt]+[0]や他のモディファイア付きは選択にしない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testCandidateDigitIndex() {
    for (int index = 0; index < 10; ++index) {
        const guint topRowKey = index == 9
                                    ? IBUS_KEY_0
                                    : IBUS_KEY_1 + static_cast<guint>(index);
        const guint keypadKey = index == 9
                                    ? IBUS_KEY_KP_0
                                    : IBUS_KEY_KP_1 + static_cast<guint>(index);
        const std::optional<int> expected{index};
        assert(HazkeyState::candidateDigitIndex(topRowKey, 0) == expected);
        assert(HazkeyState::candidateDigitIndex(keypadKey, 0) == expected);
    }
    assert(HazkeyState::candidateDigitIndex(
               IBUS_KEY_KP_2, IBUS_MOD2_MASK | IBUS_LOCK_MASK) == 1);
    assert(HazkeyState::candidateDigitIndex(IBUS_KEY_3, 1u << 13) == 2);
    assert(!HazkeyState::candidateDigitIndex(IBUS_KEY_KP_End, 0));
    assert(!HazkeyState::candidateDigitIndex(IBUS_KEY_KP_Home, 0));
    for (const guint modifier : {IBUS_SHIFT_MASK, IBUS_CONTROL_MASK,
                                 IBUS_MOD3_MASK, IBUS_MOD4_MASK, IBUS_MOD5_MASK}) {
        assert(!HazkeyState::candidateDigitIndex(IBUS_KEY_1, modifier));
        assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, modifier));
    }

    struct AltDigitCase {
        guint keyval;
        guint state;
        bool expected;
    };
    const AltDigitCase altCases[] = {
        {IBUS_KEY_1, IBUS_MOD1_MASK, true},
        {IBUS_KEY_9, IBUS_MOD1_MASK, true},
        {IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_LOCK_MASK, true},
        {IBUS_KEY_0, IBUS_MOD1_MASK, false},
        {IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_SHIFT_MASK, false},
        {IBUS_KEY_1, 0, false},
        {IBUS_KEY_a, IBUS_MOD1_MASK, false},
        {IBUS_KEY_1, IBUS_MOD4_MASK, false},
        {IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_MOD5_MASK, false},
        {IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_MOD3_MASK, false},
    };
    for (const auto& c : altCases) {
        assert(HazkeyState::isAltDigitKey(c.keyval, c.state) == c.expected);
    }
    for (guint k = IBUS_KEY_1; k <= IBUS_KEY_9; ++k) {
        assert(HazkeyState::isAltDigitKey(k, IBUS_MOD1_MASK));
    }
    std::cout << "[PASS] candidate digit key mapping\n";
}

/**
 * @brief [Ctrl]と[U] / [I] / [O] / [P] / [T]の直接変換ショートカット判定を検証する
 *
 * [Ctrl]のみを対象とし、大文字小文字を区別せず、ロックキーは無視する
 * [Ctrl]+[Shift] / [Alt]やモディファイア無し、Mod5 / Mod3付きは対象外
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testDirectConversionShortcut() {
    const guint shortcuts[] = {IBUS_KEY_u, IBUS_KEY_i, IBUS_KEY_o, IBUS_KEY_p, IBUS_KEY_t};
    for (guint k : shortcuts) {
        assert(HazkeyState::isDirectConversionShortcut(k, IBUS_CONTROL_MASK));
        assert(HazkeyState::isDirectConversionShortcut(k - 'a' + 'A', IBUS_CONTROL_MASK));
    }
    assert(!HazkeyState::isDirectConversionShortcut(
        IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(
        IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, 0));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_MOD1_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_x, IBUS_CONTROL_MASK));
    assert(HazkeyState::isDirectConversionShortcut(
        IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_LOCK_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(
        IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD5_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(
        IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD3_MASK));
    std::cout << "[PASS] Ctrl direct-conversion shortcut predicate\n";
}

/**
 * @brief AuxUpとAuxDownの単一補助テキスト枠への結合を検証する
 *
 * 既存のフォーカス中表示"[n/total] Deletable"はバイト単位で同一に保ち、
 * 空の生ひらがなAuxUpはAuxDownの前に先行スペースを残さない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testAuxiliaryTextJoin() {
    assert(HazkeyState::joinAuxiliaryText("[1/3]", "Deletable") == "[1/3] Deletable");
    assert(HazkeyState::joinAuxiliaryText("あい", "[Press Tab to Select]") ==
           "あい [Press Tab to Select]");
    assert(HazkeyState::joinAuxiliaryText("", "[Press Tab to Select]") ==
           "[Press Tab to Select]");
    assert(HazkeyState::joinAuxiliaryText("", "[Direct Input]") == "[Direct Input]");
    assert(HazkeyState::joinAuxiliaryText("あい", "") == "あい");
    assert(HazkeyState::joinAuxiliaryText("", "") == "");
    std::cout << "[PASS] auxiliary text join (no leading space when empty)\n";
}

/**
 * @brief Shift単体と[Alt]+[Shift]のSpace/Tab無操作の判定を1表で検証する
 *
 * Shift単体はSHIFTビットの有無を問わずロックキーを無視し、他のモディファイアやMod4 / Mod5 / Mod3は単体でない
 * [Alt]+[Shift]ではSpace/Tab/ISO_Left_Tabだけを消費し、モディファイア不足や余分な付加、対象外キーは消費しない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testModifierPredicates() {
    struct LoneShiftCase {
        guint state;
        bool expected;
        const char* name;
    };
    const LoneShiftCase shiftCases[] = {
        {IBUS_SHIFT_MASK, true, "Shift"},
        {0, true, "Shift reported with the pre-Shift state"},
        {IBUS_SHIFT_MASK | IBUS_LOCK_MASK, true, "Lock is ignored"},
        {IBUS_CONTROL_MASK, false, "Control"},
        {IBUS_CONTROL_MASK | IBUS_SHIFT_MASK, false, "Control+Shift"},
        {IBUS_MOD1_MASK, false, "Alt"},
        {IBUS_MOD1_MASK | IBUS_SHIFT_MASK, false, "Alt+Shift"},
        {IBUS_SUPER_MASK, false, "Super"},
        {IBUS_META_MASK, false, "Meta"},
        {IBUS_MOD4_MASK, false, "Mod4 folds to Super"},
        {IBUS_SHIFT_MASK | IBUS_MOD5_MASK, false, "AltGr"},
        {IBUS_SHIFT_MASK | IBUS_MOD3_MASK, false, "Mod3"},
    };
    for (const auto& c : shiftCases) {
        assert(hazkey::ibus::isLoneShiftModifierState(c.state) == c.expected);
    }

    struct AltShiftCase {
        guint keyval;
        guint state;
        bool expected;
        const char* name;
    };
    const guint altShift = IBUS_MOD1_MASK | IBUS_SHIFT_MASK;
    const AltShiftCase altShiftCases[] = {
        {IBUS_KEY_space, altShift, true, "Space"},
        {IBUS_KEY_Tab, altShift, true, "Tab"},
        {IBUS_KEY_ISO_Left_Tab, altShift, true, "ISO_Left_Tab"},
        {IBUS_KEY_ISO_Left_Tab, IBUS_SHIFT_MASK, false, "Shift+Tab without Alt"},
        {IBUS_KEY_space, altShift | IBUS_CONTROL_MASK, false, "extra Control"},
        {IBUS_KEY_Tab, altShift | IBUS_SUPER_MASK, false, "extra Super"},
        {IBUS_KEY_space, altShift | IBUS_MOD5_MASK, false, "extra Mod5"},
        {IBUS_KEY_Return, altShift, false, "Return"},
    };
    for (const auto& c : altShiftCases) {
        assert(HazkeyState::isAltShiftSpaceOrTab(c.keyval, c.state) == c.expected);
    }
    std::cout << "[PASS] modifier predicates\n";
}

/**
 * @brief 秘匿入力のContentType判定を検証する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testSecureInputContentType() {
#if IBUS_CHECK_VERSION(1, 5, 4)
    assert(HazkeyFrontend::isSecureInputContentType(IBUS_INPUT_PURPOSE_PASSWORD, 0));
    assert(HazkeyFrontend::isSecureInputContentType(IBUS_INPUT_PURPOSE_PIN, 0));
#endif
#if IBUS_CHECK_VERSION(1, 5, 26)
    assert(HazkeyFrontend::isSecureInputContentType(0, IBUS_INPUT_HINT_PRIVATE));
#endif
    assert(!HazkeyFrontend::isSecureInputContentType(0, 0));
    std::cout << "[PASS] secure input content-type decision\n";
}

/**
 * @brief IBusケーパビリティの利用可否ゲートを検証する
 *
 * set_capabilitiesを呼ばないレガシークライアントは全capabilityありとして扱う
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testCapabilityAvailability() {
    assert(HazkeyState::capabilityIsAvailable(0, false, IBUS_CAP_SURROUNDING_TEXT));
    assert(HazkeyState::capabilityIsAvailable(
        IBUS_CAP_SURROUNDING_TEXT, true, IBUS_CAP_SURROUNDING_TEXT));
    assert(!HazkeyState::capabilityIsAvailable(
        IBUS_CAP_PREEDIT_TEXT, true, IBUS_CAP_SURROUNDING_TEXT));
    std::cout << "[PASS] capability availability gate\n";
}

/**
 * @brief roundがFALSEのIBus候補テーブル移動と等価な純粋計算を検証する
 *
 * カーソルは末尾で折り返し、最終ページ上ではそのページ先頭に留まる
 * prevPageは1ページ分引いてからそのページ先頭へ正規化する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLookupPageArithmetic() {
    assert(HazkeyState::advanceCursorIndex(0, 3) == 1);
    assert(HazkeyState::advanceCursorIndex(2, 3) == 0);
    assert(HazkeyState::advanceCursorIndex(-1, 3) == 0);
    assert(HazkeyState::advanceCursorIndex(0, 0) == 0);
    assert(HazkeyState::backCursorIndex(0, 3) == 2);
    assert(HazkeyState::backCursorIndex(2, 3) == 1);
    assert(HazkeyState::backCursorIndex(-1, 3) == 0);

    assert(HazkeyState::nextPageStart(0, 5, 13) == 5);
    assert(HazkeyState::nextPageStart(4, 5, 13) == 5);
    assert(HazkeyState::nextPageStart(7, 5, 13) == 10);
    assert(HazkeyState::nextPageStart(12, 5, 13) == 10);
    assert(HazkeyState::prevPageStart(12, 5) == 5);
    assert(HazkeyState::prevPageStart(7, 5) == 0);
    assert(HazkeyState::prevPageStart(3, 5) == 0);
    std::cout << "[PASS] lookup page/cursor arithmetic\n";
}

/**
 * @brief 同期的消費判定を待機・組成・候補・カナ種切替・Home/End・テンキー・確定取消の1表で検証する
 *
 * ワーカーが後で転送するキーにTRUEを返してもよいが、組成や候補が所有するキーにFALSEを返してはならない
 * 候補モードは移動と確定キーをControl分岐より先に扱い、プロファイル読み込み前はモディファイア付きを暫定消費する
 * カナ種切替は再割当・無効化後も組成中と候補選択中の[無変換]を消費し、テンキーは未入力時の設定別分岐と修飾素通しに従う
 * 確定取消は取消窓保持中のアイドル時だけ投機的に消費する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testConsumeDecision() {
    using hazkey::config::Profile;
    HazkeyFrontend::DecisionInput idle;
    idle.profileLoaded = true;
    idle.liveConvert = HazkeyState::parseHotkey("", "Control+Shift+L");
    idle.zenzaiToggle = HazkeyState::parseHotkey("", "Control+Alt+Z");
    idle.acceptPrediction = HazkeyState::parseHotkey("", "F5");
    idle.unpinCandidate = HazkeyState::parseHotkey("", "Shift+F5");
    idle.deleteLearning = HazkeyState::parseHotkey("", "Control+D");
    idle.kanaCycle = HazkeyState::parseHotkey("", "Muhenkan");
    idle.fullwidthDirect = HazkeyState::parseHotkey("", "Shift+Muhenkan");
    idle.undoCommit = HazkeyState::parseHotkey("", "Control+Alt+U");
    assert(idle.kanaCycle.keyval == IBUS_KEY_Muhenkan);
    assert(idle.kanaCycle.modifiers == 0);

    auto composing = idle;
    composing.composing = true;
    auto candidate = idle;
    candidate.listFocused = true;
    // 全角の直接入力の切替は全体トグルとして常に消費し、無効なら未入力時はアプリへ渡す
    for (const auto& input : {idle, composing, candidate}) {
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan,
                                                IBUS_SHIFT_MASK, input) == TRUE);
    }
    auto disabledFullwidth = idle;
    disabledFullwidth.fullwidthDirect = {};
    assert(HazkeyFrontend::decideConsumeKey(
               IBUS_KEY_Muhenkan, IBUS_SHIFT_MASK, disabledFullwidth) == FALSE);
    HazkeyFrontend::DecisionInput unloaded;
    auto unloadedHalf = unloaded;
    unloadedHalf.keypadInputMode = Profile::KEYPAD_INPUT_HALFWIDTH;

    auto idleHalf = idle;
    idleHalf.keypadInputMode = Profile::KEYPAD_INPUT_HALFWIDTH;
    auto idleFull = idle;
    idleFull.keypadInputMode = Profile::KEYPAD_INPUT_FULLWIDTH;
    auto idleUnspecified = idle;
    idleUnspecified.keypadInputMode = Profile::KEYPAD_INPUT_MODE_UNSPECIFIED;
    auto composingHalf = composing;
    composingHalf.keypadInputMode = Profile::KEYPAD_INPUT_HALFWIDTH;
    auto composingFull = composing;
    composingFull.keypadInputMode = Profile::KEYPAD_INPUT_FULLWIDTH;
    auto candidateHalf = candidate;
    candidateHalf.keypadInputMode = Profile::KEYPAD_INPUT_HALFWIDTH;
    auto candidateFull = candidate;
    candidateFull.keypadInputMode = Profile::KEYPAD_INPUT_FULLWIDTH;

    // 固定ホットキーは、組成中のみ消費する
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, 0, candidate) == TRUE);
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, 0, composing) == TRUE);
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, 0, idle) == FALSE);

    // 解除ホットキーも組成中のみ消費し、無効時はアプリケーションへ渡す
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, IBUS_SHIFT_MASK, candidate) == TRUE);
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, IBUS_SHIFT_MASK, composing) == TRUE);
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, IBUS_SHIFT_MASK, idle) == FALSE);
    for (auto in : {composing, candidate}) {
        in.unpinCandidate = HazkeyState::HotkeySpec{};
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F5, IBUS_SHIFT_MASK, in) == FALSE);
        // [Ctrl]を含む割り当ては、修飾キーの透過より先に判定する
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, in) == FALSE);
        in.unpinCandidate = HazkeyState::parseHotkey("Control+K", "Shift+F5");
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, in) == TRUE);
    }

    auto undoIdle = idle;
    undoIdle.hasPendingUndo = true;
    auto undoComposing = composing;
    undoComposing.hasPendingUndo = true;
    auto undoCandidate = candidate;
    undoCandidate.hasPendingUndo = true;
    auto undoDisabled = undoIdle;
    undoDisabled.undoCommit = HazkeyState::HotkeySpec{};

    struct ConsumeCase {
        const char* name;
        guint keyval;
        guint state;
        const HazkeyFrontend::DecisionInput* input;
        bool expected;
    };
    const ConsumeCase cases[] = {
        {"printable is owned while idle", IBUS_KEY_a, 0, &idle, true},
        {"space is owned while idle", IBUS_KEY_space, 0, &idle, true},
        {"Return is forwarded while idle", IBUS_KEY_Return, 0, &idle, false},
        {"Escape is forwarded while idle", IBUS_KEY_Escape, 0, &idle, false},
        {"Left is forwarded while idle", IBUS_KEY_Left, 0, &idle, false},
        {"Right is forwarded while idle", IBUS_KEY_Right, 0, &idle, false},
        {"release is forwarded", IBUS_KEY_a, IBUS_RELEASE_MASK, &idle, false},
        {"lone Shift is forwarded", IBUS_KEY_Shift_L, 0, &idle, false},
        {"non-shortcut Ctrl is forwarded", IBUS_KEY_c, IBUS_CONTROL_MASK, &idle, false},
        {"Alt+digit without composition", IBUS_KEY_1, IBUS_MOD1_MASK, &idle, false},
        {"Muhenkan is forwarded while idle", IBUS_KEY_Muhenkan, 0, &idle, false},
        {"Return while composing", IBUS_KEY_Return, 0, &composing, true},
        {"Escape while composing", IBUS_KEY_Escape, 0, &composing, true},
        {"Ctrl+u while composing", IBUS_KEY_u, IBUS_CONTROL_MASK, &composing, true},
        {"Alt+digit while composing", IBUS_KEY_1, IBUS_MOD1_MASK, &composing, true},
        {"Left while composing", IBUS_KEY_Left, 0, &composing, true},
        {"Right while composing", IBUS_KEY_Right, 0, &composing, true},
        {"Home while composing", IBUS_KEY_Home, 0, &composing, true},
        {"End while composing", IBUS_KEY_End, 0, &composing, true},
        {"keypad Home while composing", IBUS_KEY_KP_Home, 0, &composing, true},
        {"keypad End while composing", IBUS_KEY_KP_End, 0, &composing, true},
        {"Ctrl+Home while composing", IBUS_KEY_Home, IBUS_CONTROL_MASK, &composing, false},
        {"Muhenkan while composing", IBUS_KEY_Muhenkan, 0, &composing, true},
        {"Ctrl+d while candidate focused", IBUS_KEY_d, IBUS_CONTROL_MASK, &candidate, true},
        {"digit while candidate focused", IBUS_KEY_3, 0, &candidate, true},
        {"zero while candidate focused", IBUS_KEY_0, 0, &candidate, true},
        {"keypad digit while candidate focused", IBUS_KEY_KP_1, 0, &candidate, true},
        {"keypad zero with NumLock", IBUS_KEY_KP_0, IBUS_MOD2_MASK, &candidate, true},
        {"keypad navigation is forwarded", IBUS_KEY_KP_End, 0, &candidate, false},
        {"Ctrl+keypad digit is forwarded", IBUS_KEY_KP_1, IBUS_CONTROL_MASK, &candidate, false},
        {"Ctrl+Return while candidate focused", IBUS_KEY_Return, IBUS_CONTROL_MASK, &candidate, true},
        {"Ctrl+F6 while candidate focused", IBUS_KEY_F6, IBUS_CONTROL_MASK, &candidate, true},
        {"Ctrl+letter while candidate focused", IBUS_KEY_x, IBUS_CONTROL_MASK, &candidate, false},
        {"Alt+letter while candidate focused", IBUS_KEY_x, IBUS_MOD1_MASK, &candidate, false},
        {"Muhenkan while candidate focused", IBUS_KEY_Muhenkan, 0, &candidate, true},
        {"Ctrl+h is forwarded while idle", IBUS_KEY_h, IBUS_CONTROL_MASK, &idle, false},
        {"Ctrl+BackSpace is forwarded while idle", IBUS_KEY_BackSpace, IBUS_CONTROL_MASK, &idle, false},
        {"Ctrl+h while composing", IBUS_KEY_h, IBUS_CONTROL_MASK, &composing, true},
        {"Ctrl+BackSpace while composing", IBUS_KEY_BackSpace, IBUS_CONTROL_MASK, &composing, true},
        {"Ctrl+Shift+BackSpace is forwarded while composing", IBUS_KEY_BackSpace,
         IBUS_CONTROL_MASK | IBUS_SHIFT_MASK, &composing, false},
        {"Ctrl+h while candidate focused", IBUS_KEY_h, IBUS_CONTROL_MASK, &candidate, true},
        // テンキー: 未入力時は読込済みの半角・全角だけ消費し、組成中・候補の選択中は修飾なし全設定で消費する
        {"keypad char forwarded when idle passthrough", IBUS_KEY_KP_Add, 0, &idle, false},
        {"keypad char with NumLock forwarded when idle passthrough", IBUS_KEY_KP_Add, IBUS_MOD2_MASK, &idle, false},
        {"keypad digit forwarded when idle passthrough", IBUS_KEY_KP_3, 0, &idle, false},
        {"keypad char forwarded when idle unspecified", IBUS_KEY_KP_Add, 0, &idleUnspecified, false},
        {"keypad char forwarded before profile load", IBUS_KEY_KP_Add, 0, &unloadedHalf, false},
        {"Ctrl+keypad consumed speculatively before profile load", IBUS_KEY_KP_Add, IBUS_CONTROL_MASK, &unloaded, true},
        {"Alt+keypad consumed speculatively before profile load", IBUS_KEY_KP_Add, IBUS_MOD1_MASK, &unloaded, true},
        {"Super+keypad consumed speculatively before profile load", IBUS_KEY_KP_Add, IBUS_SUPER_MASK, &unloaded, true},
        {"Shift+keypad forwarded before profile load", IBUS_KEY_KP_Add, IBUS_SHIFT_MASK, &unloaded, false},
        {"Mod5+keypad forwarded before profile load", IBUS_KEY_KP_Add, IBUS_MOD5_MASK, &unloaded, false},
        {"keypad char owned when idle halfwidth", IBUS_KEY_KP_Add, 0, &idleHalf, true},
        {"keypad char with NumLock owned when idle halfwidth", IBUS_KEY_KP_Add, IBUS_MOD2_MASK, &idleHalf, true},
        {"keypad char with Lock owned when idle halfwidth", IBUS_KEY_KP_Add, IBUS_LOCK_MASK, &idleHalf, true},
        {"keypad digit owned when idle halfwidth", IBUS_KEY_KP_3, 0, &idleHalf, true},
        {"keypad char owned when idle fullwidth", IBUS_KEY_KP_Decimal, 0, &idleFull, true},
        {"keypad release forwarded in halfwidth", IBUS_KEY_KP_Add, IBUS_RELEASE_MASK, &idleHalf, false},
        {"Ctrl+keypad forwarded when idle halfwidth", IBUS_KEY_KP_Add, IBUS_CONTROL_MASK, &idleHalf, false},
        {"Alt+keypad forwarded when idle halfwidth", IBUS_KEY_KP_Add, IBUS_MOD1_MASK, &idleHalf, false},
        {"Super+keypad forwarded when idle halfwidth", IBUS_KEY_KP_Add, IBUS_SUPER_MASK, &idleHalf, false},
        {"Shift+keypad forwarded when idle halfwidth", IBUS_KEY_KP_Add, IBUS_SHIFT_MASK, &idleHalf, false},
        {"Mod5+keypad forwarded when idle halfwidth", IBUS_KEY_KP_Add, IBUS_MOD5_MASK, &idleHalf, false},
        {"keypad End forwarded when idle halfwidth", IBUS_KEY_KP_End, 0, &idleHalf, false},
        {"keypad Enter forwarded when idle halfwidth", IBUS_KEY_KP_Enter, 0, &idleHalf, false},
        {"keypad char owned while composing passthrough", IBUS_KEY_KP_Add, 0, &composing, true},
        {"keypad digit owned while composing passthrough", IBUS_KEY_KP_3, 0, &composing, true},
        {"keypad Enter owned while composing passthrough", IBUS_KEY_KP_Enter, 0, &composing, true},
        {"keypad char owned while composing halfwidth", IBUS_KEY_KP_Add, 0, &composingHalf, true},
        {"keypad char owned while composing fullwidth", IBUS_KEY_KP_Separator, 0, &composingFull, true},
        {"Shift+keypad forwarded while composing halfwidth", IBUS_KEY_KP_Add, IBUS_SHIFT_MASK, &composingHalf, false},
        {"Ctrl+keypad forwarded while composing halfwidth", IBUS_KEY_KP_Add, IBUS_CONTROL_MASK, &composingHalf, false},
        {"Mod5+keypad forwarded while composing fullwidth", IBUS_KEY_KP_Separator, IBUS_MOD5_MASK, &composingFull, false},
        {"keypad non-digit owned while candidate focused passthrough", IBUS_KEY_KP_Add, 0, &candidate, true},
        {"keypad Enter owned while candidate focused passthrough", IBUS_KEY_KP_Enter, 0, &candidate, true},
        {"keypad non-digit owned while candidate focused halfwidth", IBUS_KEY_KP_Add, 0, &candidateHalf, true},
        {"keypad non-digit owned while candidate focused fullwidth", IBUS_KEY_KP_Decimal, 0, &candidateFull, true},
        {"Shift+keypad digit forwarded while candidate focused", IBUS_KEY_KP_1, IBUS_SHIFT_MASK, &candidateHalf, false},
        {"Shift+keypad non-digit forwarded while candidate focused", IBUS_KEY_KP_Add, IBUS_SHIFT_MASK, &candidate, false},
        {"Mod5+keypad forwarded while candidate focused", IBUS_KEY_KP_Add, IBUS_MOD5_MASK, &candidateFull, false},
        // 確定取消: 取消窓保持中のアイドル時だけ消費する
        {"undo commit forwarded without pending window", IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, &idle, false},
        {"undo commit consumed while idle with pending window", IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, &undoIdle, true},
        {"undo commit forwarded while composing", IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, &undoComposing, false},
        {"undo commit forwarded while candidate focused", IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, &undoCandidate, false},
        {"undo commit forwarded when disabled", IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, &undoDisabled, false},
    };
    for (const auto& c : cases) {
        assert(HazkeyFrontend::decideConsumeKey(c.keyval, c.state, *c.input) == c.expected);
    }

    // 修飾なし・修飾付きのテンキー判定はcandidateDigitIndex()と同じ規則に従う
    assert(HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_KP_Add, 0));
    assert(HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_MOD2_MASK | IBUS_LOCK_MASK));
    assert(!HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_SHIFT_MASK));
    assert(!HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_MOD5_MASK));
    assert(!HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_MOD4_MASK));
    assert(!HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_plus, 0));
    assert(!HazkeyState::isUnmodifiedKeypadCharKey(IBUS_KEY_KP_Enter, 0));
    assert(!HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_Add, 0));
    assert(!HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_MOD2_MASK | IBUS_LOCK_MASK));
    assert(HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_SHIFT_MASK));
    assert(HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_1, IBUS_SHIFT_MASK));
    assert(HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_CONTROL_MASK));
    assert(HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_Add, IBUS_MOD5_MASK));
    assert(!HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_plus, IBUS_SHIFT_MASK));
    assert(!HazkeyState::isModifiedKeypadCharKey(IBUS_KEY_KP_Enter, IBUS_SHIFT_MASK));

    // プロファイル読み込み前は、モディファイア付きの組み合わせを暫定的に消費する
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_c, IBUS_CONTROL_MASK, unloaded));

    // カナ種切替を[Ctrl]+[K]へ再割当した場合と無効にした場合
    const auto rebound = HazkeyState::parseHotkey("Control+K", "Muhenkan");
    auto reboundIdle = idle;
    auto reboundComposing = composing;
    auto reboundCandidate = candidate;
    for (auto* in : {&reboundIdle, &reboundComposing, &reboundCandidate}) {
        in->kanaCycle = rebound;
    }
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, reboundIdle));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, reboundComposing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, reboundCandidate));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, reboundComposing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, reboundCandidate));

    auto disabledComposing = composing;
    disabledComposing.kanaCycle = HazkeyState::HotkeySpec{};
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, disabledComposing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, disabledComposing));
    std::cout << "[PASS] synchronous consume decision\n";
}

/**
 * @brief 未処理キーの転送時における押下とリリースの対付けを検証する
 *
 * ワーカーが処理しなかった押下は転送して覚え、対応するリリースと対にできる
 * IMEが消費した押下は転送しないため、そのリリースはアプリケーションへ届く幽霊キー押下にならないよう破棄する
 * 転送した押下の最初のリリースだけを転送し、異なるキーの押下とリリースは独立に対にして無関係なリリースが来ても保留中の押下は残る
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testForwardedKeyPairing() {
    using hazkey::ibus::HazkeyFrontend;

    std::unordered_set<guint> pending;

    // ワーカーが処理しなかった押下は転送して覚え、対応するリリースと対にできる
    assert(HazkeyFrontend::shouldForwardUnhandledKey(false, IBUS_KEY_a, pending));
    assert(pending.count(IBUS_KEY_a) == 1);
    assert(HazkeyFrontend::shouldForwardUnhandledKey(true, IBUS_KEY_a, pending));
    assert(pending.empty());

    // IMEが消費した押下は転送しないため、そのリリースはアプリケーションへ届く
    // 幽霊キー押下にならないよう破棄する (端末に紛れ込むASCIIの退行)
    assert(!HazkeyFrontend::shouldForwardUnhandledKey(true, IBUS_KEY_b, pending));
    assert(pending.empty());

    // 転送した押下の最初のリリースだけを転送する
    assert(HazkeyFrontend::shouldForwardUnhandledKey(false, IBUS_KEY_c, pending));
    assert(HazkeyFrontend::shouldForwardUnhandledKey(true, IBUS_KEY_c, pending));
    assert(!HazkeyFrontend::shouldForwardUnhandledKey(true, IBUS_KEY_c, pending));

    // 異なるキーの押下とリリースは独立に対にし、無関係なリリースが来ても保留中の押下は残る
    assert(HazkeyFrontend::shouldForwardUnhandledKey(false, IBUS_KEY_d, pending));
    assert(HazkeyFrontend::shouldForwardUnhandledKey(false, IBUS_KEY_e, pending));
    assert(HazkeyFrontend::shouldForwardUnhandledKey(true, IBUS_KEY_e, pending));
    assert(pending.count(IBUS_KEY_d) == 1);
    assert(HazkeyFrontend::shouldForwardUnhandledKey(true, IBUS_KEY_d, pending));
    assert(pending.empty());

    std::cout << "[PASS] forwarded key press/release pairing\n";
}

/**
 * @brief 候補テーブルの表示文字列と注記範囲を検証する
 *
 * 訂正候補だけが「表記 + 全角空白2個 + 注記」になり、注記の文字範囲 (UTF-8文字数) が注記部分を指す
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLookupDisplayText() {
    using hazkey::ibus::lookupDisplayText;

    // 通常候補は表記のままで注記なし
    const auto ordinary = lookupDisplayText("しっっぱいした", false, "*[訂正]*");
    assert(ordinary.text == "しっっぱいした");
    assert(ordinary.annotationStart == ordinary.annotationEnd);

    // 訂正候補は全角空白2個と注記を連結し、注記範囲は文字数で数える ("失敗した" 4文字 + 空白2文字 = 6)
    const auto corrected = lookupDisplayText("失敗した", true, "*[訂正]*");
    assert(corrected.text == "失敗した\u3000\u3000*[訂正]*");
    assert(corrected.annotationStart == 6);
    assert(corrected.annotationEnd == 12);

    // ASCIIと多バイト文字の混在でも文字数で数える
    const auto mixed = lookupDisplayText("Aあ", true, "*[Correction]*");
    assert(mixed.text == "Aあ\u3000\u3000*[Correction]*");
    assert(mixed.annotationStart == 4);
    assert(mixed.annotationEnd == 18);

    // 注記が空なら訂正候補でも表記のまま
    const auto emptyAnnotation = lookupDisplayText("失敗した", true, "");
    assert(emptyAnnotation.text == "失敗した");
    assert(emptyAnnotation.annotationStart == emptyAnnotation.annotationEnd);

    // 一覧内の最長の訂正候補 (8桁) に揃える: 「1回」(3桁) は全角空白2個 + EN SPACE で埋めてから間隔を空ける
    const auto aligned = lookupDisplayText("1回", true, "*[訂正]*", 8);
    assert(aligned.text == "1回\u3000\u3000\u2002\u3000\u3000*[訂正]*");
    assert(aligned.annotationStart == 7);
    assert(aligned.annotationEnd == 13);

    // 最長の訂正候補自身と、揃える桁数より長い表記は全角空白2個のみ
    assert(lookupDisplayText("間違える", true, "*[訂正]*", 8).text ==
           "間違える\u3000\u3000*[訂正]*");
    assert(lookupDisplayText("みちがえる", true, "*[訂正]*", 8).text ==
           "みちがえる\u3000\u3000*[訂正]*");

    std::cout << "[PASS] lookup display text and typo correction annotation range\n";
}

/**
 * @brief 周辺テキスト待ちの判定条件をフロントエンド・ワーカーの各表で検証する
 *
 * フロントエンドはスペース・解放・Shift・修飾子付き・組成中・候補焦点中のキーや素通しテンキーで判定を依頼せず、
 * プロファイル読込後は右文脈と周辺テキスト対応の報告がある場合だけ依頼する
 * ワーカーは右文脈または確定取消の要求中・周辺テキスト対応・未固定・未受信の全てを満たす入力可能キーだけを保留し、
 * 修飾付き・素通しテンキーは保留しない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testSurroundingGateConditions() {
    using hazkey::config::Profile;
    using hazkey::ibus::HazkeyFrontend;
    using hazkey::ibus::HazkeyState;

    struct FrontendGateCase {
        guint keyval;
        guint state;
        bool composing;
        bool listFocused;
        bool profileLoaded;
        bool gateHint;
        Profile::KeypadInputMode keypadInputMode;
        bool expected;
    };
    const FrontendGateCase frontendCases[] = {
        // 未組成の入力可能キーは、プロファイル未読込なら設定が不明なため依頼し、読込後はヒントに従う
        {IBUS_KEY_a, 0, false, false, false, false, kPassthrough, true},
        {IBUS_KEY_a, 0, false, false, true, true, kPassthrough, true},
        {IBUS_KEY_a, 0, false, false, true, false, kPassthrough, false},
        // スペース・解放・Shift・修飾子付き・非入力キーは依頼しない
        {IBUS_KEY_space, 0, false, false, true, true, kPassthrough, false},
        {IBUS_KEY_a, IBUS_RELEASE_MASK, false, false, true, true, kPassthrough, false},
        {IBUS_KEY_Shift_L, 0, false, false, true, true, kPassthrough, false},
        {IBUS_KEY_a, IBUS_CONTROL_MASK, false, false, true, true, kPassthrough, false},
        {IBUS_KEY_Return, 0, false, false, true, true, kPassthrough, false},
        // 組成中と候補焦点中は新しい組成ではないため依頼しない
        {IBUS_KEY_a, 0, true, false, true, true, kPassthrough, false},
        {IBUS_KEY_a, 0, false, true, true, true, kPassthrough, false},
        // テンキー: 素通しは依頼せず、半角・全角と未読込は依頼し、修飾付きは全モードで依頼しない
        {IBUS_KEY_KP_1, 0, false, false, true, true, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_1, IBUS_MOD2_MASK, false, false, true, true, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_1, 0, false, false, true, true, Profile::KEYPAD_INPUT_HALFWIDTH, true},
        {IBUS_KEY_KP_Add, 0, false, false, true, true, Profile::KEYPAD_INPUT_FULLWIDTH, true},
        {IBUS_KEY_KP_1, 0, false, false, false, false, Profile::KEYPAD_INPUT_PASSTHROUGH, true},
        {IBUS_KEY_KP_1, IBUS_CONTROL_MASK, false, false, true, true, Profile::KEYPAD_INPUT_HALFWIDTH, false},
        {IBUS_KEY_KP_1, IBUS_SHIFT_MASK, false, false, true, true, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_1, IBUS_SHIFT_MASK, false, false, true, true, Profile::KEYPAD_INPUT_HALFWIDTH, false},
    };
    for (const auto& c : frontendCases) {
        assert(HazkeyFrontend::isSurroundingGateCandidate(
                   c.keyval, c.state, c.composing, c.listFocused,
                   c.profileLoaded, c.gateHint, c.keypadInputMode) ==
               c.expected);
    }

    struct WorkerGateCase {
        guint keyval;
        bool rightContext;
        bool requestForUndo;
        bool surroundingCapable;
        bool frozen;
        bool hasSurroundingText;
        guint state;
        Profile::KeypadInputMode keypadInputMode;
        bool expected;
    };
    const WorkerGateCase workerCases[] = {
        // 全条件を満たすときだけ保留する
        {IBUS_KEY_a, true, false, true, false, false, 0, kPassthrough, true},
        {IBUS_KEY_space, true, false, true, false, false, 0, kPassthrough, false},
        {IBUS_KEY_Return, true, false, true, false, false, 0, kPassthrough, false},
        {IBUS_KEY_a, false, false, true, false, false, 0, kPassthrough, false},
        {IBUS_KEY_a, true, false, false, false, false, 0, kPassthrough, false},
        // 確定直後に退避・復元した固定内容を持つ組成と周辺テキスト受信済みは待たない
        {IBUS_KEY_a, true, false, true, true, false, 0, kPassthrough, false},
        {IBUS_KEY_a, true, false, true, false, true, 0, kPassthrough, false},
        // 右文脈OFFでも確定取消の照合のため要求中なら待つ
        {IBUS_KEY_a, false, true, true, false, false, 0, kPassthrough, true},
        {IBUS_KEY_space, false, true, true, false, false, 0, kPassthrough, false},
        // テンキー: 素通しと未設定と修飾付きは保留せず、半角・全角は保留する
        {IBUS_KEY_KP_1, true, false, true, false, false, 0, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_Divide, true, false, true, false, false, IBUS_MOD2_MASK, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_1, true, false, true, false, false, 0, Profile::KEYPAD_INPUT_MODE_UNSPECIFIED, false},
        {IBUS_KEY_KP_1, true, false, true, false, false, 0, Profile::KEYPAD_INPUT_HALFWIDTH, true},
        {IBUS_KEY_KP_1, true, false, true, false, false, 0, Profile::KEYPAD_INPUT_FULLWIDTH, true},
        {IBUS_KEY_KP_1, true, false, true, false, false, IBUS_SHIFT_MASK, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_1, true, false, true, false, false, IBUS_SHIFT_MASK, Profile::KEYPAD_INPUT_HALFWIDTH, false},
        {IBUS_KEY_KP_1, false, true, true, false, false, 0, Profile::KEYPAD_INPUT_PASSTHROUGH, false},
        {IBUS_KEY_KP_1, false, true, true, false, false, 0, Profile::KEYPAD_INPUT_HALFWIDTH, true},
    };
    for (const auto& c : workerCases) {
        assert(HazkeyState::shouldGateFirstInput(
                   c.keyval, c.rightContext, c.requestForUndo,
                   c.surroundingCapable, c.frozen, c.hasSurroundingText,
                   c.state, c.keypadInputMode) == c.expected);
    }

    std::cout << "[PASS] surrounding gate conditions\n";
}

/**
 * @brief 周辺テキスト待ちの状態遷移と保持キューの順序を検証する
 *
 * 待機中に保持した操作は解決後に到着順で実行され、打ち切り時はキーだけを捨てる
 * 古い世代のワーカー返答と期限タイマは無視され、判定中に届いた周辺テキストは返答時に直ちに解決させる
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testSurroundingGateMachine() {
    using Machine = hazkey::ibus::HazkeyFrontend::SurroundingGateMachine;
    using Phase = Machine::Phase;
    using Action = Machine::CheckAction;

    std::vector<std::string> log;
    auto op = [&log](const std::string& name) {
        return [&log, name] { log.push_back(name); };
    };

    // 待機外の操作は直ちに実行する
    {
        Machine gate;
        gate.submitOrHold(true, op("k1"));
        assert(log == std::vector<std::string>{"k1"});
        log.clear();
    }

    // 待機不要の返答: 判定中に保持した操作を到着順に実行する
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        assert(gate.phase() == Phase::Checking);
        gate.submitOrHold(true, op("k2"));
        gate.submitOrHold(false, op("cursor"));
        assert(log.empty());
        assert(gate.onChecked(g, false) == Action::Release);
        assert(!gate.active());
        gate.flush();
        assert((log == std::vector<std::string>{"k2", "cursor"}));
        log.clear();
    }

    // 待機して周辺テキストが届く: 解決後に保持分を到着順で実行し、期限タイマは無効になる
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        assert(gate.onChecked(g, true) == Action::Wait);
        assert(gate.phase() == Phase::Waiting);
        const uint64_t timer = gate.generation();
        assert(gate.timeoutApplies(timer));
        gate.submitOrHold(true, op("k2"));
        gate.submitOrHold(true, op("k2-release"));
        gate.submitOrHold(false, op("page"));
        gate.submitOrHold(true, op("k3"));
        assert(gate.onSurroundingArrived());
        gate.resolve();
        assert(!gate.timeoutApplies(timer));
        log.push_back("resume-first");
        gate.flush();
        assert((log == std::vector<std::string>{"resume-first", "k2", "k2-release", "page", "k3"}));
        log.clear();
    }

    // 期限切れ: 現在の世代のタイマだけが有効で、解決後は同じタイマも周辺テキストも解決を起こさない
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        assert(gate.onChecked(g, true) == Action::Wait);
        const uint64_t timer = gate.generation();
        assert(!gate.timeoutApplies(timer - 1));
        assert(gate.timeoutApplies(timer));
        gate.resolve();
        assert(!gate.timeoutApplies(timer));
        assert(!gate.onSurroundingArrived());
    }

    // 判定中に周辺テキストが届いた場合は、保留の返答で直ちに解決させる
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        assert(!gate.onSurroundingArrived());
        assert(gate.onChecked(g, true) == Action::Resolve);
        gate.resolve();
        assert(!gate.active());
    }
    // 到着の記録は次の判定へ持ち越さない
    {
        Machine gate;
        const uint64_t g1 = gate.beginCheck();
        assert(!gate.onSurroundingArrived());
        assert(gate.onChecked(g1, false) == Action::Release);
        const uint64_t g2 = gate.beginCheck();
        assert(gate.onChecked(g2, true) == Action::Wait);
    }

    // 打ち切り: 保持したキーは捨て、状態変更操作だけを到着順に実行する
    // 打ち切り後に届いた古い返答と期限タイマは無視する
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        gate.submitOrHold(true, op("k2"));
        gate.submitOrHold(false, op("setCursorLocation"));
        gate.submitOrHold(true, op("k3"));
        gate.submitOrHold(false, op("focusIn"));
        gate.abort();
        assert((log == std::vector<std::string>{"setCursorLocation", "focusIn"}));
        log.clear();
        assert(gate.onChecked(g, true) == Action::Ignore);
        assert(!gate.active());
        gate.submitOrHold(true, op("after"));
        assert(log == std::vector<std::string>{"after"});
        log.clear();
    }
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        assert(gate.onChecked(g, true) == Action::Wait);
        const uint64_t timer = gate.generation();
        gate.abort();
        assert(!gate.timeoutApplies(timer));
    }
    {
        Machine gate;
        const uint64_t oldGeneration = gate.beginCheck();
        gate.abort();
        const uint64_t currentGeneration = gate.beginCheck();
        assert(!gate.abortIfCurrent(oldGeneration));
        assert(gate.phase() == Phase::Checking);
        assert(gate.abortIfCurrent(currentGeneration));
        assert(!gate.active());
    }

    // 待機外の打ち切りは何もしない
    {
        Machine gate;
        const uint64_t before = gate.generation();
        gate.abort();
        assert(gate.generation() == before);
    }

    // 廃止時の破棄: 保持した操作を一切実行しない
    {
        Machine gate;
        gate.beginCheck();
        gate.submitOrHold(false, op("enable"));
        gate.submitOrHold(true, op("k2"));
        gate.clear();
        gate.flush();
        assert(log.empty());
        assert(!gate.active());
    }

    // 判定依頼の投入失敗: 待機を取り消し、保持分を到着順に実行する
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        gate.submitOrHold(false, op("reset"));
        gate.cancelCheck();
        assert(!gate.active());
        assert(log == std::vector<std::string>{"reset"});
        assert(gate.onChecked(g, true) == Action::Ignore);
        log.clear();
    }

    // 確定取消の解決中 (Resolving) と同一物理キーのリピート破棄
    {
        Machine gate;
        const uint64_t g = gate.beginCheck();
        assert(gate.onChecked(g, true) == Action::Wait);
        gate.submitOrHold(true, op("undo-repeat"), /*undoRepeatSeq=*/42);
        gate.submitOrHold(true, op("undo-release"), /*undoRepeatSeq=*/42);
        gate.submitOrHold(true, op("next-key"), /*undoRepeatSeq=*/0);
        const uint64_t rg = gate.beginResolve();
        assert(gate.phase() == Phase::Resolving);
        assert(gate.active());
        assert(!gate.onSurroundingArrived());
        gate.submitOrHold(true, op("while-resolving"), /*undoRepeatSeq=*/0);
        gate.discardUndoRepeats(42);
        assert(!gate.finishResolve(rg - 1));
        assert(gate.finishResolve(rg));
        assert(!gate.active());
        gate.flush();
        assert((log == std::vector<std::string>{"next-key", "while-resolving"}));
        log.clear();
    }

    std::cout << "[PASS] surrounding gate state machine and held-op ordering\n";
}

/**
 * @brief 周辺テキストの配線テスト用の模擬サーバ
 *
 * 共有コネクタが接続するUNIXソケットで待ち受け、入力 (a / i / u) をかなに変換して返す
 * 「あい」だけを「愛」へ変換し、ライブ変換の表示に使わせる
 * set_contextで受け取った周辺テキストを記録し、設定のリビジョンと右文脈の設定は外から切り替える
 */
class SurroundingFakeServer {
   public:
    explicit SurroundingFakeServer(std::string path) : path_(std::move(path)) {
        listenFd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        assert(listenFd_ >= 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        strncpy(address.sun_path, path_.c_str(), sizeof(address.sun_path) - 1);
        assert(bind(listenFd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        assert(listen(listenFd_, 4) == 0);
        thread_ = std::thread([this] { serve(); });
    }

    ~SurroundingFakeServer() {
        stop_ = true;
        contextCondition_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
        close(listenFd_);
        unlink(path_.c_str());
    }

    void setRightContext(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        rightContext_ = enabled;
    }

    /** @brief set_config時にサーバ側の組成を消すか設定する */
    void setClearComposingOnSetConfig(bool clear) {
        std::lock_guard<std::mutex> lock(mutex_);
        clearComposingOnSetConfig_ = clear;
    }

    void setRevision(uint64_t revision) {
        std::lock_guard<std::mutex> lock(mutex_);
        revision_ = revision;
    }

    void setSelectableCandidates(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        selectableCandidates_ = enabled;
    }

    void setCandidateDigitKeyAction(std::optional<bool> moveCursor) {
        std::lock_guard<std::mutex> lock(mutex_);
        candidateDigitKeyMovesCursor_ = moveCursor;
    }

    void setDirectInputMode(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        directInputMode_ = enabled;
    }

    /// 次の[Shift]の単独押下で、直接入力へ切り替える
    void setDirectInputOnShiftTap() {
        std::lock_guard<std::mutex> lock(mutex_);
        directInputOnShiftTap_ = true;
    }

    void setKanaDigitRowInput(std::optional<bool> enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        kanaDigitRowInput_ = enabled;
    }

    std::vector<hazkey::commands::InputChar::JisKanaKey> jisKanaKeys() {
        std::lock_guard<std::mutex> lock(mutex_);
        return jisKanaKeys_;
    }

    void setCandidatePageSize(int size) {
        std::lock_guard<std::mutex> lock(mutex_);
        candidatePageSize_ = size;
    }

    void setCandidates(
        std::vector<std::pair<std::string, std::string>> candidates) {
        std::lock_guard<std::mutex> lock(mutex_);
        customCandidates_ = std::move(candidates);
        selectableCandidates_ = true;
    }

    void blockNextConfig() {
        std::lock_guard<std::mutex> lock(mutex_);
        blockNextConfig_ = true;
    }

    void blockNextUndo() {
        std::lock_guard<std::mutex> lock(mutex_);
        blockNextUndo_ = true;
        undoBlocked_ = false;
        releaseUndo_ = false;
    }

    bool waitForBlockedUndo(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return contextCondition_.wait_for(lock, timeout,
                                          [this] { return undoBlocked_; });
    }

    void releaseBlockedUndo() {
        std::lock_guard<std::mutex> lock(mutex_);
        releaseUndo_ = true;
        contextCondition_.notify_all();
    }

    void setKanaCycleHotkey(std::optional<std::string> hotkey) {
        std::lock_guard<std::mutex> lock(mutex_);
        kanaCycleHotkey_ = std::move(hotkey);
    }

    void setKanaCycleFails(bool fails) {
        std::lock_guard<std::mutex> lock(mutex_);
        kanaCycleFails_ = fails;
    }

    /** @brief 模擬サーバが返す自動変換モードを設定する */
    void setAutoConvertMode(hazkey::config::Profile_AutoConvertMode mode) {
        std::lock_guard<std::mutex> lock(mutex_);
        autoConvertMode_ = mode;
    }

    /** @brief 真の候補0件応答を返すか設定する (ページサイズ0の候補ありとは区別する) */
    void setEmptyCandidates(bool empty) {
        std::lock_guard<std::mutex> lock(mutex_);
        emptyCandidates_ = empty;
    }

    /** @brief 応答のlive_textを固定値で上書きする (std::nulloptで既定値へ戻す) */
    void setLiveTextOverride(std::optional<std::string> liveText) {
        std::lock_guard<std::mutex> lock(mutex_);
        liveTextOverride_ = std::move(liveText);
    }

    /** @brief 学習データ削除後に返す候補一覧を設定する */
    void setDeletedCandidates(
        std::optional<std::vector<std::pair<std::string, std::string>>>
            candidates) {
        std::lock_guard<std::mutex> lock(mutex_);
        deletedCandidates_ = std::move(candidates);
    }

    /** @brief 文節境界調整の応答で候補0件を返すか設定する */
    void setClauseBoundaryEmptyCandidates(bool empty) {
        std::lock_guard<std::mutex> lock(mutex_);
        clauseBoundaryEmptyCandidates_ = empty;
    }

    /** @brief 文節境界調整の応答で返すひらがな文字列を上書きする */
    void setClauseBoundaryHiragana(std::optional<std::string> hiragana) {
        std::lock_guard<std::mutex> lock(mutex_);
        clauseBoundaryHiragana_ = std::move(hiragana);
    }

    /** @brief 文節境界調整後に模擬サーバの組成カーソルを移動する位置を設定する */
    void setClauseBoundaryCursor(std::optional<size_t> cursor) {
        std::lock_guard<std::mutex> lock(mutex_);
        clauseBoundaryCursor_ = cursor;
    }

    /** @brief 候補の固定に失敗させる理由を設定する (std::nulloptで成功へ戻す) */
    void setPinFailure(
        std::optional<hazkey::commands::AcceptPredictionResult::Outcome> reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        pinFailure_ = reason;
    }

    int acceptPredictionRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return acceptPredictionRequests_;
    }

    int unpinRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return unpinRequests_;
    }

    void setUnpinCandidateHotkey(std::optional<std::string> hotkey) {
        std::lock_guard<std::mutex> lock(mutex_);
        unpinCandidateHotkey_ = std::move(hotkey);
        ++revision_;
    }

    void setFullwidthDirectHotkey(std::optional<std::string> hotkey) {
        std::lock_guard<std::mutex> lock(mutex_);
        fullwidthDirectHotkey_ = std::move(hotkey);
        ++revision_;
    }

    int fullwidthToggleRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return fullwidthToggleRequests_;
    }

    /** @brief 受け取った修飾キーイベントの種別を到着順に返す */
    std::vector<hazkey::commands::ModifierEvent::EventType> modifierEvents() {
        std::lock_guard<std::mutex> lock(mutex_);
        return modifierEvents_;
    }

    int kanaCycleRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return kanaCycleRequests_;
    }

    void setKeypadInputMode(hazkey::config::Profile::KeypadInputMode mode) {
        std::lock_guard<std::mutex> lock(mutex_);
        keypadInputMode_ = mode;
    }

    /** @brief 受け取ったinput_char要求の (文字列, bypass_keymap) を到着順に返す */
    std::vector<std::pair<std::string, bool>> inputCharRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputCharRequests_;
    }

    bool waitForBlockedContext(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return contextCondition_.wait_for(lock, timeout,
                                          [this] { return contextBlocked_; });
    }

    void releaseBlockedContext() {
        std::lock_guard<std::mutex> lock(mutex_);
        releaseContext_ = true;
        contextCondition_.notify_all();
    }

    int inputChars() {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputChars_;
    }

    int prefixCompletions() {
        std::lock_guard<std::mutex> lock(mutex_);
        return prefixCompletions_;
    }

    int commitCompositionRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return commitCompositionRequests_;
    }

    /** @brief 確定要求で受け取った確定文字列の履歴を返す */
    std::vector<std::string> commitRequestTexts() {
        std::lock_guard<std::mutex> lock(mutex_);
        return commitRequestTexts_;
    }

    void setRejectNextCommit(bool reject) {
        std::lock_guard<std::mutex> lock(mutex_);
        rejectNextCommit_ = reject;
    }

    void setDropNextCommitResponse(bool drop) {
        std::lock_guard<std::mutex> lock(mutex_);
        dropNextCommitResponse_ = drop;
    }

    /** @brief 次の確定要求の応答を、releaseBlockedContext()まで止める */
    void blockNextCommit() {
        std::lock_guard<std::mutex> lock(mutex_);
        blockNextCommit_ = true;
    }

    /**
     * @brief 確定・組成開始・文脈・文字入力の要求を到着順に返す
     *
     * 応答を落とした確定要求も含む
     */
    std::vector<std::string> requestLog() {
        std::lock_guard<std::mutex> lock(mutex_);
        return requestLog_;
    }

    void clearRequestLog() {
        std::lock_guard<std::mutex> lock(mutex_);
        requestLog_.clear();
    }

    void setUndoCommitHotkey(std::optional<std::string> hotkey) {
        std::lock_guard<std::mutex> lock(mutex_);
        undoCommitHotkey_ = std::move(hotkey);
        ++revision_;
    }

    std::vector<int> completedCandidateIndices() {
        std::lock_guard<std::mutex> lock(mutex_);
        return completedCandidateIndices_;
    }

    int suggestCandidateRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return suggestCandidateRequests_;
    }

    std::string romaji() {
        std::lock_guard<std::mutex> lock(mutex_);
        return romaji_;
    }

    std::optional<std::pair<std::string, int>> lastContext() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (contexts_.empty()) {
            return std::nullopt;
        }
        return contexts_.back();
    }

   private:
    bool waitReadable(int fd) {
        while (!stop_) {
            pollfd pfd{fd, POLLIN, 0};
            const int ready = poll(&pfd, 1, 50);
            if (ready > 0) {
                return true;
            }
            if (ready < 0 && errno != EINTR) {
                return false;
            }
        }
        return false;
    }

    bool readAll(int fd, void* data, size_t size) {
        auto* bytes = static_cast<char*>(data);
        size_t offset = 0;
        while (offset < size) {
            if (!waitReadable(fd)) {
                return false;
            }
            const ssize_t count = read(fd, bytes + offset, size - offset);
            if (count <= 0) {
                return false;
            }
            offset += static_cast<size_t>(count);
        }
        return true;
    }

    static bool writeAll(int fd, const void* data, size_t size) {
        const auto* bytes = static_cast<const char*>(data);
        size_t offset = 0;
        while (offset < size) {
            const ssize_t count = write(fd, bytes + offset, size - offset);
            if (count <= 0) {
                return false;
            }
            offset += static_cast<size_t>(count);
        }
        return true;
    }

    void serve() {
        while (waitReadable(listenFd_)) {
            const int clientFd = accept(listenFd_, nullptr, nullptr);
            if (clientFd < 0) {
                continue;
            }
            while (true) {
                uint32_t networkLength = 0;
                if (!readAll(clientFd, &networkLength, sizeof(networkLength))) {
                    break;
                }
                std::string wire(ntohl(networkLength), '\0');
                if (!readAll(clientFd, wire.data(), wire.size())) {
                    break;
                }
                hazkey::RequestEnvelope request;
                assert(request.ParseFromString(wire));
                recordRequest(request);
                bool dropResponse = false;
                if (request.payload_case() ==
                    hazkey::RequestEnvelope::kCommitComposition) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (dropNextCommitResponse_) {
                        dropNextCommitResponse_ = false;
                        ++commitCompositionRequests_;
                        dropResponse = true;
                    }
                }
                if (dropResponse) {
                    break;
                }
                std::string reply;
                assert(respond(request).SerializeToString(&reply));
                const uint32_t replyLength = htonl(static_cast<uint32_t>(reply.size()));
                if (!writeAll(clientFd, &replyLength, sizeof(replyLength)) ||
                    !writeAll(clientFd, reply.data(), reply.size())) {
                    break;
                }
            }
            close(clientFd);
        }
    }

    void recordRequest(const hazkey::RequestEnvelope& request) {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (request.payload_case()) {
            case hazkey::RequestEnvelope::kCommitComposition: {
                const auto& commit = request.commit_composition();
                requestLog_.push_back(
                    "commit:" + std::to_string(commit.kind()) + ":" +
                    std::to_string(commit.candidate_index()) + ":" +
                    commit.committed_text());
                break;
            }
            case hazkey::RequestEnvelope::kNewComposingText:
                requestLog_.push_back("new");
                break;
            case hazkey::RequestEnvelope::kSetContext:
                requestLog_.push_back("context:" + request.set_context().context());
                break;
            case hazkey::RequestEnvelope::kInputChar:
                requestLog_.push_back("input:" + request.input_char().text());
                break;
            default:
                break;
        }
    }

    std::string kana(bool katakana) const { return kanaOf(romaji_, katakana); }

    static std::string withKanjiHead(std::string hiragana) {
        const std::string head = "あい";
        if (hiragana.rfind(head, 0) == 0) {
            hiragana.replace(0, head.size(), "愛");
        }
        return hiragana;
    }

    static std::string kanaOf(const std::string& romaji, bool katakana) {
        std::string out;
        for (const char c : romaji) {
            switch (c) {
                case 'a': out += katakana ? "ア" : "あ"; break;
                case 'i': out += katakana ? "イ" : "い"; break;
                case 'u': out += katakana ? "ウ" : "う"; break;
                default: out += c; break;
            }
        }
        return out;
    }

    /**
     * @brief CandidatesResultへ候補一覧・live_text・ページ件数を詰める
     * @param result 書き込み先のCandidatesResult
     * @param values (候補表記, 残り読み) の一覧
     * @param liveText ライブ変換表示文字列
     * @param pageSize 1ページあたりの候補表示件数
     */
    static void fillCandidatesResult(
        hazkey::commands::CandidatesResult* result,
        const std::vector<std::pair<std::string, std::string>>& values,
        const std::string& liveText, int pageSize) {
        for (const auto& [text, subHiragana] : values) {
            auto* candidate = result->add_candidates();
            candidate->set_text(text);
            candidate->set_sub_hiragana(subHiragana);
        }
        result->set_live_text(liveText);
        result->set_live_text_index(0);
        result->set_page_size(pageSize);
    }

    hazkey::ResponseEnvelope respond(const hazkey::RequestEnvelope& request) {
        std::unique_lock<std::mutex> lock(mutex_);
        hazkey::ResponseEnvelope response;
        response.set_status(hazkey::SUCCESS);
        response.set_config_revision(revision_);
        switch (request.payload_case()) {
            case hazkey::RequestEnvelope::kPrefixComplete:
                ++prefixCompletions_;
                pendingUndo_.reset();
                completedCandidateIndices_.push_back(
                    request.prefix_complete().index());
                if (request.prefix_complete().index() >= 0 &&
                    request.prefix_complete().index() <
                        static_cast<int>(customCandidates_.size()) &&
                    !customCandidates_[static_cast<size_t>(
                         request.prefix_complete().index())].second.empty()) {
                    romaji_ = customCandidates_[static_cast<size_t>(
                        request.prefix_complete().index())].second;
                    cursor_ = romaji_.size();
                } else {
                    romaji_.clear();
                    cursor_ = 0;
                }
                break;
            case hazkey::RequestEnvelope::kCommitComposition: {
                ++commitCompositionRequests_;
                // 実サーバは全体の確定でかなへ戻る
                directInputMode_ = false;
                fullwidthDirectMode_ = false;
                if (blockNextCommit_) {
                    blockNextCommit_ = false;
                    contextBlocked_ = true;
                    contextCondition_.notify_all();
                    contextCondition_.wait(lock, [this] {
                        return releaseContext_ || stop_.load();
                    });
                    contextBlocked_ = false;
                    releaseContext_ = false;
                }
                if (rejectNextCommit_) {
                    rejectNextCommit_ = false;
                    response.set_status(hazkey::FAILED);
                    response.set_error_message("Candidates are stale");
                    break;
                }
                const auto& req = request.commit_composition();
                commitRequestTexts_.push_back(req.committed_text());
                if (req.kind() == hazkey::commands::COMMIT_CANDIDATE ||
                    (req.kind() == hazkey::commands::COMMIT_LIVE &&
                     req.candidate_index() >= 0)) {
                    ++prefixCompletions_;
                    completedCandidateIndices_.push_back(req.candidate_index());
                }
                bool isFull = true;
                const std::string preRomaji = romaji_;
                const size_t preCursor = cursor_;
                if (req.kind() == hazkey::commands::COMMIT_CANDIDATE &&
                    req.candidate_index() >= 0 &&
                    req.candidate_index() <
                        static_cast<int>(customCandidates_.size()) &&
                    !customCandidates_[static_cast<size_t>(
                         req.candidate_index())].second.empty()) {
                    romaji_ = customCandidates_[static_cast<size_t>(
                        req.candidate_index())].second;
                    cursor_ = romaji_.size();
                    isFull = false;
                    pendingUndo_.reset();
                } else {
                    romaji_.clear();
                    cursor_ = 0;
                    const glong cp = g_utf8_strlen(req.committed_text().c_str(), -1);
                    pendingUndo_ = PendingUndo{
                        req.committed_text(), preRomaji, preCursor,
                        static_cast<int>(cp), req.kind()};
                }
                auto* res = response.mutable_commit_composition_result();
                res->set_is_full_commit(isFull);
                res->set_committed_text(req.committed_text());
                break;
            }
            case hazkey::RequestEnvelope::kUndoLastCommit: {
                const auto& req = request.undo_last_commit();
                if (!pendingUndo_.has_value() ||
                    req.expected_committed_text().empty() ||
                    pendingUndo_->committedText != req.expected_committed_text()) {
                    response.set_status(hazkey::FAILED);
                    response.set_error_message("No matching pending commit");
                    break;
                }
                const PendingUndo snap = *pendingUndo_;
                pendingUndo_.reset();
                romaji_ = snap.romaji;
                cursor_ = snap.cursor;
                auto* res = response.mutable_undo_last_commit_result();
                auto* hwc = res->mutable_hiragana_with_cursor();
                hwc->set_beforecursosr(kanaOf(romaji_.substr(0, cursor_), false));
                if (cursor_ < romaji_.size()) {
                    hwc->set_oncursor(kanaOf(romaji_.substr(cursor_, 1), false));
                    hwc->set_aftercursor(kanaOf(romaji_.substr(cursor_ + 1), false));
                }
                res->set_restored_input_mode(
                    hazkey::commands::CurrentInputModeInfo_InputMode_NORMAL);
                res->set_original_commit_kind(snap.kind);
                res->set_committed_text(snap.committedText);
                res->set_delete_code_points(snap.deleteCodePoints);
                if (blockNextUndo_) {
                    // サーバ側が組成を復元した直後に応答だけを止め、待機中のカーソル移動・フォーカス離脱を再現する
                    blockNextUndo_ = false;
                    undoBlocked_ = true;
                    contextCondition_.notify_all();
                    contextCondition_.wait(lock, [this] {
                        return releaseUndo_ || stop_.load();
                    });
                    undoBlocked_ = false;
                    releaseUndo_ = false;
                }
                break;
            }
            case hazkey::RequestEnvelope::kNewComposingText:
                directInputMode_ = false;
                fullwidthDirectMode_ = false;
                pendingUndo_.reset();
                romaji_.clear();
                cursor_ = 0;
                pinnedStages_.clear();
                break;
            case hazkey::RequestEnvelope::kModifierEvent:
                modifierEvents_.push_back(request.modifier_event().event_type());
                if (directInputOnShiftTap_ &&
                    request.modifier_event().event_type() ==
                        hazkey::commands::ModifierEvent::RELEASE) {
                    directInputMode_ = true;
                }
                break;
            case hazkey::RequestEnvelope::kMoveCursor: {
                const long moved = static_cast<long>(cursor_) + request.move_cursor().offset();
                cursor_ = static_cast<size_t>(
                    std::clamp(moved, 0L, static_cast<long>(romaji_.size())));
                break;
            }
            case hazkey::RequestEnvelope::kDeleteLeft:
                if (cursor_ > 0) {
                    romaji_.erase(cursor_ - 1, 1);
                    --cursor_;
                }
                break;
            case hazkey::RequestEnvelope::kSetContext:
                contexts_.emplace_back(request.set_context().context(),
                                       request.set_context().anchor());
                break;
            case hazkey::RequestEnvelope::kInputChar:
                pendingUndo_.reset();
                ++inputChars_;
                inputCharRequests_.emplace_back(request.input_char().text(),
                                                request.input_char().bypass_keymap());
                jisKanaKeys_.push_back(request.input_char().jis_kana_key());
                romaji_.insert(cursor_, request.input_char().text());
                cursor_ += request.input_char().text().size();
                break;
            case hazkey::RequestEnvelope::kGetComposingString:
                if (request.get_composing_string().char_type() ==
                    hazkey::commands::GetComposingString_CharType_KANA_CYCLE) {
                    ++kanaCycleRequests_;
                    if (kanaCycleFails_) {
                        // KANA_CYCLEを知らない旧サーバと同じく失敗を返す
                        response.set_status(hazkey::FAILED);
                    } else {
                        response.set_text(kana(true));
                    }
                    break;
                }
                response.set_text(
                    kana(request.get_composing_string().char_type() ==
                         hazkey::commands::GetComposingString_CharType_KATAKANA_FULL));
                break;
            case hazkey::RequestEnvelope::kGetHiraganaWithCursor:
            {
                auto* parts = response.mutable_text_with_cursor();
                parts->set_beforecursosr(kanaOf(romaji_.substr(0, cursor_), false));
                if (cursor_ < romaji_.size()) {
                    parts->set_oncursor(kanaOf(romaji_.substr(cursor_, 1), false));
                    parts->set_aftercursor(kanaOf(romaji_.substr(cursor_ + 1), false));
                }
                parts->set_pinned_text(
                    pinnedStages_.empty() ? std::string() : pinnedStages_.back());
                break;
            }
            case hazkey::RequestEnvelope::kGetCandidates: {
                const std::string hiragana = kana(false);
                // 固定中は、実サーバと同じく固定した表記で始まる変換結果を返す
                const std::string converted =
                    pinnedStages_.empty()
                        ? (hiragana == "あい" ? "愛" : hiragana)
                        : withKanjiHead(hiragana);
                std::vector<std::pair<std::string, std::string>> values =
                    emptyCandidates_
                        ? std::vector<std::pair<std::string, std::string>>{}
                        : customCandidates_;
                if (values.empty() && !emptyCandidates_) {
                    values.emplace_back(converted, "");
                }
                const std::string liveText =
                    liveTextOverride_.value_or(values.empty() ? std::string()
                                                              : values.front().first);
                fillCandidatesResult(response.mutable_candidates(), values, liveText,
                                     selectableCandidates_ ? candidatePageSize_ : 0);
                if (request.get_candidates().is_suggest()) {
                    ++suggestCandidateRequests_;
                }
                break;
            }
            case hazkey::RequestEnvelope::kDeleteCandidateLearningData: {
                auto* result =
                    response.mutable_delete_candidate_learning_data_result();
                result->set_deleted_count(1);
                const std::string hiragana = kana(false);
                std::vector<std::pair<std::string, std::string>> values =
                    deletedCandidates_.value_or(customCandidates_);
                if (values.empty()) {
                    values.emplace_back(hiragana == "あい" ? "愛" : hiragana, "");
                }
                const std::string liveText =
                    liveTextOverride_.value_or(values.front().first);
                fillCandidatesResult(result->mutable_candidates(), values, liveText,
                                     selectableCandidates_ ? candidatePageSize_ : 0);
                result->set_hiragana(kana(false));
                break;
            }
            case hazkey::RequestEnvelope::kAdjustClauseBoundary: {
                auto* result = response.mutable_clause_boundary_result();
                const std::string hiragana =
                    clauseBoundaryHiragana_.value_or(kana(false));
                std::vector<std::pair<std::string, std::string>> values;
                if (!clauseBoundaryEmptyCandidates_) {
                    values = customCandidates_;
                    if (values.empty()) {
                        values.emplace_back(
                            hiragana == "あい" ? "愛" : hiragana, "");
                    }
                }
                const std::string liveText =
                    values.empty() ? std::string() : values.front().first;
                fillCandidatesResult(
                    result->mutable_candidates(), values, liveText,
                    clauseBoundaryEmptyCandidates_
                        ? 0
                        : (selectableCandidates_ ? candidatePageSize_ : 0));
                result->set_hiragana(hiragana);
                if (clauseBoundaryCursor_.has_value()) {
                    cursor_ = std::clamp(*clauseBoundaryCursor_, size_t{0},
                                         romaji_.size());
                }
                break;
            }
            case hazkey::RequestEnvelope::kAcceptPrediction: {
                ++acceptPredictionRequests_;
                using Result = hazkey::commands::AcceptPredictionResult;
                response.mutable_accept_prediction_result()->set_outcome(
                    pinFailure_.value_or(Result::PINNED));
                if (pinFailure_.has_value()) {
                    response.set_status(hazkey::FAILED);
                } else {
                    const std::string pinned = withKanjiHead(kana(false));
                    if (pinnedStages_.empty() || pinnedStages_.back() != pinned) {
                        pinnedStages_.push_back(pinned);
                    }
                }
                break;
            }
            case hazkey::RequestEnvelope::kUnpinCandidate:
                ++unpinRequests_;
                if (!pinnedStages_.empty()) {
                    pinnedStages_.pop_back();
                }
                break;
            case hazkey::RequestEnvelope::kToggleFullwidthDirect:
                ++fullwidthToggleRequests_;
                fullwidthDirectMode_ = !fullwidthDirectMode_;
                directInputMode_ = false;
                [[fallthrough]];
            case hazkey::RequestEnvelope::kGetCurrentInputMode:
                response.mutable_current_input_mode_info()->set_input_mode(
                    fullwidthDirectMode_
                        ? hazkey::commands::CurrentInputModeInfo_InputMode_FULLWIDTH_DIRECT
                    : directInputMode_
                        ? hazkey::commands::CurrentInputModeInfo_InputMode_DIRECT
                        : hazkey::commands::CurrentInputModeInfo_InputMode_NORMAL);
                break;
            case hazkey::RequestEnvelope::kSetConfig:
                if (clearComposingOnSetConfig_) {
                    pendingUndo_.reset();
                    romaji_.clear();
                    cursor_ = 0;
                }
                break;
            case hazkey::RequestEnvelope::kGetConfig: {
                if (blockNextConfig_) {
                    blockNextConfig_ = false;
                    contextBlocked_ = true;
                    contextCondition_.notify_all();
                    contextCondition_.wait(lock, [this] {
                        return releaseContext_ || stop_.load();
                    });
                    contextBlocked_ = false;
                    releaseContext_ = false;
                }
                auto* profile = response.mutable_current_config()->add_profiles();
                profile->set_auto_convert_mode(autoConvertMode_);
                profile->set_zenzai_right_context(rightContext_);
                profile->set_num_candidates_per_page(candidatePageSize_);
                if (candidateDigitKeyMovesCursor_.has_value()) {
                    profile->set_candidate_digit_key_action(
                        *candidateDigitKeyMovesCursor_
                            ? hazkey::config::Profile::CANDIDATE_DIGIT_MOVE_CURSOR
                            : hazkey::config::Profile::CANDIDATE_DIGIT_SELECT_AND_COMMIT);
                }
                if (kanaDigitRowInput_.has_value()) {
                    auto* keymap = profile->add_enabled_keymaps();
                    keymap->set_name("JIS Kana");
                    keymap->set_filename("JIS Kana");
                    keymap->set_is_built_in(true);
                    profile->set_kana_digit_row_input(*kanaDigitRowInput_);
                }
                if (kanaCycleHotkey_.has_value()) {
                    profile->set_kana_cycle_hotkey(*kanaCycleHotkey_);
                }
                if (undoCommitHotkey_.has_value()) {
                    profile->set_undo_commit_hotkey(*undoCommitHotkey_);
                }
                if (unpinCandidateHotkey_.has_value()) {
                    profile->set_unpin_candidate_hotkey(*unpinCandidateHotkey_);
                }
                if (keypadInputMode_.has_value()) {
                    profile->set_keypad_input_mode(*keypadInputMode_);
                }
                if (fullwidthDirectHotkey_.has_value()) {
                    profile->set_fullwidth_direct_hotkey(*fullwidthDirectHotkey_);
                }
                break;
            }
            default:
                break;
        }
        return response;
    }

    std::string path_;
    int listenFd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable contextCondition_;
    std::string romaji_;
    size_t cursor_ = 0;
    int inputChars_ = 0;
    int prefixCompletions_ = 0;
    std::vector<int> completedCandidateIndices_;
    std::vector<std::pair<std::string, int>> contexts_;
    std::vector<std::pair<std::string, std::string>> customCandidates_;
    bool rightContext_ = true;
    bool selectableCandidates_ = false;
    std::optional<bool> candidateDigitKeyMovesCursor_ = false;
    bool directInputMode_ = false;
    bool directInputOnShiftTap_ = false;
    int candidatePageSize_ = 9;
    int suggestCandidateRequests_ = 0;
    bool blockNextConfig_ = false;
    bool blockNextUndo_ = false;
    bool blockNextCommit_ = false;
    std::vector<std::string> requestLog_;  ///< 要求の到着順の記録
    bool contextBlocked_ = false;
    bool releaseContext_ = false;
    bool undoBlocked_ = false;
    bool releaseUndo_ = false;
    std::optional<std::string> kanaCycleHotkey_;
    std::optional<std::string> undoCommitHotkey_;
    bool kanaCycleFails_ = false;
    int kanaCycleRequests_ = 0;
    std::optional<hazkey::commands::AcceptPredictionResult::Outcome> pinFailure_;
    std::vector<std::string> pinnedStages_;  ///< 固定している表記の段 (後ろほど長い)
    std::optional<std::string> unpinCandidateHotkey_;
    std::vector<hazkey::commands::ModifierEvent::EventType> modifierEvents_;
    int acceptPredictionRequests_ = 0;
    int unpinRequests_ = 0;
    std::optional<std::string> fullwidthDirectHotkey_;
    bool fullwidthDirectMode_ = false;
    int fullwidthToggleRequests_ = 0;
    int commitCompositionRequests_ = 0;
    std::vector<std::string> commitRequestTexts_;  ///< 確定要求で受け取った確定文字列
    bool rejectNextCommit_ = false;
    bool dropNextCommitResponse_ = false;
    struct PendingUndo {
        std::string committedText;
        std::string romaji;
        size_t cursor = 0;
        int deleteCodePoints = 0;
        hazkey::commands::CommitKind kind = hazkey::commands::COMMIT_LIVE;
    };
    std::optional<PendingUndo> pendingUndo_;
    std::optional<hazkey::config::Profile::KeypadInputMode> keypadInputMode_;
    std::vector<std::pair<std::string, bool>> inputCharRequests_;
    std::vector<hazkey::commands::InputChar::JisKanaKey> jisKanaKeys_;
    std::optional<bool> kanaDigitRowInput_;  ///< 値があれば「JIS Kana」を有効にして送る
    uint64_t revision_ = 1;
    hazkey::config::Profile_AutoConvertMode autoConvertMode_ =
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS;  ///< プロファイルで返す自動変換モード
    bool emptyCandidates_ = false;                                    ///< 候補0件応答を強制するか
    bool clearComposingOnSetConfig_ = false;                          ///< set_configで組成を消すか
    std::optional<std::string> liveTextOverride_;                     ///< live_textの上書き値
    std::optional<std::vector<std::pair<std::string, std::string>>>
        deletedCandidates_;                                           ///< 学習削除後に返す候補一覧
    bool clauseBoundaryEmptyCandidates_ = false;                      ///< 文節境界調整で候補0件を返すか
    std::optional<std::string> clauseBoundaryHiragana_;               ///< 文節境界調整で返すひらがなの上書き値
    std::optional<size_t> clauseBoundaryCursor_;                      ///< 文節境界調整後に設定する組成カーソル位置
};

/**
 * @brief ワーカーとして、状態機械の操作を共有executor上で実行して待つ
 *
 * 遅延リフレッシュも同じexecutorに積まれるため、本番と同じ単一スレッドで動かす
 */
void runOnWorker(hazkey::frontend::SerialTaskExecutor& executor, const std::function<void()>& task) {
    executor.submit(task);
    executor.drainAndWait();
}

void typeKey(hazkey::frontend::SerialTaskExecutor& executor, const std::shared_ptr<HazkeyState>& state,
             guint keyval) {
    runOnWorker(executor, [&] {
        state->processKeyEvent(keyval, 0, 0);
        state->processKeyEvent(keyval, 0, IBUS_RELEASE_MASK);
    });
}

void expectLastContext(SurroundingFakeServer& server, const std::string& text, int anchor) {
    const auto context = server.lastContext();
    assert(context.has_value());
    if (context->first != text || context->second != anchor) {
        std::cerr << "  set_context: got (" << context->first << ", " << context->second << "), want ("
                  << text << ", " << anchor << ")\n";
    }
    assert(context->first == text);
    assert(context->second == anchor);
}

/**
 * @brief カナ種切替キーが、サーバへKANA_CYCLEを要求する経路を検証する
 *
 * 模擬サーバに接続した実際のHazkeyStateをワーカー上で動かす
 *
 * - 既定 (プロファイルにフィールドが無い場合) は[無変換]キーで要求し、確定しても学習 (prefix_complete) を送らない
 * - 候補の選択中も要求する
 * - 空文字列 (無効) では要求せずに[無変換]キーを消費し、[Ctrl]を含むキーへ割り当てた場合はそのキーで要求する
 * - 要求が失敗した場合は表示中のライブ変換を変更せず、続く[Return]は通常どおりライブ変換の結果を確定する
 */
void testKanaCycleWiring() {
    char rootTemplate[] = "/tmp/hazkey-ibus-kana-cycle-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    const auto run = [&](const std::function<void(SurroundingFakeServer&)>& configure,
                         const std::function<void(SurroundingFakeServer&,
                                                  hazkey::frontend::SerialTaskExecutor&,
                                                  const std::shared_ptr<HazkeyState>&)>& body) {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        configure(server);
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                   IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });
        body(server, executor, state);
        executor.shutdown();
    };
    const auto press = [](hazkey::frontend::SerialTaskExecutor& executor,
                          const std::shared_ptr<HazkeyState>& state, guint keyval, guint modifiers) {
        gboolean handled = FALSE;
        runOnWorker(executor, [&] {
            handled = state->processKeyEvent(keyval, 0, modifiers);
            state->processKeyEvent(keyval, 0, modifiers | IBUS_RELEASE_MASK);
        });
        return handled;
    };

    // 既定: [無変換]キーで要求し、確定しても学習しない
    run([](SurroundingFakeServer&) {},
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            typeKey(executor, state, IBUS_KEY_i);
            assert(press(executor, state, IBUS_KEY_Muhenkan, 0) == TRUE);
            assert(server.kanaCycleRequests() == 1);
            assert(press(executor, state, IBUS_KEY_Return, 0) == TRUE);
            assert(server.prefixCompletions() == 0);
        });

    // 候補の選択中も要求する
    run([](SurroundingFakeServer& server) { server.setSelectableCandidates(true); },
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            typeKey(executor, state, IBUS_KEY_Tab);
            assert(press(executor, state, IBUS_KEY_Muhenkan, 0) == TRUE);
            assert(server.kanaCycleRequests() == 1);
        });

    // 無効: [無変換]キーは消費するが要求しない
    run([](SurroundingFakeServer& server) { server.setKanaCycleHotkey(std::string()); },
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            assert(press(executor, state, IBUS_KEY_Muhenkan, 0) == TRUE);
            assert(server.kanaCycleRequests() == 0);
        });

    // [Ctrl] + [K]へ割り当てた場合は、そのキーで要求し、[無変換]キーは要求せずに消費する
    run([](SurroundingFakeServer& server) { server.setKanaCycleHotkey(std::string("Control+K")); },
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            assert(press(executor, state, IBUS_KEY_Muhenkan, 0) == TRUE);
            assert(server.kanaCycleRequests() == 0);
            assert(press(executor, state, IBUS_KEY_k, IBUS_CONTROL_MASK) == TRUE);
            assert(server.kanaCycleRequests() == 1);
        });

    // [Ctrl] + [U] (ひらがな変換) や[Alt] + [1] (候補選択) へ割り当てた場合も、
    // 組成中と候補の選択中のそれぞれでカナ種切替が優先する (Fcitx版と同じ)
    run([&](SurroundingFakeServer& server) {
            server.setKanaCycleHotkey(std::string("Control+U"));
        },
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            assert(press(executor, state, IBUS_KEY_u, IBUS_CONTROL_MASK) == TRUE);
            assert(server.kanaCycleRequests() == 1);
            assert(server.prefixCompletions() == 0);
        });
    run([&](SurroundingFakeServer& server) {
            server.setKanaCycleHotkey(std::string("Alt+1"));
            server.setSelectableCandidates(true);
        },
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            typeKey(executor, state, IBUS_KEY_Tab);
            assert(press(executor, state, IBUS_KEY_1, IBUS_MOD1_MASK) == TRUE);
            assert(server.kanaCycleRequests() == 1);
            assert(server.prefixCompletions() == 0);
        });

    // [Left]でカーソルを途中へ移した後も組成全体を変換し、カーソルを末尾へ戻す
    // 続く[BackSpace]は末尾の文字を削除し、直接変換の表示を終えるため、次の入力は組成へ追加される
    run([](SurroundingFakeServer&) {},
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            typeKey(executor, state, IBUS_KEY_i);
            typeKey(executor, state, IBUS_KEY_u);
            assert(press(executor, state, IBUS_KEY_Left, 0) == TRUE);
            assert(press(executor, state, IBUS_KEY_Muhenkan, 0) == TRUE);
            assert(server.kanaCycleRequests() == 1);
            assert(press(executor, state, IBUS_KEY_BackSpace, 0) == TRUE);
            assert(server.romaji() == "ai");
            typeKey(executor, state, IBUS_KEY_u);
            assert(server.romaji() == "aiu");
            assert(server.prefixCompletions() == 0);
        });

    // 失敗時はライブ変換の表示を保ち、[Return]でライブ変換の結果を確定する
    run([](SurroundingFakeServer& server) { server.setKanaCycleFails(true); },
        [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
            const std::shared_ptr<HazkeyState>& state) {
            typeKey(executor, state, IBUS_KEY_a);
            typeKey(executor, state, IBUS_KEY_i);
            assert(press(executor, state, IBUS_KEY_Muhenkan, 0) == TRUE);
            assert(server.kanaCycleRequests() == 1);
            assert(press(executor, state, IBUS_KEY_Return, 0) == TRUE);
            assert(server.prefixCompletions() == 1);
        });

    rmdir(root);
    std::cout << "kana cycle wiring: OK\n";
}

/**
 * @brief [Ctrl] + [H]と[Ctrl] + [BackSpace]を[BackSpace]として扱う判定と経路を検証する
 *
 * 判定は[Ctrl]のみを対象とし、大文字小文字とロックキーを無視する
 * 組成中は左の1文字を削除し、候補の選択中は削除せずに選択だけを取り消す
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testCtrlBackSpaceAlias() {
    for (guint k : {IBUS_KEY_h, IBUS_KEY_H, IBUS_KEY_BackSpace}) {
        assert(HazkeyState::isCtrlBackSpaceAlias(k, IBUS_CONTROL_MASK));
        assert(HazkeyState::isCtrlBackSpaceAlias(k, IBUS_CONTROL_MASK | IBUS_LOCK_MASK));
        assert(!HazkeyState::isCtrlBackSpaceAlias(k, 0));
        assert(!HazkeyState::isCtrlBackSpaceAlias(k, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
        assert(!HazkeyState::isCtrlBackSpaceAlias(k, IBUS_CONTROL_MASK | IBUS_MOD1_MASK));
        assert(!HazkeyState::isCtrlBackSpaceAlias(k, IBUS_CONTROL_MASK | IBUS_MOD5_MASK));
        assert(!HazkeyState::isCtrlBackSpaceAlias(k, IBUS_CONTROL_MASK | IBUS_MOD3_MASK));
    }
    assert(!HazkeyState::isCtrlBackSpaceAlias(IBUS_KEY_g, IBUS_CONTROL_MASK));

    char rootTemplate[] = "/tmp/hazkey-ibus-ctrl-h-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        server.setSelectableCandidates(true);
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                   IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });
        const auto pressCtrlH = [&] {
            gboolean handled = FALSE;
            runOnWorker(executor, [&] {
                handled = state->processKeyEvent(IBUS_KEY_h, 0, IBUS_CONTROL_MASK);
                state->processKeyEvent(IBUS_KEY_h, 0, IBUS_CONTROL_MASK | IBUS_RELEASE_MASK);
            });
            return handled;
        };

        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_i);
        // 候補の選択中は削除せず、組成へ戻るだけにする
        typeKey(executor, state, IBUS_KEY_Tab);
        assert(pressCtrlH() == TRUE);
        assert(server.romaji() == "ai");
        // 組成中は左の1文字を削除する
        assert(pressCtrlH() == TRUE);
        assert(server.romaji() == "a");
        executor.shutdown();
    }

    rmdir(root);
    std::cout << "[PASS] Ctrl+H as BackSpace\n";
}

/**
 * @brief 確定と直接変換の後に続けて入力したときの周辺テキストと、設定変更後の待機判定を検証する
 *
 * 模擬サーバに接続した実際のHazkeyStateをワーカー上で動かし、サーバへ送られたset_contextを確かめる
 *
 * - [Return]で確定した直後、アプリが組成中の (preeditを含む) 周辺テキストしか報告していない間は、
 *   組成開始時に固定した内容へ確定した文字列を足したものを送る (組成中の読みを右文脈へ混ぜない)
 * - アプリが確定後の周辺テキストを報告した後は、その新しい内容を使う
 * - 直接変換 ([F7]) の確定後に続けて入力すると、確定した文字列を固定済みの内容へ追記する
 * - 確定前に生成された組成中の値が確定後に遅れて届いても、確定した文字列を含む内容を使う
 * - 持ち越し中に[Shift]+[Space]で確定した空白は、アプリが空白の前までしか反映していなくても残る
 * - サーバの設定変更を観測して未再読込の間は、要約がプロファイルを未読込として報告し、
 *   フロントエンドが周辺テキスト待ちを依頼できる
 */
void testSurroundingTextWiring() {
    char rootTemplate[] = "/tmp/hazkey-ibus-surrounding-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    {
        SurroundingFakeServer server(socketPath);
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT | IBUS_CAP_LOOKUP_TABLE |
                                   IBUS_CAP_FOCUS | IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
            state->setSurroundingText("今日は", 3, 3);
        });

        // [Return]で確定した直後も、アプリは組成中の内容 (preedit「あい」を含む) を報告したまま
        typeKey(executor, state, IBUS_KEY_a);
        expectLastContext(server, "今日は", 3);
        runOnWorker(executor, [&] { state->setSurroundingText("今日はあい", 3, 3); });
        typeKey(executor, state, IBUS_KEY_i);
        expectLastContext(server, "今日は", 3);
        typeKey(executor, state, IBUS_KEY_Return);
        typeKey(executor, state, IBUS_KEY_u);
        expectLastContext(server, "今日は愛", 4);
        typeKey(executor, state, IBUS_KEY_Escape);

        // アプリが確定後の周辺テキストを報告した後は、新しい内容を使う
        runOnWorker(executor, [&] { state->setSurroundingText("今日は愛です", 4, 4); });
        typeKey(executor, state, IBUS_KEY_u);
        expectLastContext(server, "今日は愛です", 4);
        typeKey(executor, state, IBUS_KEY_Escape);

        // 直接変換 ([F7]) で確定してから続けて入力すると、確定した文字列を追記する
        runOnWorker(executor, [&] { state->setSurroundingText("今日は", 3, 3); });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_i);
        typeKey(executor, state, IBUS_KEY_F7);
        typeKey(executor, state, IBUS_KEY_u);
        expectLastContext(server, "今日はアイ", 5);
        typeKey(executor, state, IBUS_KEY_Escape);

        // 確定前に生成された組成中の値が確定後に遅れて届いても、確定した文字列を含む内容を使う
        typeKey(executor, state, IBUS_KEY_BackSpace);
        runOnWorker(executor, [&] { state->setSurroundingText("今日は", 3, 3); });
        typeKey(executor, state, IBUS_KEY_a);
        runOnWorker(executor, [&] { state->setSurroundingText("今日はあ", 3, 3); });
        typeKey(executor, state, IBUS_KEY_i);
        typeKey(executor, state, IBUS_KEY_Return);
        runOnWorker(executor, [&] { state->setSurroundingText("今日はあい", 3, 3); });
        typeKey(executor, state, IBUS_KEY_u);
        expectLastContext(server, "今日は愛", 4);
        typeKey(executor, state, IBUS_KEY_Escape);

        // 持ち越し中に[Shift]+[Space]で確定した空白は、アプリが空白の前までしか反映していなくても残る
        runOnWorker(executor, [&] {
            state->processKeyEvent(IBUS_KEY_space, 0, IBUS_SHIFT_MASK);
            state->processKeyEvent(IBUS_KEY_space, 0, IBUS_SHIFT_MASK | IBUS_RELEASE_MASK);
            state->setSurroundingText("今日は愛", 4, 4);
        });
        typeKey(executor, state, IBUS_KEY_u);
        expectLastContext(server, "今日は愛 ", 5);
        typeKey(executor, state, IBUS_KEY_Escape);

        // 確定の反映で持ち越しを捨てた後に[Shift]+[Space]で確定した空白も、反映前の次の組成へ残る
        typeKey(executor, state, IBUS_KEY_BackSpace);
        runOnWorker(executor, [&] { state->setSurroundingText("今日は", 3, 3); });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_i);
        typeKey(executor, state, IBUS_KEY_Return);
        runOnWorker(executor, [&] {
            state->setSurroundingText("今日は愛", 4, 4);
            state->processKeyEvent(IBUS_KEY_space, 0, IBUS_SHIFT_MASK);
            state->processKeyEvent(IBUS_KEY_space, 0, IBUS_SHIFT_MASK | IBUS_RELEASE_MASK);
        });
        typeKey(executor, state, IBUS_KEY_u);
        expectLastContext(server, "今日は愛 ", 5);
        typeKey(executor, state, IBUS_KEY_Escape);

        // 右文脈をOFFで読み込んだ後、設定でONにする
        server.setRightContext(false);
        runOnWorker(executor, [&] { state->invalidateServerProfile(); });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_Escape);
        auto snapshot = state->ingressSnapshot();
        assert(snapshot.profileLoaded);
        assert(!snapshot.surroundingGate);
        server.setRightContext(true);
        server.setRevision(2);
        // [Shift]の押下はプロファイルを再読込する前にサーバと通信し、新しいリビジョンを観測する
        runOnWorker(executor, [&] { state->processKeyEvent(IBUS_KEY_Shift_L, 0, 0); });
        snapshot = state->ingressSnapshot();
        assert(!snapshot.composing);
        assert(hazkey::ibus::HazkeyFrontend::isSurroundingGateCandidate(
            IBUS_KEY_i, 0, snapshot.composing, snapshot.listFocused, snapshot.profileLoaded,
            snapshot.surroundingGate, snapshot.keypadInputMode));
        runOnWorker(executor, [&] { state->processKeyEvent(IBUS_KEY_Shift_L, 0, IBUS_RELEASE_MASK); });

        runOnWorker(executor, [&] { state->focusOut(); });
        executor.shutdown();
    }
    rmdir(root);
    std::cout << "surrounding text wiring: OK\n";
}

void testGatedFirstInputDiscardedAfterSecureRequest() {
    char rootTemplate[] = "/tmp/hazkey-ibus-secure-gate-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    {
        SurroundingFakeServer server(socketPath);
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                   IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });

        state->requestSecureInput(true, 1);
        runOnWorker(executor, [&] {
            state->resumeGatedInput(IBUS_KEY_a, 0, 0, true);
        });
        assert(server.inputChars() == 0);
        assert(server.romaji().empty());
        executor.shutdown();
    }
    rmdir(root);
    std::cout << "gated first input discarded after secure request: OK\n";
}

void testCompleteCandidateDoesNotCompleteAfterSecureRequest() {
    char rootTemplate[] = "/tmp/hazkey-ibus-secure-candidate-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        server.setSelectableCandidates(true);
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                   IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_Tab);

        runOnWorker(executor, [&] { state->invalidateServerProfile(); });
        server.blockNextConfig();
        executor.submit([&] {
            state->processKeyEvent(IBUS_KEY_Return, 0, 0);
        });
        assert(server.waitForBlockedContext(std::chrono::seconds(2)));
        state->requestSecureInput(true, 1);
        state->requestSecureInput(false, 2);
        server.releaseBlockedContext();
        executor.drainAndWait();
        assert(server.prefixCompletions() == 0);

        runOnWorker(executor, [&] {
            state->setOperationEpoch(2, 0);
            state->setSecureInput(false);
        });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_Return);
        assert(server.prefixCompletions() == 1);

        executor.shutdown();
    }
    rmdir(root);
    std::cout << "candidate completion discarded after secure request: OK\n";
}

/**
 * @brief 安全入力への切替より前に積まれたキー処理が、確定・学習しないことを検証する
 *
 * メインループのsetContentType()は、ワーカーのキューに積まれた[Return]より先にrequestSecureInput()を呼ぶ
 * その後に実行される[Return]は処理されずに未処理を返し、サーバへ確定 (学習) を送らず、組成を破棄する
 */
void testQueuedKeyAfterSecureRequestIsDiscarded() {
    char rootTemplate[] = "/tmp/hazkey-ibus-secure-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS | IBUS_CAP_PROPERTY);
            state->focusIn();
        });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_i);
        assert(server.romaji() == "ai");

        // メインループ上の切替 (setContentType()) は、積まれた[Return]の実行より先に通知する
        state->requestSecureInput(true, 1);
        gboolean handled = TRUE;
        runOnWorker(executor, [&] { handled = state->processKeyEvent(IBUS_KEY_Return, 0, 0); });
        assert(handled == FALSE);
        assert(server.prefixCompletions() == 0);
        assert(server.romaji().empty());
        assert(!state->ingressSnapshot().composing);

        // 安全入力中のフォーカスアウトも、組成を確定しない
        runOnWorker(executor, [&] {
            state->focusOut();
            state->setSecureInput(true);
        });
        assert(server.prefixCompletions() == 0);

        // 解除後は通常どおり確定できる
        state->requestSecureInput(false, 2);
        runOnWorker(executor, [&] {
            state->setOperationEpoch(2, 0);
            state->setSecureInput(false);
            state->focusIn();
        });
        typeKey(executor, state, IBUS_KEY_a);
        typeKey(executor, state, IBUS_KEY_Return);
        assert(server.prefixCompletions() == 1);

        runOnWorker(executor, [&] { state->focusOut(); });
        executor.shutdown();
    }
    rmdir(root);
    std::cout << "queued key after secure request is discarded: OK\n";
}

/**
 * @brief エンジンがアプリへ転送したキー (ForwardKeyEventシグナル) を記録する
 *
 * D-Busのフィルタはワーカースレッドで呼ばれるため、記録は排他する
 */
class EngineSignalRecorder {
   public:
    struct Event {
        guint keyval;
        guint keycode;
        guint state;
    };
    /** @brief IBusTextへ付与された1件の装飾属性 */
    struct Attribute {
        int type;        ///< 属性種別 (IBusAttrType)
        int value;       ///< 属性値 (下線種別やプリエディットヒント)
        int startIndex;  ///< 適用開始の符号点位置 (含む)
        int endIndex;    ///< 適用終了の符号点位置 (含まない)
    };
    /** @brief UpdatePreeditTextシグナルの受信内容 */
    struct PreeditSignal {
        std::string text;                   ///< 表示するpreedit文字列
        guint cursorPos = 0;                ///< 符号点単位のカーソル位置
        bool visible = false;               ///< preeditを表示するか
        guint mode = 0;                     ///< フォーカス離脱時の扱い (IBusPreeditFocusMode)
        std::vector<Attribute> attributes;  ///< 文字列へ付与された装飾属性一覧
    };
    /** @brief UpdateLookupTableシグナルの受信内容 */
    struct LookupSignal {
        bool visible = false;                   ///< 候補テーブルを表示するか
        guint cursorPos = 0;                    ///< 候補テーブルのカーソル位置
        bool cursorVisible = false;             ///< 候補カーソルがフォーカス表示か
        std::vector<std::string> candidates;    ///< 候補テーブルに並ぶ表示文字列
    };
    /** @brief UpdateAuxiliaryTextシグナルの受信内容 */
    struct AuxiliaryTextSignal {
        std::string text;     ///< 補助テキストの文字列
        bool visible = false;  ///< 補助テキストを表示するか
    };
    /** @brief 時系列で記録するUI系D-Busシグナルの種別 */
    enum class UiKind {
        Preedit,      ///< UpdatePreeditTextシグナル
        HidePreedit,  ///< HidePreeditTextシグナル
        Lookup,       ///< UpdateLookupTableシグナル
        HideLookup,   ///< HideLookupTableシグナル
    };
    /** @brief 受信順に保持するUI系D-Busシグナル1件 */
    struct UiSignal {
        UiKind kind;            ///< シグナル種別
        PreeditSignal preedit;  ///< Preedit時の詳細情報
        LookupSignal lookup;    ///< Lookup時の詳細情報
    };

    static GDBusMessage* filter(GDBusConnection*, GDBusMessage* message,
                                gboolean incoming, gpointer data) {
        if (!incoming ||
            g_dbus_message_get_message_type(message) !=
                G_DBUS_MESSAGE_TYPE_SIGNAL) {
            return message;
        }
        auto* self = static_cast<EngineSignalRecorder*>(data);
        const gchar* member = g_dbus_message_get_member(message);
        if (g_strcmp0(member, "ForwardKeyEvent") == 0) {
            Event event{};
            g_variant_get(g_dbus_message_get_body(message), "(uuu)",
                          &event.keyval, &event.keycode, &event.state);
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->events_.push_back(event);
        } else if (g_strcmp0(member, "CommitText") == 0) {
            std::string committed;
            GVariant* serialized = nullptr;
            g_variant_get(g_dbus_message_get_body(message), "(v)", &serialized);
            if (serialized != nullptr) {
                IBusSerializable* object = ibus_serializable_deserialize(serialized);
                if (object != nullptr && IBUS_IS_TEXT(object)) {
                    committed = ibus_text_get_text(IBUS_TEXT(object));
                }
                if (object != nullptr) {
                    g_object_unref(object);
                }
                g_variant_unref(serialized);
            }
            std::lock_guard<std::mutex> lock(self->mutex_);
            ++self->commitTextCount_;
            self->commitTexts_.push_back(std::move(committed));
        } else if (g_strcmp0(member, "UpdatePreeditText") == 0) {
            PreeditSignal signal;
            GVariant* serialized = nullptr;
            gboolean visible = FALSE;
            guint mode = 0;
            g_variant_get(g_dbus_message_get_body(message), "(vubu)",
                          &serialized, &signal.cursorPos, &visible, &mode);
            signal.mode = mode;
            signal.visible = visible != FALSE;
            if (serialized != nullptr) {
                IBusSerializable* object = ibus_serializable_deserialize(serialized);
                if (object != nullptr && IBUS_IS_TEXT(object)) {
                    IBusText* text = IBUS_TEXT(object);
                    signal.text = ibus_text_get_text(text);
                    IBusAttrList* attrs = ibus_text_get_attributes(text);
                    if (attrs != nullptr) {
                        const guint count = IBUS_ATTR_LIST(attrs)->attributes->len;
                        for (guint i = 0; i < count; ++i) {
                            IBusAttribute* attr = ibus_attr_list_get(attrs, i);
                            if (attr == nullptr) {
                                continue;
                            }
                            signal.attributes.push_back(
                                {static_cast<int>(ibus_attribute_get_attr_type(attr)),
                                 static_cast<int>(ibus_attribute_get_value(attr)),
                                 static_cast<int>(ibus_attribute_get_start_index(attr)),
                                 static_cast<int>(ibus_attribute_get_end_index(attr))});
                        }
                    }
                }
                if (object != nullptr) {
                    g_object_unref(object);
                }
                g_variant_unref(serialized);
            }
            std::lock_guard<std::mutex> lock(self->mutex_);
            ++self->preeditUpdateCount_;
            self->uiSignals_.push_back({UiKind::Preedit, std::move(signal), {}});
        } else if (g_strcmp0(member, "HidePreeditText") == 0) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            ++self->hidePreeditCount_;
            self->uiSignals_.push_back({UiKind::HidePreedit, {}, {}});
        } else if (g_strcmp0(member, "UpdateLookupTable") == 0) {
            LookupSignal signal;
            GVariant* serialized = nullptr;
            gboolean visible = FALSE;
            g_variant_get(g_dbus_message_get_body(message), "(vb)", &serialized,
                          &visible);
            signal.visible = visible != FALSE;
            if (serialized != nullptr) {
                IBusSerializable* object = ibus_serializable_deserialize(serialized);
                if (object != nullptr && IBUS_IS_LOOKUP_TABLE(object)) {
                    IBusLookupTable* table = IBUS_LOOKUP_TABLE(object);
                    signal.cursorPos = ibus_lookup_table_get_cursor_pos(table);
                    signal.cursorVisible =
                        ibus_lookup_table_is_cursor_visible(table) != FALSE;
                    const guint count =
                        ibus_lookup_table_get_number_of_candidates(table);
                    signal.candidates.reserve(count);
                    for (guint i = 0; i < count; ++i) {
                        IBusText* candidate =
                            ibus_lookup_table_get_candidate(table, i);
                        const gchar* text =
                            candidate != nullptr ? ibus_text_get_text(candidate)
                                                 : nullptr;
                        signal.candidates.emplace_back(text != nullptr ? text
                                                                       : "");
                    }
                }
                if (object != nullptr) {
                    g_object_unref(object);
                }
                g_variant_unref(serialized);
            }
            std::lock_guard<std::mutex> lock(self->mutex_);
            ++self->lookupTableUpdateCount_;
            self->uiSignals_.push_back({UiKind::Lookup, {}, signal});
        } else if (g_strcmp0(member, "HideLookupTable") == 0) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            ++self->hideLookupTableCount_;
            self->uiSignals_.push_back({UiKind::HideLookup, {}, {}});
        } else if (g_strcmp0(member, "UpdateAuxiliaryText") == 0) {
            AuxiliaryTextSignal signal;
            GVariant* serialized = nullptr;
            gboolean visible = FALSE;
            g_variant_get(g_dbus_message_get_body(message), "(vb)", &serialized,
                          &visible);
            signal.visible = visible != FALSE;
            if (serialized != nullptr) {
                IBusSerializable* object = ibus_serializable_deserialize(serialized);
                if (object != nullptr && IBUS_IS_TEXT(object)) {
                    signal.text = ibus_text_get_text(IBUS_TEXT(object));
                }
                if (object != nullptr) {
                    g_object_unref(object);
                }
                g_variant_unref(serialized);
            }
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->auxiliaryTexts_.push_back(std::move(signal));
        } else if (g_strcmp0(member, "DeleteSurroundingText") == 0) {
            gint offset = 0;
            guint nchars = 0;
            g_variant_get(g_dbus_message_get_body(message), "(iu)", &offset,
                          &nchars);
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->deleteSurroundings_.emplace_back(offset, nchars);
        } else if (g_strcmp0(member, "UpdateProperty") == 0) {
            GVariant* serialized = nullptr;
            g_variant_get(g_dbus_message_get_body(message), "(v)", &serialized);
            if (serialized != nullptr) {
                IBusSerializable* object = ibus_serializable_deserialize(serialized);
                if (object != nullptr && IBUS_IS_PROPERTY(object) &&
                    g_strcmp0(ibus_property_get_key(IBUS_PROPERTY(object)),
                              "InputMode") == 0) {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->inputModeLabels_.emplace_back(ibus_text_get_text(
                        ibus_property_get_label(IBUS_PROPERTY(object))));
                }
                if (object != nullptr) {
                    g_object_unref(object);
                }
                g_variant_unref(serialized);
            }
        } else if (g_strcmp0(member, "TestSyncBarrier") == 0) {
            guint barrierId = 0;
            g_variant_get(g_dbus_message_get_body(message), "(u)", &barrierId);
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->lastSyncBarrier_ = barrierId;
        }
        return message;
    }

    std::vector<Event> events() {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

    int commitTextCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return commitTextCount_;
    }

    std::vector<std::string> commitTexts() {
        std::lock_guard<std::mutex> lock(mutex_);
        return commitTexts_;
    }

    int preeditUpdateCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return preeditUpdateCount_;
    }

    int lookupTableUpdateCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lookupTableUpdateCount_;
    }

    int hideLookupTableCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return hideLookupTableCount_;
    }

    /** @brief HidePreeditTextの受信回数を返す */
    int hidePreeditCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return hidePreeditCount_;
    }

    /** @brief 最後に受信した同期マーカーTestSyncBarrierの連番を返す */
    guint lastSyncBarrier() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lastSyncBarrier_;
    }

    /** @brief DeleteSurroundingTextシグナルの受信履歴 (offset, nchars) を返す */
    std::vector<std::pair<gint, guint>> deleteSurroundings() {
        std::lock_guard<std::mutex> lock(mutex_);
        return deleteSurroundings_;
    }

    /** @brief 受信順に記録したUI系シグナル一覧のコピーを返す */
    std::vector<UiSignal> uiSignals() {
        std::lock_guard<std::mutex> lock(mutex_);
        return uiSignals_;
    }

    /** @brief 入力モードのプロパティ更新で受信したラベルの一覧を返す */
    std::vector<std::string> inputModeLabels() {
        std::lock_guard<std::mutex> lock(mutex_);
        return inputModeLabels_;
    }

    /** @brief 受信順に記録したUpdateAuxiliaryTextの一覧を返す */
    std::vector<AuxiliaryTextSignal> auxiliaryTexts() {
        std::lock_guard<std::mutex> lock(mutex_);
        return auxiliaryTexts_;
    }

   private:
    std::mutex mutex_;
    std::vector<Event> events_;
    int commitTextCount_ = 0;
    std::vector<std::string> commitTexts_;
    int preeditUpdateCount_ = 0;
    int lookupTableUpdateCount_ = 0;
    int hideLookupTableCount_ = 0;
    int hidePreeditCount_ = 0;       ///< HidePreeditTextの受信回数
    guint lastSyncBarrier_ = 0;      ///< 最後に受信したTestSyncBarrierの連番
    std::vector<UiSignal> uiSignals_;  ///< 受信順に記録したUI系シグナル列
    std::vector<AuxiliaryTextSignal> auxiliaryTexts_;  ///< 受信順に記録した補助テキスト更新列
    std::vector<std::string> inputModeLabels_;  ///< 受信した入力モードのラベル列
    std::vector<std::pair<gint, guint>> deleteSurroundings_;  ///< 受信したDeleteSurroundingTextの (offset, nchars) 一覧
};

bool pumpMainLoopUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        while (g_main_context_iteration(nullptr, FALSE)) {
        }
        if (done()) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        g_usleep(1000);
    }
}

void settleFrontend() {
    pumpMainLoopUntil([] { return false; }, std::chrono::milliseconds(200));
}

void sendKey(HazkeyFrontend& frontend, guint keyval, guint keycode) {
    frontend.processKeyEvent(keyval, keycode, 0);
    settleFrontend();
    frontend.processKeyEvent(keyval, keycode, IBUS_RELEASE_MASK);
    settleFrontend();
}

void testCandidateDigitKeyActionWiring() {
    struct Scenario {
        std::optional<bool> moveCursor;
        int pageSize;
        std::vector<std::pair<std::string, std::string>> candidates;
    };
    struct Driver {
        hazkey::frontend::SerialTaskExecutor& executor;
        std::shared_ptr<HazkeyState> state;
        std::function<gboolean(guint, guint)> press;

        void type(guint keyval) const {
            typeKey(executor, state, keyval);
        }
    };
    const auto makeCandidates = [](int count) {
        std::vector<std::pair<std::string, std::string>> candidates;
        for (int index = 0; index < count; ++index) {
            candidates.emplace_back("candidate" + std::to_string(index), "");
        }
        return candidates;
    };

    char rootTemplate[] = "/tmp/hazkey-ibus-candidate-digits-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." +
        std::to_string(getuid()) + ".sock";

    const auto run = [&](Scenario scenario, const auto& body) {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        server.setCandidateDigitKeyAction(scenario.moveCursor);
        server.setCandidatePageSize(scenario.pageSize);
        server.setCandidates(std::move(scenario.candidates));
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT |
                                   IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                   IBUS_CAP_PROPERTY |
                                   IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });
        const auto press = [&](guint keyval, guint modifiers) {
            gboolean handled = FALSE;
            runOnWorker(executor, [&] {
                handled = state->processKeyEvent(keyval, 0, modifiers);
                state->processKeyEvent(keyval, 0,
                                       modifiers | IBUS_RELEASE_MASK);
            });
            return handled;
        };
        const Driver driver{executor, state, press};
        body(server, driver);
        executor.shutdown();
    };

    run(Scenario{false, 9, makeCandidates(10)},
        [&](SurroundingFakeServer& server, const Driver& driver) {
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            const int inputCount = server.inputChars();
            assert(server.suggestCandidateRequests() > 0);
            assert(driver.press(IBUS_KEY_KP_End, 0) == FALSE);
            assert(driver.press(IBUS_KEY_0, 0) == TRUE);
            assert(driver.press(IBUS_KEY_KP_0, IBUS_MOD2_MASK) == TRUE);
            assert(server.prefixCompletions() == 0);
            assert(server.inputChars() == inputCount);
        });

    run(Scenario{false, 10, makeCandidates(10)},
        [&](SurroundingFakeServer& server, const Driver& driver) {
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            assert(driver.press(IBUS_KEY_KP_3, 0) == TRUE);
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            assert(driver.press(IBUS_KEY_KP_0, IBUS_MOD2_MASK) == TRUE);
            assert(server.completedCandidateIndices() ==
                   (std::vector<int>{2, 9}));
        });

    run(Scenario{false, 9,
                 {{"candidate0", ""}, {"first-clause", "い"},
                  {"next-clause", ""}, {"candidate3", ""}}},
        [&](SurroundingFakeServer& server, const Driver& driver) {
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            assert(driver.press(IBUS_KEY_2, 0) == TRUE);
            assert(server.completedCandidateIndices() ==
                   std::vector<int>{1});
            assert(driver.press(IBUS_KEY_3, 0) == TRUE);
            assert(server.completedCandidateIndices() ==
                   (std::vector<int>{1, 2}));
        });

    run(Scenario{false, 9, makeCandidates(12)},
        [&](SurroundingFakeServer& server, const Driver& driver) {
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            assert(driver.press(IBUS_KEY_Right, 0) == TRUE);
            assert(driver.press(IBUS_KEY_1, 0) == TRUE);
            assert(server.completedCandidateIndices() ==
                   std::vector<int>{9});
        });

    for (const bool moveCursor : {false, true}) {
        run(Scenario{moveCursor, 9, makeCandidates(3)},
            [&](SurroundingFakeServer& server, const Driver& driver) {
                driver.type(IBUS_KEY_a);
                driver.type(IBUS_KEY_Tab);
                assert(driver.press(IBUS_KEY_2, IBUS_MOD1_MASK) == TRUE);
                assert(server.completedCandidateIndices() ==
                       std::vector<int>{1});
            });
    }

    for (const guint modifier : {IBUS_SHIFT_MASK, IBUS_MOD5_MASK}) {
        run(Scenario{true, 9, makeCandidates(3)},
            [&](SurroundingFakeServer& server, const Driver& driver) {
                driver.type(IBUS_KEY_a);
                driver.type(IBUS_KEY_Tab);
                const int inputCount = server.inputChars();
                assert(driver.press(IBUS_KEY_2, modifier) == TRUE);
                assert(server.completedCandidateIndices() ==
                       std::vector<int>{1});
                assert(server.inputChars() == inputCount);
            });
    }

    run(Scenario{std::nullopt, 9, makeCandidates(3)},
        [&](SurroundingFakeServer& server, const Driver& driver) {
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            assert(driver.press(IBUS_KEY_2, 0) == TRUE);
            assert(server.completedCandidateIndices() ==
                   std::vector<int>{1});
        });

    rmdir(root);
    std::cout << "candidate digit action wiring: OK\n";
}

/// かな入力での候補選択中の数字段と、[ろ]・[を]・[¥]キーの種類の送信を確認する
void testJisKanaKeyWiring() {
    using hazkey::commands::InputChar;
    char rootTemplate[] = "/tmp/hazkey-ibus-jis-kana-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." +
        std::to_string(getuid()) + ".sock";

    const auto run = [&](std::optional<bool> kanaDigitRow, const auto& body) {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        server.setKanaDigitRowInput(kanaDigitRow);
        server.setCandidates({{"candidate0", ""}, {"candidate1", ""},
                              {"candidate2", ""}});
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT |
                                   IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                   IBUS_CAP_PROPERTY |
                                   IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });
        const auto press = [&](guint keyval, guint keycode, guint modifiers) {
            runOnWorker(executor, [&] {
                // [Shift]はアプリケーションへ渡すため、消費しない
                assert(state->processKeyEvent(keyval, keycode, modifiers) ==
                       (keyval == IBUS_KEY_Shift_L ? FALSE : TRUE));
                state->processKeyEvent(keyval, keycode,
                                       modifiers | IBUS_RELEASE_MASK);
            });
        };
        body(server, press);
        executor.shutdown();
    };

    // 未入力時・入力中・候補の選択中のどの経路でも、キーの種類を送る
    run(true, [](SurroundingFakeServer& server, const auto& press) {
        press(IBUS_KEY_backslash, 89, 0);
        press(IBUS_KEY_yen, 124, 0);
        press(IBUS_KEY_backslash, 124, 0);
        press(IBUS_KEY_Tab, 15, 0);
        press(IBUS_KEY_0, 11, IBUS_SHIFT_MASK);
        assert(server.jisKanaKeys() ==
               (std::vector<InputChar::JisKanaKey>{
                   InputChar::JIS_KANA_KEY_RO, InputChar::JIS_KANA_KEY_YEN,
                   InputChar::JIS_KANA_KEY_UNSPECIFIED,
                   InputChar::JIS_KANA_KEY_WO}));
        assert(server.inputCharRequests().back().first == "0");
    });

    // 数字段はかなを入力し、テンキーと[Alt] + 数字は候補を選ぶ
    run(true, [](SurroundingFakeServer& server, const auto& press) {
        press(IBUS_KEY_a, 30, 0);
        press(IBUS_KEY_Tab, 15, 0);
        press(IBUS_KEY_3, 4, 0);
        assert(server.inputCharRequests().back() ==
               (std::pair<std::string, bool>{"3", false}));
        const int inputCount = server.inputChars();
        press(IBUS_KEY_Tab, 15, 0);
        press(IBUS_KEY_KP_2, 80, IBUS_MOD2_MASK);
        press(IBUS_KEY_a, 30, 0);
        press(IBUS_KEY_Tab, 15, 0);
        press(IBUS_KEY_3, 4, IBUS_MOD1_MASK);
        assert(server.inputChars() == inputCount + 1);
        const auto completed = server.completedCandidateIndices();
        assert(completed.size() >= 2);
        assert(std::vector<int>(completed.end() - 2, completed.end()) ==
               (std::vector<int>{1, 2}));
    });

    // 直接入力では、設定がONでも数字段で候補を選び、OFFでも[Shift] + [0]で「を」を入力しない
    for (const bool setting : {true, false}) {
        run(setting, [](SurroundingFakeServer& server, const auto& press) {
            server.setDirectInputMode(true);
            press(IBUS_KEY_a, 30, 0);
            press(IBUS_KEY_Tab, 15, 0);
            press(IBUS_KEY_0, 11, IBUS_SHIFT_MASK);
            assert(server.inputChars() == 1);
            assert(server.completedCandidateIndices().empty());
            press(IBUS_KEY_3, 4, 0);
            assert(server.inputChars() == 1);
            assert(server.completedCandidateIndices() == std::vector<int>{2});
        });
    }

    // 候補の選択中に[Shift]の単独押下で直接入力へ切り替えた直後の数字段も、候補を選ぶ
    run(true, [](SurroundingFakeServer& server, const auto& press) {
        press(IBUS_KEY_a, 30, 0);
        press(IBUS_KEY_Tab, 15, 0);
        server.setDirectInputOnShiftTap();
        press(IBUS_KEY_Shift_L, 42, 0);
        press(IBUS_KEY_3, 4, 0);
        assert(server.inputChars() == 1);
        assert(server.completedCandidateIndices() == std::vector<int>{2});
    });

    // 設定がOFFの場合と、かな入力でない場合は、数字段で候補を選ぶ
    // 設定がOFFでも「JIS Kana」が有効なら、[Shift] + [0]は「を」を入力する
    for (const std::optional<bool> setting :
         {std::optional<bool>{false}, std::optional<bool>{}}) {
        run(setting, [setting](SurroundingFakeServer& server, const auto& press) {
            press(IBUS_KEY_a, 30, 0);
            press(IBUS_KEY_Tab, 15, 0);
            press(IBUS_KEY_3, 4, 0);
            assert(server.inputChars() == 1);
            assert(server.completedCandidateIndices() == std::vector<int>{2});

            press(IBUS_KEY_a, 30, 0);
            press(IBUS_KEY_Tab, 15, 0);
            const int inputCount = server.inputChars();
            press(IBUS_KEY_0, 11, IBUS_SHIFT_MASK);
            if (setting.has_value()) {
                assert(server.inputChars() == inputCount + 1);
                assert(server.jisKanaKeys().back() ==
                       InputChar::JIS_KANA_KEY_WO);
            } else {
                assert(server.inputChars() == inputCount);
            }
        });
    }

    rmdir(root);
    std::cout << "jis kana key wiring: OK\n";
}

void testCandidateDigitMoveCursorUiWiring() {
    char rootTemplate[] = "/tmp/hazkey-ibus-candidate-digit-ui-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." +
        std::to_string(getuid()) + ".sock";

    ibus_init();
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    GDBusConnection* connections[2] = {nullptr, nullptr};
    for (int index = 0; index < 2; ++index) {
        GError* error = nullptr;
        GSocket* socket = g_socket_new_from_fd(fds[index], &error);
        assert(socket != nullptr);
        GSocketConnection* stream =
            g_socket_connection_factory_create_connection(socket);
        g_object_unref(socket);
        gchar* guid = index == 0 ? g_dbus_generate_guid() : nullptr;
        g_dbus_connection_new(
            G_IO_STREAM(stream), guid,
            index == 0 ? G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER
                       : G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
            nullptr, nullptr,
            [](GObject*, GAsyncResult* result, gpointer data) {
                *static_cast<GDBusConnection**>(data) =
                    g_dbus_connection_new_finish(result, nullptr);
            },
            &connections[index]);
        g_free(guid);
        g_object_unref(stream);
    }
    assert(pumpMainLoopUntil(
        [&] { return connections[0] != nullptr && connections[1] != nullptr; },
        std::chrono::milliseconds(5000)));

    EngineSignalRecorder recorder;
    const guint filterId = g_dbus_connection_add_filter(
        connections[1], &EngineSignalRecorder::filter, &recorder, nullptr);
    IBusEngine* engine = ibus_engine_new(
        "hazkey-test", "/org/freedesktop/IBus/Engine/1", connections[0]);
    assert(engine != nullptr);
    hazkey::frontend::setMainLoopPoster([](std::function<void()> task) {
        auto* heapTask = new std::function<void()>(std::move(task));
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                (*static_cast<std::function<void()>*>(data))();
                return G_SOURCE_REMOVE;
            },
            heapTask, [](gpointer data) {
                delete static_cast<std::function<void()>*>(data);
            });
    });

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        server.setCandidateDigitKeyAction(true);
        server.setCandidatePageSize(9);
        std::vector<std::pair<std::string, std::string>> candidates;
        for (int index = 0; index < 10; ++index) {
            candidates.emplace_back("candidate" + std::to_string(index), "");
        }
        server.setCandidates(std::move(candidates));
        auto frontend = std::make_shared<HazkeyFrontend>(engine);
        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT |
                                  IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                  IBUS_CAP_PROPERTY);
        frontend->focusIn();
        settleFrontend();
        sendKey(*frontend, IBUS_KEY_a, 38);
        sendKey(*frontend, IBUS_KEY_Tab, 23);
        const int inputCount = server.inputChars();
        assert(server.suggestCandidateRequests() > 0);
        assert(frontend->processKeyEvent(IBUS_KEY_0, 0, 0) == TRUE);
        settleFrontend();
        frontend->processKeyEvent(IBUS_KEY_0, 0, IBUS_RELEASE_MASK);
        settleFrontend();
        assert(server.prefixCompletions() == 0);
        assert(server.inputChars() == inputCount);
        assert(recorder.commitTextCount() == 0);
        const int preeditUpdates = recorder.preeditUpdateCount();
        const int lookupUpdates = recorder.lookupTableUpdateCount();
        const int hiddenLookups = recorder.hideLookupTableCount();
        sendKey(*frontend, IBUS_KEY_2, 11);
        assert(server.prefixCompletions() == 0);
        assert(recorder.commitTextCount() == 0);
        assert(recorder.preeditUpdateCount() == preeditUpdates + 1);
        assert(recorder.lookupTableUpdateCount() == lookupUpdates + 1);
        assert(recorder.hideLookupTableCount() == hiddenLookups);
        sendKey(*frontend, IBUS_KEY_Return, 36);
        assert(server.completedCandidateIndices() == std::vector<int>{1});
        assert(recorder.commitTextCount() == 1);
        frontend->focusOut();
        settleFrontend();
        frontend->retire();
        settleFrontend();
    }
    hazkey::frontend::setMainLoopPoster(nullptr);
    g_dbus_connection_remove_filter(connections[1], filterId);
    g_object_unref(engine);
    for (GDBusConnection* connection : connections) {
        g_dbus_connection_close_sync(connection, nullptr, nullptr);
        g_object_unref(connection);
    }
    rmdir(root);
    std::cout << "candidate digit cursor UI wiring: OK\n";
}

/**
 * @brief フレームワークに転送させた押下の解放が、バリアで消費されてもアプリへ届くことを検証する
 *
 * IBusデーモンは使わず、socketpairで結んだピア間D-Bus接続の片側に実際のIBusEngineを置き、
 * 他方でエンジンが送るForwardKeyEventシグナルを受け取る
 *
 * - 設定変更を観測した[Shift]押下の後、ワーカーはプロファイル未読込を報告し、解放はバリアで消費される
 *   押下はFALSEを返してフレームワークが転送済みのため、解放も転送して対にする
 * - 消費しない押下の処理が終わる前に来た解放 (未処理操作の残存によるバリア) も同じく転送する
 */
void testFrontendForwardsReleaseOfFrameworkForwardedPress() {
    char rootTemplate[] = "/tmp/hazkey-ibus-forward-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    // 共有コネクタは前のテストの切断済みソケットへ一度書き込んでから再接続する
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    ibus_init();
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    GDBusConnection* connections[2] = {nullptr, nullptr};
    for (int i = 0; i < 2; ++i) {
        GError* error = nullptr;
        GSocket* socket = g_socket_new_from_fd(fds[i], &error);
        assert(socket != nullptr);
        GSocketConnection* stream = g_socket_connection_factory_create_connection(socket);
        g_object_unref(socket);
        gchar* guid = i == 0 ? g_dbus_generate_guid() : nullptr;
        g_dbus_connection_new(
            G_IO_STREAM(stream), guid,
            i == 0 ? G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER
                   : G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
            nullptr, nullptr,
            [](GObject*, GAsyncResult* result, gpointer data) {
                *static_cast<GDBusConnection**>(data) = g_dbus_connection_new_finish(result, nullptr);
            },
            &connections[i]);
        g_free(guid);
        g_object_unref(stream);
    }
    assert(pumpMainLoopUntil([&] { return connections[0] != nullptr && connections[1] != nullptr; },
                             std::chrono::milliseconds(5000)));

    EngineSignalRecorder recorder;
    const guint filterId =
        g_dbus_connection_add_filter(connections[1], &EngineSignalRecorder::filter, &recorder, nullptr);
    IBusEngine* engine =
        ibus_engine_new("hazkey-test", "/org/freedesktop/IBus/Engine/1", connections[0]);
    assert(engine != nullptr);
    hazkey::frontend::setMainLoopPoster([](std::function<void()> task) {
        auto* heapTask = new std::function<void()>(std::move(task));
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                (*static_cast<std::function<void()>*>(data))();
                return G_SOURCE_REMOVE;
            },
            heapTask, [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
    });

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        auto frontend = std::make_shared<HazkeyFrontend>(engine);
        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS | IBUS_CAP_PROPERTY);
        frontend->focusIn();
        settleFrontend();
        // 最初の入力でプロファイルを読み込む
        sendKey(*frontend, IBUS_KEY_a, 38);
        sendKey(*frontend, IBUS_KEY_Escape, 9);
        assert(recorder.events().empty());

        // 設定の適用後、[Shift]押下の通信が新しいリビジョンを観測する
        server.setRevision(7);
        assert(frontend->processKeyEvent(IBUS_KEY_Shift_L, 50, 0) == FALSE);
        settleFrontend();
        assert(frontend->processKeyEvent(IBUS_KEY_Shift_L, 50, IBUS_SHIFT_MASK | IBUS_RELEASE_MASK) ==
               TRUE);
        const bool shiftReleaseForwarded =
            pumpMainLoopUntil([&] { return recorder.events().size() >= 1; }, std::chrono::milliseconds(1000));
        if (!shiftReleaseForwarded) {
            std::cerr << "  [Shift] release consumed by the barrier was not forwarded\n";
        }
        assert(shiftReleaseForwarded);
        auto events = recorder.events();
        assert(events[0].keyval == IBUS_KEY_Shift_L);
        assert(events[0].keycode == 50);
        assert(events[0].state == (IBUS_SHIFT_MASK | IBUS_RELEASE_MASK));

        // プロファイルを読み直してから、消費しない押下の直後 (処理の完了前) に解放する
        sendKey(*frontend, IBUS_KEY_a, 38);
        sendKey(*frontend, IBUS_KEY_Escape, 9);
        assert(frontend->processKeyEvent(IBUS_KEY_Left, 113, 0) == FALSE);
        assert(frontend->processKeyEvent(IBUS_KEY_Left, 113, IBUS_RELEASE_MASK) == TRUE);
        const bool leftReleaseForwarded =
            pumpMainLoopUntil([&] { return recorder.events().size() >= 2; }, std::chrono::milliseconds(1000));
        if (!leftReleaseForwarded) {
            std::cerr << "  [Left] release consumed by the pending-operation barrier was not forwarded\n";
        }
        assert(leftReleaseForwarded);
        settleFrontend();
        events = recorder.events();
        assert(events.size() == 2);
        assert(events[1].keyval == IBUS_KEY_Left);
        assert(events[1].keycode == 113);
        assert(events[1].state == IBUS_RELEASE_MASK);

        frontend->focusOut();
        settleFrontend();
        frontend->retire();
    }
    hazkey::frontend::setMainLoopPoster(nullptr);
    g_dbus_connection_remove_filter(connections[1], filterId);
    g_object_unref(engine);
    for (GDBusConnection* connection : connections) {
        g_dbus_connection_close_sync(connection, nullptr, nullptr);
        g_object_unref(connection);
    }
    rmdir(root);
    std::cout << "frontend forwards release of framework-forwarded press: OK\n";
}

void testFrontendWorkerExceptionRecoversGate() {
    char rootTemplate[] = "/tmp/hazkey-ibus-worker-error-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    ibus_init();
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    GDBusConnection* connections[2] = {nullptr, nullptr};
    for (int i = 0; i < 2; ++i) {
        GError* error = nullptr;
        GSocket* socket = g_socket_new_from_fd(fds[i], &error);
        assert(socket != nullptr);
        GSocketConnection* stream = g_socket_connection_factory_create_connection(socket);
        g_object_unref(socket);
        gchar* guid = i == 0 ? g_dbus_generate_guid() : nullptr;
        g_dbus_connection_new(
            G_IO_STREAM(stream), guid,
            i == 0 ? G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER
                   : G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
            nullptr, nullptr,
            [](GObject*, GAsyncResult* result, gpointer data) {
                *static_cast<GDBusConnection**>(data) =
                    g_dbus_connection_new_finish(result, nullptr);
            },
            &connections[i]);
        g_free(guid);
        g_object_unref(stream);
    }
    assert(pumpMainLoopUntil(
        [&] { return connections[0] != nullptr && connections[1] != nullptr; },
        std::chrono::milliseconds(5000)));

    hazkey::frontend::setMainLoopPoster([](std::function<void()> task) {
        auto* heapTask = new std::function<void()>(std::move(task));
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                (*static_cast<std::function<void()>*>(data))();
                return G_SOURCE_REMOVE;
            },
            heapTask, [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
    });
    IBusEngine* engine =
        ibus_engine_new("hazkey-test", "/org/freedesktop/IBus/Engine/1", connections[0]);
    assert(engine != nullptr);

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(true);
        auto frontend = std::make_shared<HazkeyFrontend>(engine);
        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                  IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
        frontend->focusIn();
        settleFrontend();

        HazkeyState::throwOnNextProcessKeyEventForTest();
        assert(frontend->processKeyEvent(IBUS_KEY_a, 38, 0) == TRUE);
        assert(frontend->surroundingGatePhaseForTest() ==
               HazkeyFrontend::SurroundingGateMachine::Phase::Checking);
        assert(frontend->processKeyEvent(IBUS_KEY_i, 31, 0) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->pendingOpsForTest() == 0 &&
                       frontend->surroundingGatePhaseForTest() ==
                           HazkeyFrontend::SurroundingGateMachine::Phase::Idle;
            },
            std::chrono::milliseconds(2000)));
        assert(server.romaji().empty());

        sendKey(*frontend, IBUS_KEY_u, 30);
        assert(server.romaji() == "u");
        frontend->focusOut();
        settleFrontend();
        frontend->retire();
    }

    hazkey::frontend::setMainLoopPoster(nullptr);
    g_object_unref(engine);
    for (GDBusConnection* connection : connections) {
        g_dbus_connection_close_sync(connection, nullptr, nullptr);
        g_object_unref(connection);
    }
    rmdir(root);
    std::cout << "frontend worker exception recovers surrounding gate: OK\n";
}

/**
 * @brief テンキーの文字キーがサーバへ送る要求を、模擬サーバに接続した実際のHazkeyStateで検証する
 *
 * - 半角・全角は、未入力時・組成中・候補の選択中 (非数字) に、その文字をbypass_keymap=trueで送る
 * - 素通しの未入力時は処理せず (FALSE)、要求を送らない
 * - 素通しの組成中・候補の選択中は消費し、文字を組成へ入れない
 * - 候補の選択中のKP_0〜KP_9は、全ての入力方法で候補選択のままで、文字を送らない
 * - [Ctrl]付き・プロファイルにフィールドが無い場合 (素通し) は本機能の対象外
 */
void testKeypadInputWiring() {
    using hazkey::config::Profile;
    char rootTemplate[] = "/tmp/hazkey-ibus-keypad-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    using Body = std::function<void(SurroundingFakeServer&,
                                    const std::function<gboolean(guint, guint)>&,
                                    const std::function<void(guint)>&)>;
    const auto run = [&](std::optional<Profile::KeypadInputMode> mode, bool selectable,
                         const Body& body) {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        if (mode.has_value()) {
            server.setKeypadInputMode(*mode);
        }
        if (selectable) {
            server.setCandidates({{"candidate0", ""}, {"candidate1", ""}, {"candidate2", ""},
                                  {"candidate3", ""}});
        }
        hazkey::frontend::SerialTaskExecutor executor;
        auto state = std::make_shared<HazkeyState>(nullptr, &executor);
        runOnWorker(executor, [&] {
            state->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                   IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS | IBUS_CAP_PROPERTY |
                                   IBUS_CAP_SURROUNDING_TEXT);
            state->focusIn();
        });
        const auto press = [&](guint keyval, guint modifiers) {
            gboolean handled = FALSE;
            runOnWorker(executor, [&] {
                handled = state->processKeyEvent(keyval, 0, modifiers);
                state->processKeyEvent(keyval, 0, modifiers | IBUS_RELEASE_MASK);
            });
            return handled;
        };
        const auto type = [&](guint keyval) { typeKey(executor, state, keyval); };
        body(server, press, type);
        // ワーカーの要約が読み込んだ入力方法を報告する
        const auto snapshot = state->ingressSnapshot();
        assert(snapshot.keypadInputMode ==
               mode.value_or(Profile::KEYPAD_INPUT_PASSTHROUGH));
        executor.shutdown();
    };
    const auto lastInput = [](SurroundingFakeServer& server) {
        const auto requests = server.inputCharRequests();
        assert(!requests.empty());
        return requests.back();
    };

    struct Capture {
        Profile::KeypadInputMode mode;
        guint keyval;
        const char* text;
    };
    for (const Capture& capture :
         {Capture{Profile::KEYPAD_INPUT_HALFWIDTH, IBUS_KEY_KP_1, "1"},
          Capture{Profile::KEYPAD_INPUT_FULLWIDTH, IBUS_KEY_KP_Divide, "／"}}) {
        // 未入力時: その文字で組成を始める (NumLockは修飾なしとして扱う)
        run(capture.mode, false,
            [&](SurroundingFakeServer& server, const auto& press, const auto&) {
                assert(press(capture.keyval, IBUS_MOD2_MASK) == TRUE);
                assert(lastInput(server) == std::make_pair(std::string(capture.text), true));
                assert(server.romaji() == capture.text);
            });
        // 組成中: 組成へ追加する
        run(capture.mode, false,
            [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
                type(IBUS_KEY_a);
                assert(lastInput(server) == std::make_pair(std::string("a"), false));
                assert(press(capture.keyval, 0) == TRUE);
                assert(lastInput(server) == std::make_pair(std::string(capture.text), true));
                assert(server.romaji() == std::string("a") + capture.text);
                assert(server.prefixCompletions() == 0);
            });
    }
    // 候補の選択中の非数字: 新しい組成をその文字で始める
    for (const auto mode : {Profile::KEYPAD_INPUT_HALFWIDTH, Profile::KEYPAD_INPUT_FULLWIDTH}) {
        run(mode, true,
            [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
                type(IBUS_KEY_a);
                type(IBUS_KEY_Tab);
                assert(press(IBUS_KEY_KP_Add, 0) == TRUE);
                const std::string expected =
                    mode == Profile::KEYPAD_INPUT_HALFWIDTH ? "+" : "＋";
                assert(lastInput(server) == std::make_pair(expected, true));
                assert(server.romaji() == expected);
            });
    }
    // 候補の選択中のKP_0〜KP_9は、全ての入力方法で候補を選択して確定し、文字を送らない
    for (const auto mode : {Profile::KEYPAD_INPUT_PASSTHROUGH, Profile::KEYPAD_INPUT_HALFWIDTH,
                            Profile::KEYPAD_INPUT_FULLWIDTH}) {
        run(mode, true,
            [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
                type(IBUS_KEY_a);
                type(IBUS_KEY_Tab);
                const int inputCount = server.inputChars();
                assert(press(IBUS_KEY_KP_3, 0) == TRUE);
                assert(server.completedCandidateIndices() == std::vector<int>{2});
                assert(server.inputChars() == inputCount);
            });
    }
    // 素通し (フィールドが無い既定): 未入力時は処理せず、組成中・候補の選択中は文字を組成へ入れずに確定する
    run(std::nullopt, false,
        [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
            assert(press(IBUS_KEY_KP_1, 0) == FALSE);
            assert(press(IBUS_KEY_KP_Add, IBUS_MOD2_MASK) == FALSE);
            assert(server.inputChars() == 0);
            type(IBUS_KEY_a);
            type(IBUS_KEY_i);
            const int inputCount = server.inputChars();
            assert(press(IBUS_KEY_KP_Add, 0) == TRUE);
            assert(server.inputChars() == inputCount);
            // ライブ変換の結果を[Enter]と同じく学習付きで確定して、組成を終える
            assert(server.prefixCompletions() == 1);
            assert(server.romaji().empty());
            // 組成中のテンキーの数字キーも、確定してから半角の数字をアプリへ渡す
            type(IBUS_KEY_a);
            type(IBUS_KEY_i);
            assert(press(IBUS_KEY_KP_3, 0) == TRUE);
            assert(server.inputChars() == inputCount + 2);
            assert(server.prefixCompletions() == 2);
            assert(server.romaji().empty());
            // 組成を終えたため、次のテンキーの文字キーは再び素通しする
            assert(press(IBUS_KEY_KP_2, 0) == FALSE);
        });
    run(std::nullopt, true,
        [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
            type(IBUS_KEY_a);
            type(IBUS_KEY_Tab);
            const int inputCount = server.inputChars();
            assert(press(IBUS_KEY_KP_Decimal, 0) == TRUE);
            assert(server.inputChars() == inputCount);
            assert(server.romaji().empty());
            assert(press(IBUS_KEY_KP_Decimal, 0) == FALSE);
        });
    // [Ctrl]・[Shift]付きは半角・全角でも全状態でアプリケーションへ渡す
    run(Profile::KEYPAD_INPUT_HALFWIDTH, true,
        [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
            assert(press(IBUS_KEY_KP_Add, IBUS_CONTROL_MASK) == FALSE);
            assert(press(IBUS_KEY_KP_1, IBUS_SHIFT_MASK) == FALSE);
            assert(press(IBUS_KEY_KP_Add, IBUS_SHIFT_MASK) == FALSE);
            assert(server.inputChars() == 0);
            // 組成中も[Shift]付きテンキーは消費せず素通しする
            type(IBUS_KEY_a);
            const int composingCount = server.inputChars();
            assert(press(IBUS_KEY_KP_1, IBUS_SHIFT_MASK) == FALSE);
            assert(press(IBUS_KEY_KP_Add, IBUS_SHIFT_MASK) == FALSE);
            assert(server.inputChars() == composingCount);
            // 候補の選択中も[Shift]付きテンキーは消費せず素通しする
            type(IBUS_KEY_Tab);
            assert(press(IBUS_KEY_KP_1, IBUS_SHIFT_MASK) == FALSE);
            assert(press(IBUS_KEY_KP_Add, IBUS_SHIFT_MASK) == FALSE);
            assert(server.inputChars() == composingCount);
        });

    rmdir(root);
    std::cout << "keypad input wiring: OK\n";
}

/**
 * @brief 素通しのテンキーの文字キーが、組成または候補を確定してから半角の文字を確定する順序を検証する
 *
 * IBusデーモンは使わず、socketpairで結んだピア間D-Bus接続の片側に実際のIBusEngineを置き、
 * 他方でエンジンが送るCommitText・ForwardKeyEventシグナルを受け取る
 *
 * - 未入力時は同期判定がFALSEを返し、フレームワークがアプリケーションへ渡す (確定も転送もしない)
 * - 組成中はライブ変換の結果、次に半角の文字の順に確定する
 * - 候補の選択中は選択中の候補、次に半角の文字の順に確定する
 */
void testKeypadPassthroughCommitUiWiring() {
    char rootTemplate[] = "/tmp/hazkey-ibus-keypad-ui-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";

    ibus_init();
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    GDBusConnection* connections[2] = {nullptr, nullptr};
    for (int index = 0; index < 2; ++index) {
        GError* error = nullptr;
        GSocket* socket = g_socket_new_from_fd(fds[index], &error);
        assert(socket != nullptr);
        GSocketConnection* stream = g_socket_connection_factory_create_connection(socket);
        g_object_unref(socket);
        gchar* guid = index == 0 ? g_dbus_generate_guid() : nullptr;
        g_dbus_connection_new(
            G_IO_STREAM(stream), guid,
            index == 0 ? G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER
                       : G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
            nullptr, nullptr,
            [](GObject*, GAsyncResult* result, gpointer data) {
                *static_cast<GDBusConnection**>(data) = g_dbus_connection_new_finish(result, nullptr);
            },
            &connections[index]);
        g_free(guid);
        g_object_unref(stream);
    }
    assert(pumpMainLoopUntil([&] { return connections[0] != nullptr && connections[1] != nullptr; },
                             std::chrono::milliseconds(5000)));

    EngineSignalRecorder recorder;
    const guint filterId =
        g_dbus_connection_add_filter(connections[1], &EngineSignalRecorder::filter, &recorder, nullptr);
    IBusEngine* engine = ibus_engine_new("hazkey-test", "/org/freedesktop/IBus/Engine/1", connections[0]);
    assert(engine != nullptr);
    hazkey::frontend::setMainLoopPoster([](std::function<void()> task) {
        auto* heapTask = new std::function<void()>(std::move(task));
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                (*static_cast<std::function<void()>*>(data))();
                return G_SOURCE_REMOVE;
            },
            heapTask, [](gpointer data) { delete static_cast<std::function<void()>*>(data); });
    });

    const auto waitForCommits = [&](size_t count) {
        const bool arrived = pumpMainLoopUntil([&] { return recorder.commitTexts().size() >= count; },
                                               std::chrono::milliseconds(5000));
        if (!arrived) {
            std::cerr << "  expected " << count << " commits, got " << recorder.commitTexts().size() << "\n";
        }
        assert(arrived);
    };

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        server.setKeypadInputMode(hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH);
        auto frontend = std::make_shared<HazkeyFrontend>(engine);
        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS | IBUS_CAP_PROPERTY);
        frontend->focusIn();
        settleFrontend();
        // 最初の入力でプロファイルを読み込み、組成を[Esc]で取り消す
        sendKey(*frontend, IBUS_KEY_a, 38);
        sendKey(*frontend, IBUS_KEY_Escape, 9);
        assert(recorder.commitTexts().empty());

        // 未入力時はフレームワークがアプリケーションへ渡す
        assert(frontend->processKeyEvent(IBUS_KEY_KP_1, 87, 0) == FALSE);
        settleFrontend();
        assert(frontend->processKeyEvent(IBUS_KEY_KP_1, 87, IBUS_RELEASE_MASK) == FALSE);
        settleFrontend();
        assert(recorder.commitTexts().empty());
        assert(recorder.events().empty());
        assert(server.inputChars() == 1);

        // 組成中はライブ変換の結果、次に半角の文字の順に確定する
        sendKey(*frontend, IBUS_KEY_a, 38);
        sendKey(*frontend, IBUS_KEY_i, 31);
        assert(frontend->processKeyEvent(IBUS_KEY_KP_Add, 86, 0) == TRUE);
        waitForCommits(2);
        frontend->processKeyEvent(IBUS_KEY_KP_Add, 86, IBUS_RELEASE_MASK);
        settleFrontend();
        assert(recorder.commitTexts() == (std::vector<std::string>{"愛", "+"}));
        assert(recorder.events().empty());

        // 候補の選択中は選択中の候補、次に半角の文字の順に確定する
        server.setCandidates({{"候補A", ""}, {"候補B", ""}});
        sendKey(*frontend, IBUS_KEY_a, 38);
        sendKey(*frontend, IBUS_KEY_Tab, 23);
        sendKey(*frontend, IBUS_KEY_Down, 116);
        assert(frontend->processKeyEvent(IBUS_KEY_KP_Decimal, 91, 0) == TRUE);
        waitForCommits(4);
        frontend->processKeyEvent(IBUS_KEY_KP_Decimal, 91, IBUS_RELEASE_MASK);
        settleFrontend();
        assert(recorder.commitTexts() ==
               (std::vector<std::string>{"愛", "+", "候補B", "."}));
        assert(recorder.events().empty());
        assert(server.inputCharRequests().size() == 4);

        frontend->focusOut();
        settleFrontend();
        frontend->retire();
        settleFrontend();
    }
    hazkey::frontend::setMainLoopPoster(nullptr);
    g_dbus_connection_remove_filter(connections[1], filterId);
    g_object_unref(engine);
    for (GDBusConnection* connection : connections) {
        g_dbus_connection_close_sync(connection, nullptr, nullptr);
        g_object_unref(connection);
    }
    rmdir(root);
    std::cout << "keypad passthrough commit UI wiring: OK\n";
}

/**
 * @brief 組成表示のカーソル位置・選択強調・単一通知を実エンジン経由で検証する
 *
 * socketpairで結んだピア間D-Bus接続の片側に実際のIBusEngineを置き、
 * 他方でUpdatePreeditText/UpdateLookupTableの属性と順序を受け取る
 *
 * - 組成末尾はUnicode符号点数で表され、絵文字やZWJでもバイト数にならない
 * - 即時フォーカス (候補選択) は最後の1回だけを描画し、末尾カーソルの更新を挟まない
 */
/**
 * @brief 実IBusEngineとpeer D-Bus接続でpreeditカーソル位置と即時フォーカス時の単一通知を検証する
 *
 * 通常下線表示の末尾符号点カーソル、絵文字・ZWJでの符号点数カウント、途中キャレットからの末尾復帰、
 * [Space]・[Ctrl]+[D]・保留中[Tab]での二重通知回避、候補0件・文節調整・直接変換・空表示を確認する
 */
void testPreeditCursorPositionUiWiring() {
    char rootTemplate[] = "/tmp/hazkey-ibus-preedit-cursor-ui-XXXXXX";
    const char* root = mkdtemp(rootTemplate);
    assert(root != nullptr);
    setenv("XDG_RUNTIME_DIR", root, 1);
    signal(SIGPIPE, SIG_IGN);
    hazkey::frontend::setServerSpawner([](bool) {});
    const std::string socketPath =
        std::string(root) + "/hazkey-community-server." +
        std::to_string(getuid()) + ".sock";

    ibus_init();
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    GDBusConnection* connections[2] = {nullptr, nullptr};
    for (int index = 0; index < 2; ++index) {
        GError* error = nullptr;
        GSocket* socket = g_socket_new_from_fd(fds[index], &error);
        assert(socket != nullptr);
        GSocketConnection* stream =
            g_socket_connection_factory_create_connection(socket);
        g_object_unref(socket);
        gchar* guid = index == 0 ? g_dbus_generate_guid() : nullptr;
        g_dbus_connection_new(
            G_IO_STREAM(stream), guid,
            index == 0 ? G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER
                       : G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
            nullptr, nullptr,
            [](GObject*, GAsyncResult* result, gpointer data) {
                *static_cast<GDBusConnection**>(data) =
                    g_dbus_connection_new_finish(result, nullptr);
            },
            &connections[index]);
        g_free(guid);
        g_object_unref(stream);
    }
    assert(pumpMainLoopUntil(
        [&] { return connections[0] != nullptr && connections[1] != nullptr; },
        std::chrono::milliseconds(5000)));

    EngineSignalRecorder recorder;
    const guint filterId = g_dbus_connection_add_filter(
        connections[1], &EngineSignalRecorder::filter, &recorder, nullptr);
    IBusEngine* engine = ibus_engine_new(
        "hazkey-test", "/org/freedesktop/IBus/Engine/1", connections[0]);
    assert(engine != nullptr);
    hazkey::frontend::setMainLoopPoster([](std::function<void()> task) {
        auto* heapTask = new std::function<void()>(std::move(task));
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            [](gpointer data) -> gboolean {
                (*static_cast<std::function<void()>*>(data))();
                return G_SOURCE_REMOVE;
            },
            heapTask, [](gpointer data) {
                delete static_cast<std::function<void()>*>(data);
            });
    });

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        auto frontend = std::make_shared<HazkeyFrontend>(engine);
        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT |
                                  IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                  IBUS_CAP_PROPERTY);
        guint nextBarrierId = 0;
        auto syncBarrier = [&] {
            // ワーカー投入済み操作とメインループ上のpostUi()を全て実行し終えてから、
            // 同一D-Bus接続へ識別可能なマーカーを送ってpeer側の受信完了で操作境界を確定する
            assert(pumpMainLoopUntil(
                [&] { return frontend->pendingOpsForTest() == 0; },
                std::chrono::milliseconds(5000)));
            while (g_main_context_iteration(nullptr, FALSE)) {
            }
            const guint barrierId = ++nextBarrierId;
            GError* emitError = nullptr;
            assert(g_dbus_connection_emit_signal(
                       connections[0], nullptr,
                       "/org/freedesktop/IBus/Engine/1",
                       "org.freedesktop.IBus.Engine", "TestSyncBarrier",
                       g_variant_new("(u)", barrierId), &emitError) == TRUE);
            assert(emitError == nullptr);
            assert(pumpMainLoopUntil(
                [&] { return recorder.lastSyncBarrier() >= barrierId; },
                std::chrono::milliseconds(5000)));
        };

        frontend->focusIn();
        syncBarrier();

        using UiSignal = EngineSignalRecorder::UiSignal;
        using UiKind = EngineSignalRecorder::UiKind;
        using PreeditSignal = EngineSignalRecorder::PreeditSignal;
        using LookupSignal = EngineSignalRecorder::LookupSignal;

        /** @brief スコープ中だけ候補リフレッシュ間引き用の単調時計を固定するRAIIガード */
        struct ScopedFixedCoalesceClock {
            /** @brief 指定した単調時刻 (マイクロ秒) で時計を固定する */
            explicit ScopedFixedCoalesceClock(uint64_t nowUsec) {
                HazkeyState::setFixedCoalesceClockUsecForTest(nowUsec);
            }
            /** @brief スコープ終了時に実時計へ戻す */
            ~ScopedFixedCoalesceClock() {
                HazkeyState::setFixedCoalesceClockUsecForTest(std::nullopt);
            }
        };

        auto pressKey = [&](guint keyval, guint keycode, guint state = 0) {
            frontend->processKeyEvent(keyval, keycode, state);
            syncBarrier();
            frontend->processKeyEvent(keyval, keycode,
                                      state | IBUS_RELEASE_MASK);
            syncBarrier();
        };
        auto reloadProfile = [&] {
            frontend->processKeyEvent(IBUS_KEY_Escape, 9, 0);
            frontend->processKeyEvent(IBUS_KEY_Escape, 9, IBUS_RELEASE_MASK);
            frontend->focusOut();
            frontend->focusIn();
            syncBarrier();
        };
        auto signalsSince = [&](size_t start) {
            const auto all = recorder.uiSignals();
            assert(start <= all.size());
            return std::vector<UiSignal>(
                all.begin() + static_cast<std::ptrdiff_t>(start), all.end());
        };
        auto typeAi = [&]() {
            pressKey(IBUS_KEY_a, 38);
            const size_t beforeI = recorder.uiSignals().size();
            pressKey(IBUS_KEY_i, 31);
            // [i]は間引きタイマを経由し得るため、候補更新の最後に届くLookup/HideLookupまで待機して境界を確定する
            assert(pumpMainLoopUntil(
                [&] {
                    const auto slice = signalsSince(beforeI);
                    return !slice.empty() &&
                           slice.back().kind != UiKind::Preedit;
                },
                std::chrono::milliseconds(5000)));
            syncBarrier();
            // 保留した場合は仮のプレエディットが先に届くため、候補更新の2件のみを返す
            const auto slice = signalsSince(beforeI);
            assert(slice.size() == 2 || slice.size() == 3);
            return std::vector<UiSignal>(slice.end() - 2, slice.end());
        };
        auto hasAttribute = [](const PreeditSignal& preedit, int type,
                               int value, int start, int end) {
            for (const auto& attribute : preedit.attributes) {
                if (attribute.type == type && attribute.value == value &&
                    attribute.startIndex == start && attribute.endIndex == end) {
                    return true;
                }
            }
            return false;
        };
        auto hasType = [](const PreeditSignal& preedit, int type) {
            for (const auto& attribute : preedit.attributes) {
                if (attribute.type == type) {
                    return true;
                }
            }
            return false;
        };
        auto expectUnderlineAndLookupOrder =
            [&](const std::vector<UiSignal>& slice,
                const std::string& expectedText, guint expectedCursor,
                bool expectLookupVisible) {
                assert(slice.size() == 2);
                assert(slice[0].kind == UiKind::Preedit);
                const PreeditSignal& preedit = slice[0].preedit;
                const int charLen = static_cast<int>(
                    g_utf8_strlen(expectedText.c_str(), -1));
                assert(preedit.text == expectedText);
                assert(preedit.cursorPos == expectedCursor);
                assert(preedit.visible);
                if (charLen > 0) {
                    assert(hasAttribute(preedit, IBUS_ATTR_TYPE_UNDERLINE,
                                        IBUS_ATTR_UNDERLINE_SINGLE, 0,
                                        charLen));
                } else {
                    assert(preedit.attributes.empty());
                }
#if IBUS_CHECK_VERSION(1, 5, 33)
                assert(!hasType(preedit, IBUS_ATTR_TYPE_HINT));
#endif
                if (expectLookupVisible) {
                    assert(slice[1].kind == UiKind::Lookup);
                    assert(slice[1].lookup.visible);
                    assert(!slice[1].lookup.cursorVisible);
                } else {
                    assert(slice[1].kind == UiKind::HideLookup);
                }
            };
        auto expectEndOrder = [&](const std::vector<UiSignal>& slice,
                                  const std::string& expectedText,
                                  bool expectLookupVisible) {
            const guint expectedCursor = static_cast<guint>(
                g_utf8_strlen(expectedText.c_str(), -1));
            expectUnderlineAndLookupOrder(slice, expectedText, expectedCursor,
                                          expectLookupVisible);
        };
        auto expectSingleSelection = [&](size_t start,
                                         const std::string& expectedText,
                                         int selectionLen) {
            // 操作直前から同期マーカー到達までのイベント列が厳密にPreeditからLookupの1組であることを検証する
            const auto slice = signalsSince(start);
            assert(slice.size() == 2);
            assert(slice[0].kind == UiKind::Preedit);
            assert(slice[1].kind == UiKind::Lookup);
            const PreeditSignal& preedit = slice[0].preedit;
            assert(preedit.text == expectedText);
            assert(preedit.cursorPos == 0);
            assert(preedit.visible);
            assert(hasAttribute(preedit, IBUS_ATTR_TYPE_UNDERLINE,
                                IBUS_ATTR_UNDERLINE_SINGLE, 0, selectionLen));
            const int charLen = static_cast<int>(
                g_utf8_strlen(expectedText.c_str(), -1));
            if (selectionLen < charLen) {
                assert(!hasAttribute(preedit, IBUS_ATTR_TYPE_UNDERLINE,
                                     IBUS_ATTR_UNDERLINE_SINGLE, 0, charLen));
            }
#if IBUS_CHECK_VERSION(1, 5, 33)
            assert(hasAttribute(preedit, IBUS_ATTR_TYPE_HINT,
                                IBUS_ATTR_PREEDIT_SELECTION, 0, selectionLen));
#endif
            const LookupSignal& lookup = slice[1].lookup;
            assert(lookup.visible);
            assert(lookup.cursorPos == 0);
            assert(lookup.cursorVisible);
        };

        // 絵文字・ZWJはUTF-8バイト数ではなく符号点数で数える
        server.setAutoConvertMode(
            hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS);
        const std::string zwjText = "あ👩‍💻";
        server.setCandidates({{zwjText, ""}});
        server.setLiveTextOverride(zwjText);
        reloadProfile();
        const auto zwjSlice = typeAi();
        expectEndOrder(zwjSlice, zwjText, /*expectLookupVisible=*/true);
        assert(zwjSlice[0].preedit.cursorPos == 4);
        assert(zwjText.size() != 4);

        // 途中キャレットは組成全体を下線表示し、末尾復帰で表示中の表記へ戻る
        server.setCandidates({});
        server.setLiveTextOverride(std::nullopt);
        reloadProfile();
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/true);
        const size_t left1Start = recorder.uiSignals().size();
        pressKey(IBUS_KEY_Left, 113);
        expectUnderlineAndLookupOrder(signalsSince(left1Start), "あい", 1,
                                      /*expectLookupVisible=*/false);
        const size_t rightStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_Right, 114);
        expectEndOrder(signalsSince(rightStart), "愛",
                       /*expectLookupVisible=*/true);
        const size_t left2Start = recorder.uiSignals().size();
        pressKey(IBUS_KEY_Left, 113);
        expectUnderlineAndLookupOrder(signalsSince(left2Start), "あい", 1,
                                      /*expectLookupVisible=*/false);
        const size_t endOnStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_End, 115);
        expectEndOrder(signalsSince(endOnStart), "愛",
                       /*expectLookupVisible=*/true);

        server.setAutoConvertMode(
            hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED);
        reloadProfile();
        expectEndOrder(typeAi(), "あい", /*expectLookupVisible=*/true);
        const size_t leftOffStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_Left, 113);
        expectUnderlineAndLookupOrder(signalsSince(leftOffStart), "あい", 1,
                                      /*expectLookupVisible=*/false);
        const size_t endOffStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_End, 115);
        expectEndOrder(signalsSince(endOffStart), "あい",
                       /*expectLookupVisible=*/true);

        // 5. [Space]の即時フォーカスは選択範囲だけを強調し、PreeditからLookupの順で各1回だけ送る
        server.setAutoConvertMode(
            hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS);
        server.setCandidates({{"感", "じ"}});
        reloadProfile();
        expectEndOrder(typeAi(), "感", /*expectLookupVisible=*/true);
        const size_t spaceStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_space, 65);
        expectSingleSelection(spaceStart, "感じ", 1);

        // 6. [Ctrl]+[D]の再フォーカスもPreeditからLookupの順で各1回とし、末尾カーソルを挟まない
        server.setCandidates({{"愛", ""}, {"藍", ""}});
        server.setDeletedCandidates(
            std::vector<std::pair<std::string, std::string>>{{"藍", ""}});
        reloadProfile();
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/true);
        pressKey(IBUS_KEY_Tab, 23);
        const size_t suggestDeleteStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_d, 40, IBUS_CONTROL_MASK);
        expectSingleSelection(suggestDeleteStart, "藍", 1);

        reloadProfile();
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/true);
        pressKey(IBUS_KEY_space, 65);
        const size_t nonPredictDeleteStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_d, 40, IBUS_CONTROL_MASK);
        expectSingleSelection(nonPredictDeleteStart, "藍", 1);
        server.setDeletedCandidates(std::nullopt);

        // 7. 間引き保留中の[Tab]は固定時計で保留を確定させ、flush後にPreeditからLookupを1組だけ送る
        server.setCandidates({});
        server.setSelectableCandidates(true);
        reloadProfile();
        {
            ScopedFixedCoalesceClock fixedClock(1'000'000);
            const int suggestBeforeA = server.suggestCandidateRequests();
            const size_t aStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_a, 38);
            assert(server.suggestCandidateRequests() == suggestBeforeA + 1);
            expectEndOrder(signalsSince(aStart), "あ",
                           /*expectLookupVisible=*/true);

            const int suggestBeforeTab = server.suggestCandidateRequests();
            const size_t iStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_i, 31);
            // 時計を固定しているため[i]のリフレッシュは実行されず、保留のまま残る
            assert(server.suggestCandidateRequests() == suggestBeforeTab);
            // 保留中も、入力した文字は仮のプレエディットへ反映する
            const auto provisional = signalsSince(iStart);
            assert(provisional.size() == 1);
            assert(provisional[0].kind == UiKind::Preedit);
            assert(provisional[0].preedit.text == "あい");
            assert(provisional[0].preedit.cursorPos == 2);

            const size_t tabStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_Tab, 23);
            assert(server.suggestCandidateRequests() == suggestBeforeTab + 1);
            expectSingleSelection(tabStart, "愛", 1);
        }

        // 7b. 間引き保留中の[BackSpace]は候補を要求せず、仮のプレエディットのみを更新する
        reloadProfile();
        {
            ScopedFixedCoalesceClock fixedClock(1'000'000);
            pressKey(IBUS_KEY_a, 38);
            pressKey(IBUS_KEY_i, 31);
            int suggestBefore = server.suggestCandidateRequests();
            const size_t deleteStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_BackSpace, 22);
            assert(server.suggestCandidateRequests() == suggestBefore);
            const auto deleted = signalsSince(deleteStart);
            assert(deleted.size() == 1);
            assert(deleted[0].kind == UiKind::Preedit);
            assert(deleted[0].preedit.text == "あ");
            size_t commitsBefore = recorder.commitTexts().size();
            pressKey(IBUS_KEY_Return, 36);
            assert(server.suggestCandidateRequests() == suggestBefore + 1);
            assert(recorder.commitTexts().size() == commitsBefore + 1);
            assert(recorder.commitTexts().back() == "あ");

            // 保留中に全て削除した場合は、直ちに組成を終える
            pressKey(IBUS_KEY_a, 38);
            pressKey(IBUS_KEY_i, 31);
            suggestBefore = server.suggestCandidateRequests();
            pressKey(IBUS_KEY_BackSpace, 22);
            const size_t clearStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_BackSpace, 22);
            assert(server.suggestCandidateRequests() == suggestBefore);
            const auto cleared = signalsSince(clearStart);
            assert(cleared.size() == 2);
            assert(cleared[0].kind == UiKind::HideLookup);
            assert(cleared[1].kind == UiKind::HidePreedit);
            const size_t restartStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_a, 38);
            expectEndOrder(signalsSince(restartStart), "あ",
                           /*expectLookupVisible=*/true);

            // [F6]の後の保留になる[BackSpace]は直接変換を終え、次の入力で確定しない
            pressKey(IBUS_KEY_i, 31);
            pressKey(IBUS_KEY_F6, 0);
            suggestBefore = server.suggestCandidateRequests();
            commitsBefore = recorder.commitTexts().size();
            pressKey(IBUS_KEY_BackSpace, 22);
            assert(server.suggestCandidateRequests() == suggestBefore);
            const size_t typeStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_u, 30);
            assert(recorder.commitTexts().size() == commitsBefore);
            const auto continued = signalsSince(typeStart);
            assert(continued.size() == 1);
            assert(continued[0].preedit.text == "あう");
            pressKey(IBUS_KEY_Escape, 9);
        }

        // 変換済みの末尾を削除した場合は表示を維持し、次の入力では読みの全文を表示する
        reloadProfile();
        {
            ScopedFixedCoalesceClock fixedClock(1'000'000);
            pressKey(IBUS_KEY_a, 38);
            // 最小間隔 (30[ms]) を進め、[i]の候補更新を即時に実行する
            HazkeyState::setFixedCoalesceClockUsecForTest(1'030'000);
            const size_t shownStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_i, 31);
            expectEndOrder(signalsSince(shownStart), "愛",
                           /*expectLookupVisible=*/true);
            const int suggestBefore = server.suggestCandidateRequests();
            const size_t deleteStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_BackSpace, 22);
            assert(server.suggestCandidateRequests() == suggestBefore);
            assert(signalsSince(deleteStart).empty());
            const size_t typeStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_u, 30);
            const auto continued = signalsSince(typeStart);
            assert(continued.size() == 1);
            assert(continued[0].preedit.text == "あう");
            pressKey(IBUS_KEY_Escape, 9);
        }

        // 8a. 候補あり・ページサイズ0はPreedit (末尾) からHideLookupの順で送り、livePreeditIndex_も保持する
        server.setCandidates({{"候補A", ""}});
        server.setSelectableCandidates(false);
        reloadProfile();
        expectEndOrder(typeAi(), "候補A", /*expectLookupVisible=*/false);
        const int prefixBefore = server.prefixCompletions();
        pressKey(IBUS_KEY_Return, 36);
        assert(server.prefixCompletions() == prefixBefore + 1);

        // 8b. 真の候補0件での[Space]は操作内で新たにPreedit (末尾) からHideLookupの順で送る
        server.setCandidates({});
        server.setEmptyCandidates(true);
        server.setLiveTextOverride(std::string());
        reloadProfile();
        expectEndOrder(typeAi(), "あい", /*expectLookupVisible=*/false);
        const size_t emptySpaceStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_space, 65);
        expectEndOrder(signalsSince(emptySpaceStart), "あい",
                       /*expectLookupVisible=*/false);

        // 8c. 文節境界調整の0件応答はPreedit (0) からHideLookup、[End]で通常サジェスト (末尾) へ戻る
        server.setEmptyCandidates(false);
        server.setLiveTextOverride(std::nullopt);
        server.setSelectableCandidates(true);
        server.setClauseBoundaryEmptyCandidates(true);
        server.setClauseBoundaryHiragana(std::string("あい"));
        server.setClauseBoundaryCursor(size_t{1});
        reloadProfile();
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/true);
        pressKey(IBUS_KEY_space, 65);
        const size_t clauseStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_Left, 113, IBUS_SHIFT_MASK);
        expectUnderlineAndLookupOrder(signalsSince(clauseStart), "あい", 0,
                                      /*expectLookupVisible=*/false);
        const size_t endAfterClauseStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_End, 115);
        expectEndOrder(signalsSince(endAfterClauseStart), "愛",
                       /*expectLookupVisible=*/true);

        // 9. [F6]の直接変換は全体を強調し、カーソルを先頭 (0) に置く
        server.setClauseBoundaryEmptyCandidates(false);
        reloadProfile();
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/true);
        const size_t f6Start = recorder.uiSignals().size();
        pressKey(IBUS_KEY_F6, 0);
        const auto f6Slice = signalsSince(f6Start);
        assert(f6Slice.size() == 2);
        assert(f6Slice[0].kind == UiKind::Preedit);
        assert(f6Slice[1].kind == UiKind::HideLookup);
        const PreeditSignal& directPreedit = f6Slice[0].preedit;
        const int directLen = static_cast<int>(
            g_utf8_strlen(directPreedit.text.c_str(), -1));
        assert(directPreedit.text == "あい");
        assert(directPreedit.cursorPos == 0);
        assert(directPreedit.visible);
        assert(hasAttribute(directPreedit, IBUS_ATTR_TYPE_UNDERLINE,
                            IBUS_ATTR_UNDERLINE_SINGLE, 0, directLen));
#if IBUS_CHECK_VERSION(1, 5, 33)
        assert(hasAttribute(directPreedit, IBUS_ATTR_TYPE_HINT,
                            IBUS_ATTR_PREEDIT_SELECTION, 0, directLen));
#endif

        // 10. 空の表示は属性なしの空preeditからHideLookupの順で送り、HidePreeditTextとは区別する
        server.setClauseBoundaryEmptyCandidates(true);
        server.setClauseBoundaryHiragana(std::string());
        reloadProfile();
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/true);
        pressKey(IBUS_KEY_space, 65);
        const int hideBefore = recorder.hidePreeditCount();
        const size_t emptyDisplayStart = recorder.uiSignals().size();
        pressKey(IBUS_KEY_Left, 113, IBUS_SHIFT_MASK);
        expectUnderlineAndLookupOrder(signalsSince(emptyDisplayStart), "", 0,
                                      /*expectLookupVisible=*/false);
        assert(recorder.hidePreeditCount() == hideBefore);

        frontend->focusOut();
        syncBarrier();
        frontend->retire();
        syncBarrier();
    }
    hazkey::frontend::setMainLoopPoster(nullptr);
    g_dbus_connection_remove_filter(connections[1], filterId);
    g_object_unref(engine);
    for (GDBusConnection* connection : connections) {
        g_dbus_connection_close_sync(connection, nullptr, nullptr);
        g_object_unref(connection);
    }
    rmdir(root);
    std::cout << "preedit cursor position UI wiring: OK\n";
}

/**
 * @brief 実IBusEngineとpeer D-Bus接続でIBus確定取消の配線・非同期ゲート・競合保護・拒否/通信断を検証する
 *
 * 以下の系統を検証する
 * 1. 全確定→確定後周辺テキスト一致→[Ctrl]+[Alt]+[U]でDeleteSurroundingTextと復元、リピート/解放抑止 (Escape後も維持)
 * 2. 確定直後に確定後周辺テキストが未着でもゲートで待機し、遅延到着後にUndoと後続打鍵を順序どおり処理する
 * 3. 別位置・非BMP・タイムアウト未着では削除せず転送して取消窓を失効させる
 * 4. 候補選択時のstale拒否ではCommitTextせず再描画し、応答喪失では選択候補B+残り読みを1回だけ送出し再送しない
 * 5. マウス移動で元位置へ戻しても取消窓が失効していること
 * 6. Undo RPC待機中またはメインループ適用直前のカーソル移動・focusOutで削除・復元表示・再確定せずサーバ組成を破棄すること
 * 7. ゲート待機中に届いたUndoキーのリピートがUndo成功時に抑止され漏れないこと
 * 8. 右文脈ON＋無修飾の独自Undoキーでワーカー判定に従いUndoまたは通常入力となり、通常入力のリピートを落とさないこと
 */

/**
 * @brief 確定取消のUI配線を検証するためのpeer D-Bus・IBusEngine・模擬サーバの組
 *
 * 各テストは独立したランタイムディレクトリと接続を作り、終了時に後始末する
 */
struct UndoWiringFixture {
    std::string root;                          ///< 一時ランタイムディレクトリ
    std::string socketPath;                    ///< 模擬サーバのソケット
    int fds[2] = {-1, -1};                     ///< peer D-Busのソケット対
    GDBusConnection* connections[2] = {nullptr, nullptr};  ///< サーバ側とクライアント側
    EngineSignalRecorder recorder;             ///< アプリ向けシグナルの記録
    guint filterId = 0;                        ///< 記録用フィルタ
    IBusEngine* engine = nullptr;              ///< 検証対象のエンジン
    std::unique_ptr<SurroundingFakeServer> server;   ///< 模擬サーバ
    std::shared_ptr<HazkeyFrontend> frontend;  ///< 検証対象のフロントエンド
    guint nextBarrier = 1;                     ///< 同期バリアの世代
    const guint undoMods = IBUS_CONTROL_MASK | IBUS_MOD1_MASK;  ///< 既定の取消キー修飾

    UndoWiringFixture() {
        char rootTemplate[] = "/tmp/hazkey-ibus-undo-ui-XXXXXX";
        const char* dir = mkdtemp(rootTemplate);
        assert(dir != nullptr);
        root = dir;
        setenv("XDG_RUNTIME_DIR", root.c_str(), 1);
        signal(SIGPIPE, SIG_IGN);
        hazkey::frontend::setServerSpawner([](bool) {});
        socketPath = root + "/hazkey-community-server." +
                     std::to_string(getuid()) + ".sock";

        ibus_init();
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        for (int index = 0; index < 2; ++index) {
            GSocket* socket = g_socket_new_from_fd(fds[index], nullptr);
            assert(socket != nullptr);
            GSocketConnection* stream =
                g_socket_connection_factory_create_connection(socket);
            g_object_unref(socket);
            gchar* guid = index == 0 ? g_dbus_generate_guid() : nullptr;
            g_dbus_connection_new(
                G_IO_STREAM(stream), guid,
                index == 0 ? G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER
                           : G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
                nullptr, nullptr,
                [](GObject*, GAsyncResult* result, gpointer data) {
                    *static_cast<GDBusConnection**>(data) =
                        g_dbus_connection_new_finish(result, nullptr);
                },
                &connections[index]);
            g_free(guid);
            g_object_unref(stream);
        }
        assert(pumpMainLoopUntil(
            [&] { return connections[0] != nullptr && connections[1] != nullptr; },
            std::chrono::milliseconds(5000)));

        filterId = g_dbus_connection_add_filter(
            connections[1], &EngineSignalRecorder::filter, &recorder, nullptr);
        engine = ibus_engine_new(
            "hazkey-test", "/org/freedesktop/IBus/Engine/1", connections[0]);
        assert(engine != nullptr);

        hazkey::frontend::setMainLoopPoster(
            [](std::function<void()> task) {
                scheduleOnIdle(std::move(task));
            });
        server = std::make_unique<SurroundingFakeServer>(socketPath);
        server->setRightContext(false);
        frontend = std::make_shared<HazkeyFrontend>(engine);
        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                  IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
        frontend->focusIn();
        sync();
    }

    ~UndoWiringFixture() {
        frontend->focusOut();
        sync();
        frontend->retire();
        sync();
        frontend.reset();
        server.reset();
        hazkey::frontend::setMainLoopPoster(nullptr);
        g_dbus_connection_remove_filter(connections[1], filterId);
        g_object_unref(engine);
        for (GDBusConnection* connection : connections) {
            g_dbus_connection_close_sync(connection, nullptr, nullptr);
            g_object_unref(connection);
        }
        rmdir(root.c_str());
    }

    /// アイドルで関数を実行する
    static void scheduleOnIdle(std::function<void()> task) {
        auto* heap = new std::function<void()>(std::move(task));
        g_idle_add(
            [](gpointer data) -> gboolean {
                auto* fn = static_cast<std::function<void()>*>(data);
                (*fn)();
                delete fn;
                return G_SOURCE_REMOVE;
            },
            heap);
    }

    /// ワーカーの処理完了を待ち、シグナルの順序を同期バリアで固定する
    void sync() {
        assert(pumpMainLoopUntil(
            [&] { return frontend->pendingOpsForTest() == 0; },
            std::chrono::milliseconds(5000)));
        const guint id = nextBarrier++;
        g_dbus_connection_emit_signal(
            connections[0], nullptr, "/org/freedesktop/IBus/Engine/1",
            "org.freedesktop.IBus.Engine", "TestSyncBarrier",
            g_variant_new("(u)", id), nullptr);
        assert(pumpMainLoopUntil(
            [&] { return recorder.lastSyncBarrier() >= id; },
            std::chrono::milliseconds(5000)));
    }

    /// 周辺テキストをアプリから通知する
    void surrounding(const std::string& text, guint cursor, guint anchor) {
        IBusText* t = ibus_text_new_from_string(text.c_str());
        g_object_ref_sink(t);
        frontend->setSurroundingText(t, cursor, anchor);
        g_object_unref(t);
    }

    /// 押下を処理して同期する
    gboolean press(guint keyval, guint keycode, guint state = 0) {
        const gboolean consumed = frontend->processKeyEvent(keyval, keycode, state);
        sync();
        return consumed;
    }

    /// 押下と解放を処理して同期する
    gboolean pressAndRelease(guint keyval, guint keycode, guint state = 0) {
        const gboolean consumed = press(keyval, keycode, state);
        frontend->processKeyEvent(keyval, keycode, state | IBUS_RELEASE_MASK);
        sync();
        return consumed;
    }

    /// 有効な取消窓を作る: 確定後に確定後の周辺テキストを通知する
    void commitWithValidWindow(const std::string& prefix) {
        surrounding(prefix, 1, 1);
        sync();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        surrounding(prefix + "愛", 2, 2);
        sync();
    }

    size_t deleteCount() { return recorder.deleteSurroundings().size(); }
    size_t eventCount() { return recorder.events().size(); }
    size_t commitCount() { return recorder.commitTexts().size(); }
    size_t uiCount() { return recorder.uiSignals().size(); }
};

/**
 * @brief ライブ変換トグル時にサーバ側の組成が空へ消えた場合の古い表示の消去を検証する
 *
 * 設定保存でサーバが組成を捨てたとき、残ったpreeditと候補を消して入力状態を初期化し、確定を出さない
 * 何も入力していない状態でのトグルでは余計なUI消去シグナルや確定を追加しないことを確認する
 */
void testLiveConvertToggleClearsStaleDisplayWhenCompositionEmpty() {
    UndoWiringFixture fx;
    fx.server->setSelectableCandidates(true);
    fx.server->setClearComposingOnSetConfig(true);

    auto displayState = [&fx]() {
        std::optional<std::string> preedit;
        bool lookup = false;
        for (const auto& signal : fx.recorder.uiSignals()) {
            switch (signal.kind) {
                case EngineSignalRecorder::UiKind::Preedit:
                    if (signal.preedit.visible && !signal.preedit.text.empty()) {
                        preedit = signal.preedit.text;
                    } else {
                        preedit.reset();
                    }
                    break;
                case EngineSignalRecorder::UiKind::HidePreedit:
                    preedit.reset();
                    break;
                case EngineSignalRecorder::UiKind::Lookup:
                    lookup = signal.lookup.visible;
                    break;
                case EngineSignalRecorder::UiKind::HideLookup:
                    lookup = false;
                    break;
            }
        }
        return std::make_pair(preedit, lookup);
    };

    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    assert(pumpMainLoopUntil(
        [&] {
            const auto [preedit, lookup] = displayState();
            return preedit.has_value() && *preedit == "愛" && lookup;
        },
        std::chrono::milliseconds(5000)));
    fx.sync();
    const auto [shownPreedit, shownLookup] = displayState();
    assert(shownPreedit.has_value() && *shownPreedit == "愛");
    assert(shownLookup);

    const int commitsBefore = fx.recorder.commitTextCount();
    assert(fx.pressAndRelease(IBUS_KEY_l, 46,
                              IBUS_CONTROL_MASK | IBUS_SHIFT_MASK) == TRUE);
    fx.sync();
    assert(fx.server->romaji().empty());
    assert(pumpMainLoopUntil(
        [&] {
            const auto [preedit, lookup] = displayState();
            return !preedit.has_value() && !lookup;
        },
        std::chrono::milliseconds(5000)));
    assert(fx.recorder.commitTextCount() == commitsBefore);
    assert(pumpMainLoopUntil(
        [&] {
            const auto texts = fx.recorder.auxiliaryTexts();
            return !texts.empty() && texts.back().visible &&
                   texts.back().text.find("Live conversion") !=
                       std::string::npos;
        },
        std::chrono::milliseconds(5000)));

    const int hidePreeditBefore = fx.recorder.hidePreeditCount();
    const int hideLookupBefore = fx.recorder.hideLookupTableCount();
    assert(fx.pressAndRelease(IBUS_KEY_l, 46,
                              IBUS_CONTROL_MASK | IBUS_SHIFT_MASK) == TRUE);
    fx.sync();
    assert(fx.server->romaji().empty());
    assert(fx.recorder.hidePreeditCount() == hidePreeditBefore);
    assert(fx.recorder.hideLookupTableCount() == hideLookupBefore);
    assert(fx.recorder.commitTextCount() == commitsBefore);
    std::cout << "[PASS] live-convert toggle clears stale display\n";
}

/**
 * @brief 固定中の候補一覧の行表示とpreedit・確定要求の表記を検証する
 *
 * - 固定中は候補一覧の各行から先頭の固定表記を除いて表示する
 * - 候補選択中のpreeditと確定要求の文字列には候補の表記全体を使う
 * - 固定を解除すると候補一覧の各行に表記全体を表示する
 */
void testPinnedCandidateLookupOmitsPinnedText() {
    UndoWiringFixture fx;
    fx.server->setCandidates(
        {{"愛してる", ""}, {"愛犬", ""}, {"藍", ""}});
    const auto lookupCandidates = [&fx] {
        const auto signals = fx.recorder.uiSignals();
        for (auto it = signals.rbegin(); it != signals.rend(); ++it) {
            if (it->kind == EngineSignalRecorder::UiKind::Lookup) {
                return it->lookup.visible ? it->lookup.candidates
                                          : std::vector<std::string>{};
            }
        }
        return std::vector<std::string>{};
    };
    const auto lastPreeditText = [&fx] {
        const auto signals = fx.recorder.uiSignals();
        for (auto it = signals.rbegin(); it != signals.rend(); ++it) {
            if (it->kind == EngineSignalRecorder::UiKind::Preedit) {
                return it->preedit.visible ? it->preedit.text : std::string();
            }
        }
        return std::string();
    };

    fx.surrounding("前", 1, 1);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);

    assert(fx.pressAndRelease(IBUS_KEY_F5, 71) == TRUE);
    assert(fx.server->acceptPredictionRequests() == 1);
    assert(lookupCandidates() ==
           (std::vector<std::string>{"してる", "犬", "藍"}));

    assert(fx.pressAndRelease(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == TRUE);
    assert(fx.server->unpinRequests() == 1);
    assert(lookupCandidates() ==
           (std::vector<std::string>{"愛してる", "愛犬", "藍"}));

    assert(fx.pressAndRelease(IBUS_KEY_F5, 71) == TRUE);
    assert(fx.server->acceptPredictionRequests() == 2);
    assert(lookupCandidates() ==
           (std::vector<std::string>{"してる", "犬", "藍"}));

    assert(fx.pressAndRelease(IBUS_KEY_Tab, 23) == TRUE);
    assert(lastPreeditText() == "愛してる");
    assert(lookupCandidates() ==
           (std::vector<std::string>{"してる", "犬", "藍"}));

    assert(fx.pressAndRelease(IBUS_KEY_Return, 36) == TRUE);
    assert(fx.server->commitRequestTexts().size() == 1);
    assert(fx.server->commitRequestTexts().back() == "愛してる");
    assert(fx.recorder.commitTexts().back() == "愛してる");
    std::cout << "[PASS] pinned candidate lookup omits pinned text\n";
}

/**
 * @brief 候補のクリックは選択のみで、確定は[Enter]で行うことを検証する
 *
 * 描画の反映を待たずに別の候補を続けてクリックした場合は、最後の候補を選択する
 * 2打鍵目の候補更新は間引きで保留になり得て、保留中のクリックは無効になるため、入力は1打鍵にする
 */
void testCandidateClickSelectsWithoutCommit() {
    UndoWiringFixture fx;
    fx.server->setCandidates({{"候補A", ""}, {"候補B", ""}, {"候補C", ""}});
    const auto lastLookup = [&fx] {
        const auto signals = fx.recorder.uiSignals();
        for (auto it = signals.rbegin(); it != signals.rend(); ++it) {
            if (it->kind == EngineSignalRecorder::UiKind::Lookup) {
                return it->lookup;
            }
            if (it->kind == EngineSignalRecorder::UiKind::HideLookup) {
                break;
            }
        }
        return EngineSignalRecorder::LookupSignal{};
    };
    const auto lastPreeditText = [&fx] {
        const auto signals = fx.recorder.uiSignals();
        for (auto it = signals.rbegin(); it != signals.rend(); ++it) {
            if (it->kind == EngineSignalRecorder::UiKind::Preedit) {
                return it->preedit.visible ? it->preedit.text : std::string();
            }
        }
        return std::string();
    };

    fx.surrounding("", 0, 0);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    assert(lastLookup().visible);
    assert(!lastLookup().cursorVisible);

    for (const guint index : {1u, 2u}) {
        fx.frontend->candidateClicked(index, 1, 0);
        fx.sync();
        const std::string expected = index == 1u ? "候補B" : "候補C";
        assert(fx.recorder.commitTexts().empty());
        assert(fx.server->commitRequestTexts().empty());
        assert(lastPreeditText() == expected);
        const auto lookup = lastLookup();
        assert(lookup.visible);
        assert(lookup.cursorVisible);
        assert(lookup.cursorPos == index);
    }

    // メインループを回さずに続けるため、2回目は1回目の描画の反映前のクリックになる
    fx.frontend->candidateClicked(0, 1, 0);
    fx.frontend->candidateClicked(1, 1, 0);
    fx.sync();
    assert(fx.recorder.commitTexts().empty());
    assert(lastPreeditText() == "候補B");
    assert(lastLookup().cursorPos == 1);

    assert(fx.pressAndRelease(IBUS_KEY_Return, 36) == TRUE);
    assert(fx.server->commitRequestTexts() ==
           std::vector<std::string>{"候補B"});
    assert(fx.recorder.commitTexts() == std::vector<std::string>{"候補B"});
    std::cout << "[PASS] candidate click selects without commit\n";
}

/**
 * @brief 候補の固定・解除のキー処理と表示を検証する
 *
 * - 固定中は先頭に背景色を付け、補助表示に固定した表記を出す
 * - 候補を選択せずに固定キーを押すと、固定中でも解除せずに固定を要求する
 * - ライブ変換の結果が表示されていない場合は、固定せずに理由を出す
 * - 解除キーは押し続けても1段だけ解除する
 * - 候補の選択中と区切りの調整中の解除は入力中の表示へ戻り、途中のカーソルの一時停止表示は保つ
 * - 固定が無い場合の解除キーは、要求せずに消費して選択を保つ
 * - 先行キーの処理中に投入した押下・リピート・解放でも、固定と解除は1回のみ
 * - 固定できない候補では選択を保ち、理由を補助表示に出す
 */
void testPinCandidateWiring() {
    using Result = hazkey::commands::AcceptPredictionResult;
    UndoWiringFixture fx;
    fx.server->setSelectableCandidates(true);
    const auto auxiliary = [&fx] {
        const auto texts = fx.recorder.auxiliaryTexts();
        return texts.empty() || !texts.back().visible ? std::string()
                                                      : texts.back().text;
    };
    const auto lastPreedit = [&fx] {
        const auto signals = fx.recorder.uiSignals();
        for (auto it = signals.rbegin(); it != signals.rend(); ++it) {
            if (it->kind == EngineSignalRecorder::UiKind::Preedit) {
                return it->preedit;
            }
        }
        return EngineSignalRecorder::PreeditSignal{};
    };
    const auto lastLookup = [&fx] {
        const auto signals = fx.recorder.uiSignals();
        for (auto it = signals.rbegin(); it != signals.rend(); ++it) {
            if (it->kind == EngineSignalRecorder::UiKind::Lookup) {
                return it->lookup;
            }
            if (it->kind == EngineSignalRecorder::UiKind::HideLookup) {
                break;
            }
        }
        return EngineSignalRecorder::LookupSignal{};
    };
    const auto pinnedLength = [&lastPreedit] {
        for (const auto& attribute : lastPreedit().attributes) {
            if (attribute.type == IBUS_ATTR_TYPE_BACKGROUND &&
                attribute.value == 0xC8C8F0) {
                assert(attribute.startIndex == 0);
                return attribute.endIndex;
            }
        }
        return 0;
    };
    const auto pinKey = [&fx] {
        return fx.pressAndRelease(IBUS_KEY_F5, 71);
    };
    const auto unpinKey = [&fx] {
        return fx.pressAndRelease(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK);
    };

    fx.surrounding("前", 1, 1);
    fx.sync();
    fx.server->setLiveTextOverride(std::string());
    fx.pressAndRelease(IBUS_KEY_a, 38);
    assert(pinKey() == TRUE);
    assert(fx.server->acceptPredictionRequests() == 0);
    assert(auxiliary().find("No conversion result to pin is displayed") !=
           std::string::npos);
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 0);

    // 入力直後は、表示中のライブ変換の結果を固定する
    fx.server->setLiveTextOverride(std::nullopt);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    assert(fx.press(IBUS_KEY_F5, 71) == TRUE);
    assert(fx.press(IBUS_KEY_F5, 71) == TRUE);
    fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, IBUS_RELEASE_MASK);
    fx.sync();
    assert(fx.server->acceptPredictionRequests() == 1);
    assert(auxiliary().find("[Pinned: 愛]") != std::string::npos);
    assert(pinnedLength() == 1);

    // 固定中の固定キーは解除せず、後ろへ延ばす
    assert(pinKey() == TRUE);
    assert(fx.server->acceptPredictionRequests() == 2);
    fx.pressAndRelease(IBUS_KEY_u, 30);
    assert(pinKey() == TRUE);
    assert(fx.server->acceptPredictionRequests() == 3);
    assert(fx.server->unpinRequests() == 0);
    assert(auxiliary().find("[Pinned: 愛う]") != std::string::npos);
    assert(pinnedLength() == 2);

    // 解除キーは押し続けても1段だけ解除する
    assert(fx.press(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == TRUE);
    assert(fx.press(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(
               IBUS_KEY_F5, 71, IBUS_SHIFT_MASK | IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    assert(fx.server->unpinRequests() == 1);
    assert(auxiliary().find("[Pinned: 愛]") != std::string::npos);
    assert(pinnedLength() == 1);
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 2);
    assert(auxiliary().find("Pinned") == std::string::npos);
    assert(pinnedLength() == 0);
    assert(fx.server->romaji() == "aiu");
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 2);
    fx.pressAndRelease(IBUS_KEY_BackSpace, 22);

    // 候補の選択中の固定キーは選択中の候補を固定し、押し続けても解除しない
    fx.pressAndRelease(IBUS_KEY_Tab, 23);
    assert(fx.press(IBUS_KEY_F5, 71) == TRUE);
    assert(fx.press(IBUS_KEY_F5, 71) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    assert(fx.server->acceptPredictionRequests() == 4);
    assert(fx.server->unpinRequests() == 2);

    // 候補の選択中の解除は、選択を外して入力中の表示へ戻る
    fx.pressAndRelease(IBUS_KEY_Tab, 23);
    assert(lastLookup().cursorVisible);
    int suggests = fx.server->suggestCandidateRequests();
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 3);
    assert(fx.server->suggestCandidateRequests() == suggests + 1);
    assert(lastLookup().visible && !lastLookup().cursorVisible);

    // 固定が無い場合は、要求せずに消費して選択を保つ
    fx.pressAndRelease(IBUS_KEY_Tab, 23);
    int updates = fx.recorder.preeditUpdateCount();
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 3);
    assert(fx.recorder.preeditUpdateCount() == updates);
    assert(lastLookup().cursorVisible);
    fx.pressAndRelease(IBUS_KEY_Escape, 9);

    // 区切りの調整中の解除は、カーソルを末尾へ戻して入力中の表示へ戻る
    pinKey();
    assert(fx.server->acceptPredictionRequests() == 5);
    fx.server->setClauseBoundaryCursor(1);
    fx.pressAndRelease(IBUS_KEY_Left, 113, IBUS_SHIFT_MASK);
    assert(lastLookup().cursorVisible);
    suggests = fx.server->suggestCandidateRequests();
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 4);
    assert(fx.server->suggestCandidateRequests() == suggests + 1);
    assert(lastLookup().visible && !lastLookup().cursorVisible);
    fx.server->setClauseBoundaryCursor(std::nullopt);

    // 途中にカーソルがある場合の解除は、一時停止表示を保つ
    pinKey();
    assert(fx.server->acceptPredictionRequests() == 6);
    fx.pressAndRelease(IBUS_KEY_Left, 113);
    suggests = fx.server->suggestCandidateRequests();
    assert(unpinKey() == TRUE);
    assert(fx.server->unpinRequests() == 5);
    assert(fx.server->suggestCandidateRequests() == suggests);
    assert(lastPreedit().text == "あい");
    assert(lastPreedit().cursorPos == 1);
    assert(!lastLookup().visible);
    fx.pressAndRelease(IBUS_KEY_Right, 114);

    // 先行キーの処理中に届いた固定キーの押下・リピート・解放
    fx.frontend->processKeyEvent(IBUS_KEY_Tab, 23, 0);
    fx.frontend->processKeyEvent(IBUS_KEY_Tab, 23, IBUS_RELEASE_MASK);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, 0) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, 0) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    assert(fx.server->acceptPredictionRequests() == 7);
    assert(fx.server->unpinRequests() == 5);

    // 先行キーの処理中に届いた解除キー ([Shift]を先に離したリピートを含む)
    fx.pressAndRelease(IBUS_KEY_u, 30);
    pinKey();
    assert(fx.server->acceptPredictionRequests() == 8);
    fx.frontend->processKeyEvent(IBUS_KEY_Tab, 23, 0);
    fx.frontend->processKeyEvent(IBUS_KEY_Tab, 23, IBUS_RELEASE_MASK);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, 0) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_F5, 71, IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    assert(fx.server->unpinRequests() == 6);
    assert(fx.server->acceptPredictionRequests() == 8);
    assert(auxiliary().find("[Pinned: 愛]") != std::string::npos);
    unpinKey();
    assert(fx.server->unpinRequests() == 7);

    for (const auto& [reason, message] :
         {std::pair{Result::NOT_PINNABLE, "This candidate cannot be pinned"},
          std::pair{Result::NEURAL_CONVERSION_DISABLED,
                    "Candidates cannot be pinned while neural conversion is disabled"}}) {
        fx.server->setPinFailure(reason);
        fx.pressAndRelease(IBUS_KEY_Tab, 23);
        updates = fx.recorder.preeditUpdateCount();
        assert(pinKey() == TRUE);
        assert(auxiliary().find(message) != std::string::npos);
        assert(fx.recorder.preeditUpdateCount() == updates);
    }
    assert(fx.server->unpinRequests() == 7);
    assert(fx.commitCount() == 0);
    std::cout << "[PASS] pin candidate wiring\n";
}

/**
 * @brief 解除キーの[Shift]と、解除キーの割り当てを検証する
 *
 * - [Shift]を先に離しても直接入力を切り替えず、[F5]を離すまでのリピートで固定しない
 * - 空文字列では無効になり、キーをアプリケーションへ渡す
 * - 固定キーと同じキーを割り当てた場合は固定を優先する
 */
void testUnpinHotkeyShiftAndBinding() {
    using Event = hazkey::commands::ModifierEvent;
    {
        UndoWiringFixture fx;
        fx.server->setSelectableCandidates(true);
        // 周辺テキストを通知しておき、最初のキーが通知待ちにならないようにする
        fx.surrounding("前", 1, 1);
        fx.sync();
        fx.pressAndRelease(IBUS_KEY_a, 38);
        fx.pressAndRelease(IBUS_KEY_i, 31);
        fx.pressAndRelease(IBUS_KEY_F5, 71);
        fx.pressAndRelease(IBUS_KEY_u, 30);
        fx.pressAndRelease(IBUS_KEY_F5, 71);
        assert(fx.server->acceptPredictionRequests() == 2);

        fx.press(IBUS_KEY_Shift_L, 50);
        assert(fx.press(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == TRUE);
        fx.press(IBUS_KEY_Shift_L, 50, IBUS_SHIFT_MASK | IBUS_RELEASE_MASK);
        assert(fx.press(IBUS_KEY_F5, 71) == TRUE);
        assert(fx.press(IBUS_KEY_F5, 71, IBUS_RELEASE_MASK) == TRUE);
        assert(fx.server->unpinRequests() == 1);
        assert(fx.server->acceptPredictionRequests() == 2);
        assert((fx.server->modifierEvents() ==
                std::vector<Event::EventType>{Event::PRESS, Event::CANCEL}));

        // 解放後の固定キーは通常どおり処理する
        assert(fx.pressAndRelease(IBUS_KEY_F5, 71) == TRUE);
        assert(fx.server->acceptPredictionRequests() == 3);
    }
    {
        UndoWiringFixture fx;
        fx.server->setSelectableCandidates(true);
        // 周辺テキストを通知しておき、最初のキーが通知待ちにならないようにする
        fx.surrounding("前", 1, 1);
        fx.sync();
        fx.server->setUnpinCandidateHotkey(std::string());
        fx.pressAndRelease(IBUS_KEY_a, 38);
        fx.pressAndRelease(IBUS_KEY_i, 31);
        fx.pressAndRelease(IBUS_KEY_F5, 71);
        assert(fx.pressAndRelease(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == FALSE);
        fx.pressAndRelease(IBUS_KEY_Tab, 23);
        assert(fx.pressAndRelease(IBUS_KEY_F5, 71, IBUS_SHIFT_MASK) == FALSE);
        assert(fx.server->unpinRequests() == 0);
        assert(fx.server->acceptPredictionRequests() == 1);
    }
    {
        UndoWiringFixture fx;
        fx.server->setSelectableCandidates(true);
        // 周辺テキストを通知しておき、最初のキーが通知待ちにならないようにする
        fx.surrounding("前", 1, 1);
        fx.sync();
        fx.server->setUnpinCandidateHotkey(std::string("Control+K"));
        fx.pressAndRelease(IBUS_KEY_a, 38);
        fx.pressAndRelease(IBUS_KEY_i, 31);
        fx.pressAndRelease(IBUS_KEY_F5, 71);
        assert(fx.pressAndRelease(IBUS_KEY_k, 45, IBUS_CONTROL_MASK) == TRUE);
        assert(fx.server->unpinRequests() == 1);
    }
    {
        UndoWiringFixture fx;
        fx.server->setSelectableCandidates(true);
        // 周辺テキストを通知しておき、最初のキーが通知待ちにならないようにする
        fx.surrounding("前", 1, 1);
        fx.sync();
        fx.server->setUnpinCandidateHotkey(std::string("F5"));
        fx.pressAndRelease(IBUS_KEY_a, 38);
        fx.pressAndRelease(IBUS_KEY_i, 31);
        fx.pressAndRelease(IBUS_KEY_F5, 71);
        fx.pressAndRelease(IBUS_KEY_F5, 71);
        assert(fx.server->acceptPredictionRequests() == 2);
        assert(fx.server->unpinRequests() == 0);
    }
    std::cout << "[PASS] unpin hotkey shift and binding\n";
}

/**
 * @brief 全角の直接入力の切替キーを検証する
 *
 * - 未入力時・組成中・候補の選択中に切り替わり、組成と候補を変えずに補助テキストと入力モードの表示を更新する
 * - 押し続けても1回だけ切り替え、解放をアプリへ渡さない (先行キーの処理中に届いた場合を含む)
 * - 空文字列では無効になり、未入力時はアプリケーションへ渡す
 */
void testFullwidthDirectWiring() {
    UndoWiringFixture fx;
    fx.server->setFullwidthDirectHotkey("Shift+Muhenkan");
    fx.server->setSelectableCandidates(true);
    const auto auxiliary = [&fx] {
        const auto texts = fx.recorder.auxiliaryTexts();
        return texts.empty() || !texts.back().visible ? std::string()
                                                      : texts.back().text;
    };
    const auto label = [&fx] {
        const auto labels = fx.recorder.inputModeLabels();
        return labels.empty() ? std::string() : labels.back();
    };
    const auto key = [&fx](guint state) {
        return fx.frontend->processKeyEvent(IBUS_KEY_Muhenkan, 102, state);
    };
    const guint release = IBUS_SHIFT_MASK | IBUS_RELEASE_MASK;
    const auto toggle = [&fx] {
        return fx.pressAndRelease(IBUS_KEY_Muhenkan, 102, IBUS_SHIFT_MASK);
    };

    fx.surrounding("前", 1, 1);
    fx.sync();

    // 未入力時: 押し続けても1回だけ切り替え、もう一度押すと戻る
    assert(fx.press(IBUS_KEY_Muhenkan, 102, IBUS_SHIFT_MASK) == TRUE);
    assert(fx.press(IBUS_KEY_Muhenkan, 102, IBUS_SHIFT_MASK) == TRUE);
    assert(key(release) == TRUE);
    fx.sync();
    assert(fx.server->fullwidthToggleRequests() == 1);
    assert(auxiliary() == "[Fullwidth Direct Input]");
    assert(label() == "Ａ");
    assert(toggle() == TRUE);
    assert(fx.server->fullwidthToggleRequests() == 2);
    assert(auxiliary().empty());
    assert(label() == "あ");

    // 組成中: 組成を変えない
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    int preedits = fx.recorder.preeditUpdateCount();
    assert(toggle() == TRUE);
    assert(auxiliary().find("[Fullwidth Direct Input]") != std::string::npos);
    assert(label() == "Ａ");
    assert(toggle() == TRUE);
    assert(auxiliary().find("[Fullwidth Direct Input]") == std::string::npos);
    assert(label() == "あ");

    // 候補の選択中: 選択を保つ
    fx.pressAndRelease(IBUS_KEY_Tab, 23);
    preedits = fx.recorder.preeditUpdateCount();
    const int lookups = fx.recorder.lookupTableUpdateCount();
    assert(toggle() == TRUE);
    assert(auxiliary().find("[1/") != std::string::npos);
    assert(auxiliary().find("[Fullwidth Direct Input]") != std::string::npos);
    assert(fx.recorder.preeditUpdateCount() == preedits);
    assert(fx.recorder.lookupTableUpdateCount() == lookups);
    assert(fx.server->romaji() == "ai");
    assert(fx.commitCount() == 0);
    assert(toggle() == TRUE);
    assert(fx.server->fullwidthToggleRequests() == 6);
    fx.pressAndRelease(IBUS_KEY_Escape, 9);
    fx.pressAndRelease(IBUS_KEY_Escape, 9);

    // 先行キーの処理中に届いた押下・リピート・解放 (実際の操作は[Shift]の押下が先行する)
    const size_t events = fx.eventCount();
    fx.frontend->processKeyEvent(IBUS_KEY_Shift_L, 50, 0);
    assert(key(IBUS_SHIFT_MASK) == TRUE);
    assert(key(IBUS_SHIFT_MASK) == TRUE);
    assert(key(release) == TRUE);
    fx.sync();
    assert(fx.server->fullwidthToggleRequests() == 7);

    // 処理の完了後に届くリピートと解放も消費する
    fx.frontend->processKeyEvent(IBUS_KEY_Shift_L, 50, IBUS_SHIFT_MASK | IBUS_RELEASE_MASK);
    assert(key(IBUS_SHIFT_MASK) == TRUE);
    fx.sync();
    assert(key(IBUS_SHIFT_MASK) == TRUE);
    assert(key(release) == TRUE);
    fx.sync();
    assert(fx.server->fullwidthToggleRequests() == 8);
    assert(fx.eventCount() == events);

    // サーバがかなへ戻る操作 (全体の確定・組成の破棄) で入力モードの表示も戻る
    assert(label() == "あ");
    assert(toggle() == TRUE);
    assert(label() == "Ａ");
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    assert(label() == "あ");
    assert(toggle() == TRUE);
    assert(label() == "Ａ");
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_Escape, 9);
    assert(label() == "あ");

    // 無効 (空文字列) と旧サーバ (フィールドが無い): 切り替えずにアプリケーションへ渡す
    for (const std::optional<std::string>& hotkey :
         {std::optional<std::string>(""), std::optional<std::string>()}) {
        fx.server->setFullwidthDirectHotkey("Shift+Muhenkan");
        fx.pressAndRelease(IBUS_KEY_a, 38);
        fx.pressAndRelease(IBUS_KEY_Escape, 9);
        const int requests = fx.server->fullwidthToggleRequests();
        assert(toggle() == TRUE);
        assert(toggle() == TRUE);
        assert(fx.server->fullwidthToggleRequests() == requests + 2);
        fx.server->setFullwidthDirectHotkey(hotkey);
        // 次のキーで設定を読み直す
        fx.pressAndRelease(IBUS_KEY_a, 38);
        fx.pressAndRelease(IBUS_KEY_Escape, 9);
        assert(toggle() == FALSE);
        assert(fx.server->fullwidthToggleRequests() == requests + 2);
    }
    std::cout << "[PASS] fullwidth direct wiring\n";
}

/**
 * @brief 確定取消の本線と、待機中に投入されたキー列の順序を検証する
 *
 * 全確定後、修飾キー単独押下では取消窓を消さないことを確認し、[Ctrl]+[Alt]+[U]で確定前の組成へ戻す
 * 押下中のリピートと、[Escape]を挟んだ後の解放もアプリへ漏らさない
 * プロファイル未読込のChecking中に確定キー列とUndoキーを投入しても、Undo後にリピートと解放を転送しない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testUndoCommitRestoresAndSuppressesRepeat() {
    UndoWiringFixture fx;
    fx.surrounding("前", 1, 1);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    assert(fx.recorder.commitTexts().size() == 1);
    assert(fx.recorder.commitTexts().back() == "愛");

    // 修飾キーの単独押下では取消窓を消さない
    assert(fx.frontend->processKeyEvent(IBUS_KEY_Control_L, 37, 0) == FALSE);
    fx.sync();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_Alt_L, 64, IBUS_CONTROL_MASK) == FALSE);
    fx.sync();
    fx.surrounding("前愛", 2, 2);
    fx.sync();

    // 既定のホットキーは押下で即Undoを成立させる
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    fx.sync();
    assert(fx.deleteCount() == 1);
    assert(fx.recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
    assert(fx.recorder.events().empty());
    assert(fx.server->romaji() == "ai");

    // 押下中のリピートと、[Escape]を挟んだ後の解放もアプリへ漏れない
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    fx.pressAndRelease(IBUS_KEY_Escape, 9);
    assert(fx.frontend->processKeyEvent(
               IBUS_KEY_u, 30, fx.undoMods | IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    assert(fx.recorder.events().empty());

    // 最初のChecking中に確定キー列とUndoキーを投入し、到着後に1回だけ削除してリピートと解放を抑止する
    fx.frontend->focusOut();
    fx.sync();
    const size_t deletes = fx.deleteCount();
    const size_t events = fx.eventCount();
    fx.frontend->focusIn();
    fx.surrounding("組", 1, 1);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_a, 38, 0) == TRUE);
    assert(fx.frontend->surroundingGatePhaseForTest() ==
           HazkeyFrontend::SurroundingGateMachine::Phase::Checking);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_a, 38, IBUS_RELEASE_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_i, 31, 0) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_i, 31, IBUS_RELEASE_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_Return, 36, 0) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_Return, 36, IBUS_RELEASE_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    assert(fx.frontend->processKeyEvent(
               IBUS_KEY_u, 30, fx.undoMods | IBUS_RELEASE_MASK) == TRUE);
    assert(pumpMainLoopUntil(
        [&] {
            return fx.frontend->surroundingGatePhaseForTest() ==
                   HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
        },
        std::chrono::milliseconds(5000)));
    fx.surrounding("組愛", 2, 2);
    fx.sync();
    assert(fx.deleteCount() == deletes + 1);
    assert(fx.server->romaji() == "ai");
    assert(fx.eventCount() == events);

    std::cout << "[PASS] undo commit restores and suppresses repeat\n";
}

/**
 * @brief 周辺テキスト待ちで保留した最初の[ろ]が、到着時も時間切れ時もキーの種類を保つことを検証する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testJisKanaKeySurvivesSurroundingGate() {
    for (const bool arrived : {true, false}) {
        HazkeyFrontend::setSurroundingGateTimeoutMsForTest(arrived ? 60000 : 50);
        UndoWiringFixture fx;
        assert(fx.frontend->processKeyEvent(IBUS_KEY_backslash, 89, 0) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return fx.frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        assert(fx.server->jisKanaKeys().empty());
        if (arrived) {
            fx.surrounding("前", 1, 1);
        }
        assert(pumpMainLoopUntil(
            [&] { return !fx.server->jisKanaKeys().empty(); },
            std::chrono::milliseconds(5000)));
        assert(fx.server->jisKanaKeys() ==
               std::vector<hazkey::commands::InputChar::JisKanaKey>{
                   hazkey::commands::InputChar::JIS_KANA_KEY_RO});
        fx.sync();
    }
    HazkeyFrontend::setSurroundingGateTimeoutMsForTest(0);
    std::cout << "[PASS] jis kana key survives surrounding gate\n";
}

/**
 * @brief 確定が拒否・応答喪失したとき見えている文字列を1回だけ送出し、確定RPCを再送しないことを検証する
 *
 * 取消の確定前の候補確定が失敗しても、利用者の入力は失われず、RPCの再送もしない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testUndoCommitFallsBackToSingleCommitOnFailure() {
    UndoWiringFixture fx;
    // フォーカス取得後の周辺テキスト要求へ空の文書で応答し、初回入力の待機を解く
    fx.surrounding("", 0, 0);
    fx.sync();
    fx.server->setCandidates({{"候補A", "のこり"}, {"候補B", "のこり"}});
    fx.server->setSelectableCandidates(true);
    const auto expectSingleFallbackCommit =
        [&](const std::function<void()>& injectFailure, const std::string& expected) {
            const size_t commitsBefore = fx.commitCount();
            const int requestsBefore = fx.server->commitCompositionRequests();
            injectFailure();
            fx.pressAndRelease(IBUS_KEY_a, 38);
            fx.pressAndRelease(IBUS_KEY_Tab, 23);
            fx.pressAndRelease(IBUS_KEY_2, 11);
            assert(fx.commitCount() == commitsBefore + 1);
            assert(fx.recorder.commitTexts().back() == expected);
            assert(fx.server->commitCompositionRequests() == requestsBefore + 1);
        };
    expectSingleFallbackCommit([&] { fx.server->setRejectNextCommit(true); },
                               "候補Bのこり");
    expectSingleFallbackCommit([&] { fx.server->setDropNextCommitResponse(true); },
                               "候補Bのこり");
    std::cout << "[PASS] undo commit falls back to a single commit\n";
}

/**
 * @brief 確定取消のゲート待機・RPC待機・フォーカス・周辺テキスト写しの競合を検証する
 *
 * 待機中に投入した後続キーを到着後に順序どおり処理し、RPC待機中のカーソル移動とfocusOutでは
 * 削除・復元表示・転送を行わない
 * 非BMP文字を含む周辺テキストでは取消窓を作らず、50msの期限切れでは押下と解放を順に転送する
 * ibus-daemonが同じ周辺テキストを再送しない場合も、最後に届いた値の写しを基準に取消できる
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testUndoCommitGateAndFocusRaces() {
    /// 周辺テキスト待ちの期限をテスト中だけ差し替え、終了時に既定 (0) へ戻す
    struct ScopedGateTimeout {
        explicit ScopedGateTimeout(guint timeoutMs) {
            HazkeyFrontend::setSurroundingGateTimeoutMsForTest(timeoutMs);
        }
        ~ScopedGateTimeout() { HazkeyFrontend::setSurroundingGateTimeoutMsForTest(0); }
    };
    // 待機状態を観測できるよう期限を延ばす。未着時に期限切れで転送する経路自体は同じ
    const ScopedGateTimeout gateTimeout(300);
    UndoWiringFixture fx;
    fx.surrounding("文", 1, 1);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    assert(fx.recorder.commitTexts().back() == "愛");

    // 確定後の通知が未着のままUndoし、待機中に後続キーを投入する
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    assert(pumpMainLoopUntil(
        [&] {
            return fx.frontend->surroundingGatePhaseForTest() ==
                   HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
        },
        std::chrono::milliseconds(5000)));
    assert(fx.frontend->processKeyEvent(
               IBUS_KEY_u, 30, fx.undoMods | IBUS_RELEASE_MASK) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
    fx.surrounding("文愛", 2, 2);
    fx.sync();
    assert(fx.deleteCount() == 1);
    assert(fx.recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
    assert(fx.server->romaji() == "aiu");
    assert(fx.recorder.events().empty());
    fx.pressAndRelease(IBUS_KEY_Escape, 9);

    // RPC待機中のカーソル移動 (別位置のまま / 元位置へ復帰) では削除も転送もしない
    const auto runUndoRpcMoveRace = [&](const std::string& prefix, bool moveBack) {
        fx.commitWithValidWindow(prefix);
        const size_t deletesBefore = fx.deleteCount();
        const size_t commitsBefore = fx.commitCount();
        const size_t uiBefore = fx.uiCount();
        const size_t eventsBefore = fx.eventCount();
        fx.server->blockNextUndo();
        assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
        assert(fx.server->waitForBlockedUndo(std::chrono::milliseconds(5000)));
        fx.surrounding(prefix + "愛", 0, 0);
        if (moveBack) {
            fx.surrounding(prefix + "愛", 2, 2);
        }
        fx.server->releaseBlockedUndo();
        fx.sync();
        // 同じ入力欄での押下中止では解放も抑止する
        assert(fx.frontend->processKeyEvent(
                   IBUS_KEY_u, 30, fx.undoMods | IBUS_RELEASE_MASK) == TRUE);
        fx.sync();
        assert(fx.deleteCount() == deletesBefore);
        assert(fx.commitCount() == commitsBefore);
        assert(fx.uiCount() == uiBefore);
        assert(fx.eventCount() == eventsBefore);
        assert(fx.server->romaji().empty());
        fx.frontend->focusOut();
        fx.sync();
        assert(fx.commitCount() == commitsBefore);
        fx.frontend->focusIn();
        fx.sync();
    };
    runUndoRpcMoveRace("競", /*moveBack=*/false);
    runUndoRpcMoveRace("戻", /*moveBack=*/true);

    // RPC待機中のfocusOutは削除・復元表示・再確定・転送をせず、サーバ組成を破棄する
    fx.commitWithValidWindow("離");
    const size_t deletesBeforeFocusRace = fx.deleteCount();
    const size_t commitsBeforeFocusRace = fx.commitCount();
    const size_t uiBeforeFocusRace = fx.uiCount();
    const size_t eventsBeforeFocusRace = fx.eventCount();
    fx.server->blockNextUndo();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    assert(fx.server->waitForBlockedUndo(std::chrono::milliseconds(5000)));
    fx.frontend->focusOut();
    fx.server->releaseBlockedUndo();
    fx.sync();
    assert(fx.deleteCount() == deletesBeforeFocusRace);
    assert(fx.commitCount() == commitsBeforeFocusRace);
    assert(fx.eventCount() == eventsBeforeFocusRace);
    const auto focusRaceUi = fx.recorder.uiSignals();
    for (size_t i = uiBeforeFocusRace; i < focusRaceUi.size(); ++i) {
        assert(focusRaceUi[i].kind == EngineSignalRecorder::UiKind::HideLookup ||
               focusRaceUi[i].kind == EngineSignalRecorder::UiKind::HidePreedit);
    }
    assert(fx.server->romaji().empty());
    fx.frontend->focusIn();
    fx.sync();

    // 非BMP文字を含む周辺テキストでは取消窓を作らない
    fx.surrounding("😀", 1, 1);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    fx.surrounding("😀愛", 2, 2);
    fx.sync();
    const size_t deletesBeforeNonBmp = fx.deleteCount();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == FALSE);
    // 転送した押下の解放は消費して二重転送を防ぐ
    assert(fx.frontend->processKeyEvent(
               IBUS_KEY_u, 30, fx.undoMods | IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    assert(fx.deleteCount() == deletesBeforeNonBmp);

    // 確定後通知が届かないまま期限が切れたら、削除せず押下と解放を順に転送する
    fx.surrounding("遅", 1, 1);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    const size_t deletesBeforeTimeout = fx.deleteCount();
    const size_t eventsBeforeTimeout = fx.eventCount();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, fx.undoMods) == TRUE);
    assert(pumpMainLoopUntil(
        [&] {
            return fx.frontend->surroundingGatePhaseForTest() ==
                   HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
        },
        std::chrono::milliseconds(5000)));
    assert(fx.frontend->processKeyEvent(
               IBUS_KEY_u, 30, fx.undoMods | IBUS_RELEASE_MASK) == TRUE);
    assert(pumpMainLoopUntil(
        [&] {
            return fx.frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Idle &&
                   fx.frontend->pendingOpsForTest() == 0;
        },
        std::chrono::milliseconds(5000)));
    fx.sync();
    assert(fx.deleteCount() == deletesBeforeTimeout);
    assert(fx.eventCount() == eventsBeforeTimeout + 2);
    assert((fx.recorder.events()[eventsBeforeTimeout].state & IBUS_RELEASE_MASK) == 0);
    assert((fx.recorder.events()[eventsBeforeTimeout + 1].state & IBUS_RELEASE_MASK) != 0);

    // ibus-daemonは前回と同じ周辺テキストを再送しないため、最後に届いた値の写しを基準に取消できる
    // (a) 空の文書: 右文脈の待機が期限切れになってから組成を始める
    const auto waitGateIdleAfterWaiting = [&] {
        assert(pumpMainLoopUntil(
            [&] {
                return fx.frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        assert(pumpMainLoopUntil(
            [&] {
                return fx.frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Idle;
            },
            std::chrono::milliseconds(5000)));
        fx.sync();
    };
    // 右文脈ONと無修飾の取消キーを持つプロファイルで、空文書の通知後にフォーカスを移して最初の入力を待機させる
    fx.server->setRightContext(true);
    fx.server->setUndoCommitHotkey("u");
    fx.surrounding("", 0, 0);
    fx.sync();
    fx.frontend->focusOut();
    fx.sync();
    fx.frontend->focusIn();
    fx.sync();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_a, 38, 0) == TRUE);
    waitGateIdleAfterWaiting();
    fx.frontend->processKeyEvent(IBUS_KEY_a, 38, IBUS_RELEASE_MASK);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    assert(fx.recorder.commitTexts().back() == "愛");
    fx.surrounding("愛", 1, 1);
    fx.sync();
    const size_t deletesBeforeMirrorUndo = fx.deleteCount();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
    fx.sync();
    assert(fx.deleteCount() == deletesBeforeMirrorUndo + 1);
    assert(fx.recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
    assert(fx.server->romaji() == "ai");
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_Escape, 9);

    // (b) Kate型: 組成中にpreeditが混入し、確定直前の値が確定後の期待値と同じになる
    fx.surrounding("前", 1, 1);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.surrounding("前愛", 2, 2);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_Return, 36);
    assert(fx.recorder.commitTexts().back() == "愛");
    fx.surrounding("前", 1, 1);
    fx.sync();
    fx.surrounding("前愛", 2, 2);
    fx.sync();
    const size_t deletesBeforeKateUndo = fx.deleteCount();
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
    fx.sync();
    assert(fx.deleteCount() == deletesBeforeKateUndo + 1);
    assert(fx.recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
    assert(fx.server->romaji() == "ai");
    assert(fx.frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
    fx.sync();

    std::cout << "[PASS] undo commit gate and focus races\n";
}

/**
 * @brief フォーカス離脱時と無効化時に、エンジンから切り替え先の入力欄へ文字を送らないことを検証する
 *
 * 表示中のプレエディットは、IBusかクライアントが元の入力欄へ確定するよう、離脱時に確定する種別で送る
 * 離脱より前に受け付けた[Enter]の確定と未処理キーの転送は、離脱後に実行されても送らない
 */
void testFocusLossLeavesCommitToClient() {
    using UiKind = EngineSignalRecorder::UiKind;
    UndoWiringFixture fx;
    fx.server->setSelectableCandidates(true);
    const std::function<void()> leaves[] = {[&] { fx.frontend->focusOut(); },
                                            [&] { fx.frontend->disable(); }};
    for (const auto& leave : leaves) {
        for (const bool queueReturn : {false, true}) {
            const size_t start = fx.uiCount();
            fx.pressAndRelease(IBUS_KEY_a, 38);
            fx.pressAndRelease(IBUS_KEY_i, 31);
            // フォーカス取得後の最初のキーは周辺テキストの受信まで保留されるため、表示されるまで待機する
            assert(pumpMainLoopUntil(
                [&] {
                    const auto shown = fx.recorder.uiSignals();
                    return fx.server->romaji() == "ai" &&
                           std::any_of(shown.begin() +
                                           static_cast<std::ptrdiff_t>(start),
                                       shown.end(), [](const auto& signal) {
                                           return signal.kind == UiKind::Preedit &&
                                                  signal.preedit.visible;
                                       });
                },
                std::chrono::milliseconds(5000)));
            fx.sync();
            for (const auto& signal : fx.recorder.uiSignals()) {
                assert(signal.kind != UiKind::Preedit ||
                       signal.preedit.mode == IBUS_ENGINE_PREEDIT_COMMIT);
            }

            const size_t commitsBefore = fx.commitCount();
            const size_t forwardsBefore = fx.recorder.events().size();
            if (queueReturn) {
                assert(fx.frontend->processKeyEvent(IBUS_KEY_Return, 36, 0) == TRUE);
                // 前のキーの処理が完了するまでは、修飾キーの押下も消費して後から転送する
                assert(fx.frontend->processKeyEvent(IBUS_KEY_Alt_L, 56, 0) == TRUE);
            }
            leave();
            fx.sync();
            assert(fx.commitCount() == commitsBefore);
            assert(fx.recorder.events().size() == forwardsBefore);
            assert(fx.server->romaji().empty());
            fx.frontend->enable();
            fx.frontend->focusIn();
            fx.sync();
        }
    }
    std::cout << "[PASS] focus loss leaves commit to client\n";
}
}  // namespace

/**
 * @brief 全てのHazkeyState候補インデックステストを実行する
 *
 * 各テスト関数を順に呼び出し、全て通過すれば候補インデックス計算が正しいことを報告する
 *
 * @return 全テスト通過時は0
 */
/**
 * @brief 読み「あい」を入力し、通常変換の2番目の候補 (残りの読み付き) を選択する
 *
 * 選択後の表示は「候補Bのこり」になる
 */
void selectSecondCandidate(UndoWiringFixture& fx) {
    fx.server->setCandidates({{"候補A", ""}, {"候補B", "のこり"}});
    fx.surrounding("", 0, 0);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_space, 65);
    fx.pressAndRelease(IBUS_KEY_Down, 116);
    assert(fx.server->commitCompositionRequests() == 0);
    assert(fx.commitCount() == 0);
    fx.server->clearRequestLog();
}

/** @brief 候補の確定要求 (位置1の「候補B」) の記録 */
std::string secondCandidateCommitRecord() {
    return "commit:" + std::to_string(hazkey::commands::COMMIT_CANDIDATE) +
           ":1:候補B";
}

/**
 * @brief 候補の選択中に文字を打つと、選択中の候補をサーバへ1回確定してから入力することを検証する
 *
 * RPCが拒否された場合と応答が失われた場合も、再送せず表示中の文字列を1回のみ確定する
 */
void testCandidateContinueTypingCommitsSelectedCandidate() {
    std::cout << "Running testCandidateContinueTypingCommitsSelectedCandidate..."
              << std::endl;
    enum class Failure { None, Rejected, Dropped };
    for (const Failure failure :
         {Failure::None, Failure::Rejected, Failure::Dropped}) {
        UndoWiringFixture fx;
        selectSecondCandidate(fx);
        fx.server->setRejectNextCommit(failure == Failure::Rejected);
        fx.server->setDropNextCommitResponse(failure == Failure::Dropped);

        assert(fx.pressAndRelease(IBUS_KEY_a, 38) == TRUE);

        const std::vector<std::string> expected = {
            secondCandidateCommitRecord(), "new", "context:候補Bのこり",
            "input:a"};
        assert(fx.server->requestLog() == expected);
        assert(fx.server->commitCompositionRequests() == 1);
        assert(fx.recorder.commitTexts() ==
               std::vector<std::string>{"候補Bのこり"});
    }
}

/**
 * @brief 素通しのテンキーの文字でも、候補を1回確定してから、候補と文字の順でアプリへ確定することを検証する
 */
void testCandidateKeypadPassthroughCommitsSelectedCandidate() {
    std::cout
        << "Running testCandidateKeypadPassthroughCommitsSelectedCandidate..."
        << std::endl;
    UndoWiringFixture fx;
    fx.server->setKeypadInputMode(
        hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH);
    selectSecondCandidate(fx);

    assert(fx.pressAndRelease(IBUS_KEY_KP_Decimal, 91) == TRUE);

    const std::vector<std::string> expected = {secondCandidateCommitRecord(),
                                               "new"};
    assert(fx.server->requestLog() == expected);
    assert((fx.recorder.commitTexts() ==
            std::vector<std::string>{"候補Bのこり", "."}));
}

/**
 * @brief [F6]〜[F10]で表示を変えた後と、予測候補の一覧の選択中は、候補の確定を送らないことを検証する
 */
void testContinueTypingWithoutMatchingCandidateSkipsCommit() {
    std::cout << "Running testContinueTypingWithoutMatchingCandidateSkipsCommit..."
              << std::endl;
    const std::pair<guint, guint> functionKeys[] = {{IBUS_KEY_F6, 72},
                                                    {IBUS_KEY_F7, 73},
                                                    {IBUS_KEY_F8, 74},
                                                    {IBUS_KEY_F9, 75},
                                                    {IBUS_KEY_F10, 76}};
    for (const auto& [keyval, keycode] : functionKeys) {
        UndoWiringFixture fx;
        selectSecondCandidate(fx);
        fx.pressAndRelease(keyval, keycode);

        assert(fx.pressAndRelease(IBUS_KEY_a, 38) == TRUE);

        assert(fx.server->commitCompositionRequests() == 0);
        assert(fx.commitCount() == 1);
    }

    UndoWiringFixture fx;
    fx.server->setCandidates({{"候補A", ""}, {"候補B", "のこり"}});
    fx.surrounding("", 0, 0);
    fx.sync();
    fx.pressAndRelease(IBUS_KEY_a, 38);
    fx.pressAndRelease(IBUS_KEY_i, 31);
    fx.pressAndRelease(IBUS_KEY_Tab, 23);
    assert(fx.commitCount() == 0);

    assert(fx.pressAndRelease(IBUS_KEY_a, 38) == TRUE);

    assert(fx.server->commitCompositionRequests() == 0);
    assert(fx.recorder.commitTexts() == std::vector<std::string>{"候補A"});
}

/**
 * @brief 候補の確定RPCの間に秘匿入力欄になった場合は、以後の送出を行わないことを検証する
 *
 * 文字の入力と、素通しのテンキーの文字の両方を確かめる
 */
void testSecureInputDuringCandidateCommitStopsDelivery() {
    std::cout << "Running testSecureInputDuringCandidateCommitStopsDelivery..."
              << std::endl;
    const std::pair<guint, guint> keys[] = {{IBUS_KEY_a, 38},
                                            {IBUS_KEY_KP_Decimal, 91}};
    for (const auto& [keyval, keycode] : keys) {
        UndoWiringFixture fx;
        selectSecondCandidate(fx);
        fx.server->blockNextCommit();

        fx.frontend->processKeyEvent(keyval, keycode, 0);
        assert(fx.server->waitForBlockedContext(std::chrono::milliseconds(5000)));
        fx.frontend->setContentType(IBUS_INPUT_PURPOSE_PASSWORD, 0);
        fx.server->releaseBlockedContext();
        fx.sync();

        assert(fx.commitCount() == 0);
        // newは、RPC後の秘匿入力の判定と、切替自体の処理による組成の破棄の2回
        // 確定後の処理 (resetState()・文脈の送信・入力) は行わない
        const std::vector<std::string> expected = {secondCandidateCommitRecord(),
                                                   "new", "new"};
        assert(fx.server->requestLog() == expected);
    }
}

int main() {
    testMultiPageResolution();
    testLiveConvertModeTransition();
    testHotkeyParsingAndMatching();
    testCandidateDigitIndex();
    testDirectConversionShortcut();
    testAuxiliaryTextJoin();
    testModifierPredicates();
    testSecureInputContentType();
    testCapabilityAvailability();
    testLookupPageArithmetic();
    testConsumeDecision();
    testForwardedKeyPairing();
    testLookupDisplayText();
    testSurroundingGateConditions();
    testSurroundingGateMachine();
    testKanaCycleWiring();
    testCtrlBackSpaceAlias();
    testSurroundingTextWiring();
    testGatedFirstInputDiscardedAfterSecureRequest();
    testCompleteCandidateDoesNotCompleteAfterSecureRequest();
    testQueuedKeyAfterSecureRequestIsDiscarded();
    testCandidateDigitKeyActionWiring();
    testJisKanaKeyWiring();
    testCandidateDigitMoveCursorUiWiring();
    testFrontendForwardsReleaseOfFrameworkForwardedPress();
    testFrontendWorkerExceptionRecoversGate();
    testKeypadInputWiring();
    testKeypadPassthroughCommitUiWiring();
    testPreeditCursorPositionUiWiring();
    testLiveConvertToggleClearsStaleDisplayWhenCompositionEmpty();
    testPinCandidateWiring();
    testUnpinHotkeyShiftAndBinding();
    testFullwidthDirectWiring();
    testPinnedCandidateLookupOmitsPinnedText();
    testCandidateClickSelectsWithoutCommit();
    testUndoCommitRestoresAndSuppressesRepeat();
    testJisKanaKeySurvivesSurroundingGate();
    testUndoCommitFallsBackToSingleCommitOnFailure();
    testUndoCommitGateAndFocusRaces();
    testFocusLossLeavesCommitToClient();
    testCandidateContinueTypingCommitsSelectedCandidate();
    testCandidateKeypadPassthroughCommitsSelectedCandidate();
    testContinueTypingWithoutMatchingCandidateSkipsCommit();
    testSecureInputDuringCandidateCommitStopsDelivery();
    std::cout << "\nAll HazkeyState candidate-index tests passed.\n";
    return 0;
}
