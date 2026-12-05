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
#include "composing_cursor_view.h"
#include "hazkey_frontend.h"
#include "hazkey_frontend_hooks.h"
#include "hazkey_candidate_selection.h"
#include "hazkey_state.h"
#include "hazkey_utf8.h"
#include "live_convert_mode.h"
#include "serial_task_executor.h"

namespace {

using hazkey::ibus::HazkeyFrontend;
using hazkey::ibus::HazkeyState;

/** @brief テンキーの入力方法の既定値 (素通し) */
constexpr hazkey::config::Profile::KeypadInputMode kPassthrough =
    hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;

/**
 * @brief 複数ページにまたがるページ内位置から全体位置への解決を検証する
 *
 * 前提として13候補を5件ずつ表示する (ページは5/5/3件)
 * ページ0ではページ内0から4が全体0から4に解決し、ページ内5は拒否される
 * ページ1 (カーソル7) ではページ内0から4が全体5から9に解決する
 *
 * 最終の部分ページ (カーソル12) では、ページ内0から2が全体10から12に解決し、存在しない枠へのページ内3は後ろのページへ通り抜けず拒否される
 * 範囲外の全体カーソルは折り返さず拒否する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testMultiPageResolution() {
    // 前提: 13候補を5件ずつ表示 (ページは 5 / 5 / 3 件)
    // 実行・検証: ページ0ではページ内0..4が全体0..4に解決し、ページ内5は拒否
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 0, 0) == 0);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 0, 4) == 4);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 0, 5) == -1);

    // 実行・検証: ページ1 (カーソル7) ではページ内0..4が全体5..9に解決する
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 7, 0) == 5);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 7, 2) == 7);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 7, 4) == 9);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 7, 5) == -1);

    // 実行・検証: 最終の部分ページ (カーソル12 -> pageStart10、候補3件) では、ページ内0..2が全体10..12に解決する
    // ページ内3は存在しない枠への数字キーで、後ろのページへ通り抜けてはならない
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 12, 0) == 10);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 12, 2) == 12);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 12, 3) == -1);

    // 検証: 範囲外の全体カーソルは折り返さず拒否する。
    assert(HazkeyState::pageLocalToGlobalIndex(5, 13, 13, 0) == -1);

    std::cout << "[PASS] multi-page page-local -> global resolution\n";
}

/**
 * @brief サーバが返すsuggest/非suggestのページ形状での解決を検証する
 *
 * 前提として非suggest変換 (page_size 9) で候補10件を置く
 * キー"0" (ページ内9) がページ0の10件目を選ばず、そのリストのページ1は単一候補 (全体9) になる
 * 1ページにちょうど収まるsuggestリスト (page_size 3) では範囲内が解決し範囲外が拒否される
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testServerPageShapes() {
    // 前提: 非suggest変換 (page_size 9) で候補10件
    // 検証: キー"0" (ページ内9) がページ0の10件目を選んではならない
    assert(HazkeyState::pageLocalToGlobalIndex(9, 10, 0, 8) == 8);
    assert(HazkeyState::pageLocalToGlobalIndex(9, 10, 0, 9) == -1);

    // 検証: そのリストのページ1は単一候補 (全体9)
    assert(HazkeyState::pageLocalToGlobalIndex(9, 10, 9, 0) == 9);
    assert(HazkeyState::pageLocalToGlobalIndex(9, 10, 9, 1) == -1);

    // 前提: 1ページにちょうど収まるsuggestリスト (page_size 3)
    assert(HazkeyState::pageLocalToGlobalIndex(3, 3, 0, 2) == 2);
    assert(HazkeyState::pageLocalToGlobalIndex(3, 3, 0, 3) == -1);

    std::cout << "[PASS] server page shapes (suggest/non-suggest)\n";
}

/**
 * @brief 不正な入力値を全て拒否することを検証する
 *
 * ページ件数・候補総数・全体カーソル・ページ内位置のいずれかが不正 (0以下または範囲外) の場合、写像は-1を返す
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testInvalidInput() {
    assert(HazkeyState::pageLocalToGlobalIndex(0, 5, 0, 0) == -1);
    assert(HazkeyState::pageLocalToGlobalIndex(-1, 5, 0, 0) == -1);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 0, 0, 0) == -1);
    assert(HazkeyState::pageLocalToGlobalIndex(5, -1, 0, 0) == -1);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 5, -1, 0) == -1);
    assert(HazkeyState::pageLocalToGlobalIndex(5, 5, 0, -1) == -1);

    std::cout << "[PASS] invalid input rejected\n";
}

/**
 * @brief ライブ変換トグルが直前のONモードを記憶・復元することを検証する
 *
 * fcitx5-hazkey-communityのlive_convert_modeポリシーの移植である
 * 前提として、ホットキーはONからDISABLEDへの切替だけを行う
 * OFFへのトグルでは、現在のONモードを記憶してDISABLEDを返し、ONへのトグルでは記憶したモードを変更せず復元する
 * ALWAYSは、FOR_MULTIPLE_CHARSとは独立に復元される
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLiveConvertModeTransition() {
    // fcitx5-hazkey-communityのlive_convert_modeポリシーの移植 (Phase C):
    // ホットキーは、ON<->DISABLEDの切り替えだけを行い、直前のONモードを復元する
    using M = hazkey::config::Profile_AutoConvertMode;
    using hazkey::ibus::computeNextAutoConvertMode;

    // OFFへのトグル:
    // 現在のONモードを記憶して、DISABLEDを返す
    M remembered = M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS;
    assert(computeNextAutoConvertMode(
               M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
               remembered) == M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED);
    assert(remembered == M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS);

    // ONへのトグル:
    // 記憶したモードを変更せず復元する
    assert(computeNextAutoConvertMode(
               M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
               remembered) ==
           M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS);
    assert(remembered == M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS);

    // ALWAYSは、FOR_MULTIPLE_CHARSとは独立に復元される
    M rememberedAlways = M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS;
    assert(computeNextAutoConvertMode(
               M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
               rememberedAlways) ==
           M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS);

    std::cout << "[PASS] live-convert mode toggle transition\n";
}

/**
 * @brief Fcitx 5形式ホットキー文字列のパースと照合を検証する
 *
 * 前提として、hazkey-community-settingsが書くFcitx 5形式の文字列はIBusのkeyvalと完全一致モディファイアマスクへパースされる
 * 英字の大文字小文字は区別せず、Mod4はSuperへ畳む
 *
 * プロファイル値が空なら既定文字列へフォールバックし、MetaはSuperとは別の独自マスクを持つ
 * 不明トークン・キー2つ以上・キー欠落、およびパース不能や空のspecは決して一致しないspecを作る
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testHotkeyParsingAndMatching() {
    // Fcitx 5形式のホットキー文字列 (hazkey-community-settingsが書く) は、IBusのkeyval + 完全一致モディファイアマスクへパースされる
    // 英字の大文字小文字は区別せず、Mod4は[Super]へ畳む
    const auto live = HazkeyState::parseHotkey("Control+Shift+L", "F5");
    assert(live.keyval == IBUS_KEY_l);
    assert(live.modifiers == (IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK, live));
    // 大文字keyval ([Shift] + [英字]) も一致する
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_L, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK, live));
    // モディファイアの完全一致: 不足・過剰なモディファイアは一致しない
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_CONTROL_MASK, live));
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK | IBUS_MOD1_MASK, live));
    // ロックキーは無視する
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK | IBUS_LOCK_MASK, live));

    // プロファイル値が空なら既定文字列へフォールバックする。
    const auto accept = HazkeyState::parseHotkey("", "F5");
    assert(accept.keyval == IBUS_KEY_F5);
    assert(accept.modifiers == 0);
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_F5, 0, accept));
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_F4, 0, accept));

    // [Control] + [Alt] + [Z] (Zenzaiの既定値)
    const auto zenzai = HazkeyState::parseHotkey("Control+Alt+Z", "F5");
    assert(zenzai.modifiers == (IBUS_CONTROL_MASK | IBUS_MOD1_MASK));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_z, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, zenzai));

    // クライアントが[SUPER]と報告しても、Mod4と報告しても、[Super]に一致する
    const auto super = HazkeyState::parseHotkey("Super+L", "F5");
    assert(super.modifiers == IBUS_SUPER_MASK);
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_MOD4_MASK, super));
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_SUPER_MASK, super));

    // モディファイアトークンは大文字小文字を区別しない ("Ctrl" == "Control")
    const auto lower = HazkeyState::parseHotkey("ctrl+shift+l", "F5");
    assert(lower.keyval == IBUS_KEY_l);
    assert(lower.modifiers == (IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));

    // IBusのkeysym名と綴りが異なるQt PortableTextの表記
    assert(HazkeyState::parseHotkey("Space", "F5").keyval == IBUS_KEY_space);
    assert(HazkeyState::parseHotkey("PgUp", "F5").keyval == IBUS_KEY_Page_Up);
    assert(HazkeyState::parseHotkey("Esc", "F5").keyval == IBUS_KEY_Escape);

    // [Meta]は独自マスクを持つ ([Super]とは別)
    const auto meta = HazkeyState::parseHotkey("Meta+L", "F5");
    assert(meta.modifiers == IBUS_META_MASK);
    assert(HazkeyState::hotkeyMatches(IBUS_KEY_l, IBUS_META_MASK, meta));

    // 閉鎖的に失敗させる:
    // 不明トークン、キー2つ以上、キー欠落のいずれも、決して一致しないspecを作る
    assert(HazkeyState::parseHotkey("Bogus+L", "F5").keyval == 0);
    assert(HazkeyState::parseHotkey("L+M", "F5").keyval == 0);
    assert(HazkeyState::parseHotkey("Control+Shift", "F5").keyval == 0);

    // パース不能・空の specは決して一致しない
    const auto unset = HazkeyState::parseHotkey("", "");
    assert(unset.keyval == 0);
    assert(!HazkeyState::hotkeyMatches(IBUS_KEY_l, 0, unset));

    std::cout << "[PASS] hotkey parse/match\n";
}

/**
 * @brief [Alt]と数字1から9の厳密な組み合わせ判定を検証する
 *
 * FcitxのisAltDigitKeyEvent()に対応する
 * 前提としてちょうどAltと1から9だけが選択になり、[Alt]と[0]や他のモディファイア組み合わせは選択にならない
 *
 * ロックキーは無視し、Mod4は[Super]へ畳むため、Mod4と数字は[Alt]にならない
 * [AltGr]相当のMod5 / Mod3は[Alt]に含まれない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testAltDigitKeyPredicate() {
    // [Alt] + 数字の候補選択 (FcitxのisAltDigitKeyEvent()):
    // [Alt] + [1]..[9], [Alt] + [0]や他のモディファイア組み合わせは選択にならない
    for (guint k = IBUS_KEY_1; k <= IBUS_KEY_9; ++k) {
        assert(HazkeyState::isAltDigitKey(k, IBUS_MOD1_MASK));
    }
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_0, IBUS_MOD1_MASK));
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_SHIFT_MASK));
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_CONTROL_MASK));
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, 0));
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_a, IBUS_MOD1_MASK));
    // 他のホットキー述語と同様にロックキーは無視する
    assert(HazkeyState::isAltDigitKey(IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_LOCK_MASK));
    // Mod4は[Super]へ畳むため、Mod4 + [数字]は[Alt]にならない
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, IBUS_MOD4_MASK));
    // [AltGr]相当のMod5 (ISO_Level3_Shift) / Mod3は[Alt]に含まれない
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_MOD5_MASK));
    assert(!HazkeyState::isAltDigitKey(IBUS_KEY_1, IBUS_MOD1_MASK | IBUS_MOD3_MASK));

    std::cout << "[PASS] Alt-digit predicate\n";
}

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
                                 IBUS_MOD1_MASK, IBUS_MOD3_MASK,
                                 IBUS_MOD4_MASK, IBUS_MOD5_MASK}) {
        assert(!HazkeyState::candidateDigitIndex(IBUS_KEY_1, modifier));
    }

    std::cout << "[PASS] candidate digit key mapping\n";
}

/**
 * @brief [Ctrl]と[U] / [I] / [O] / [P] / [T]の直接変換ショートカット判定を検証する
 *
 * FcitxのctrlShortcutHandler()に対応する
 * 前提として、[Ctrl]のみが対象で、[Ctrl]と[Shift]や[Alt]の組み合わせやモディファイア無しはショートカットでない
 *
 * クライアントが[Ctrl]と英字をシフト無しの小文字keyvalで報告するため大文字小文字を区別せず照合する
 *
 * ショートカットでない英字は、アプリケーション側に残り、ロックキーは無視する
 * [AltGr]相当のMod5 / Mod3は、[Ctrl]に含まれない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testDirectConversionShortcut() {
    // [Ctrl] + [U] / [I] / [O] / [P] / [T]キーの直接変換 (FcitxのctrlShortcutHandler())
    // 大文字小文字を区別せず照合するのは、クライアントが[Ctrl] + [英字]をシフト無しの小文字keyvalで報告するため
    const guint shortcuts[] = {IBUS_KEY_u, IBUS_KEY_i, IBUS_KEY_o, IBUS_KEY_p, IBUS_KEY_t};
    for (guint k : shortcuts) {
        assert(HazkeyState::isDirectConversionShortcut(k, IBUS_CONTROL_MASK));
        assert(HazkeyState::isDirectConversionShortcut(
            k - 'a' + 'A', IBUS_CONTROL_MASK));
    }

    // [Ctrl]のみ:
    // [Ctrl] + [Shift] / [Alt]やモディファイア無しはショートカットでない
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, 0));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_MOD1_MASK));

    // ショートカットでない英字はアプリケーション側に残る
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_x, IBUS_CONTROL_MASK));
    // ロックキーは無視する
    assert(HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_LOCK_MASK));
    // [AltGr]相当のMod5 (ISO_Level3_Shift) / Mod3は[Ctrl]に含まれない
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD5_MASK));
    assert(!HazkeyState::isDirectConversionShortcut(IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD3_MASK));

    std::cout << "[PASS] Ctrl direct-conversion shortcut predicate\n";
}

/**
 * @brief AuxUpとAuxDownの単一補助テキスト枠への結合を検証する
 *
 * 前提としてfcitxはAuxUpとAuxDownが別パネルだがIBusは補助枠が1つしかないため結合する
 * 既存のフォーカス中表示"[n/total] Deletable"はバイト単位で同一に保つ
 *
 * 組成中は生ひらがなAuxUpとTabヒントを結合し、空の生ひらがなAuxUp (auxTextMode無効または組成末尾のカーソル) はAuxDownの前に先行スペースを残さない
 * AuxUpのみまたは両方無しの場合はそのまま返す
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testAuxiliaryTextJoin() {
    // Fcitxは、AuxUp / AuxDownが別パネルだが、IBusは補助枠が1つしかないため、HazkeyState::joinAuxiliaryText()で結合する
    // 既存のフォーカス中表示"[n/total] Deletable"は、バイト単位で同一に保つ
    assert(HazkeyState::joinAuxiliaryText("[1/3]", "Deletable") == "[1/3] Deletable");

    // 組成中 (フォーカス無し): 生ひらがなAuxUp + Tabヒント
    assert(HazkeyState::joinAuxiliaryText("あい", "[Press Tab to Select]") == "あい [Press Tab to Select]");

    // 空の生ひらがなAuxUp (auxTextMode無効、または組成末尾のカーソル) は、AuxDownの前に先行スペースを残してはならない
    assert(HazkeyState::joinAuxiliaryText("", "[Press Tab to Select]") == "[Press Tab to Select]");
    assert(HazkeyState::joinAuxiliaryText("", "[Direct Input]") == "[Direct Input]");

    // AuxUpのみ、または両方無しの場合
    assert(HazkeyState::joinAuxiliaryText("あい", "") == "あい");
    assert(HazkeyState::joinAuxiliaryText("", "") == "");

    std::cout << "[PASS] auxiliary text join (no leading space when empty)\n";
}

/**
 * @brief ZenzaiトグルヒントのAuxDownへの重ね合わせを検証する
 *
 * ibus-rimeのstatus_hint方式による
 * 前提として待機中のトグルはAuxDownが空なのでヒント単体がそのまま見え (空文字列や先行スペース付きでは不可)、AuxDownがあるときはそれを消さず前に付ける
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testZenzaiHintOverlay() {
    // Zenzaiトグルヒント (ibus-rimeのstatus_hint方式) は、同じ結合でAuxDownへ重ねる
    // 待機中のトグルはAuxDownが空なので、ヒント単体が見えなければならず (空文字列や先行スペース付きでは不可)、
    // AuxDownがある時はそれを消さず前に付ける
    assert(HazkeyState::joinAuxiliaryText("Zenzai enabled", "") == "Zenzai enabled");
    assert(HazkeyState::joinAuxiliaryText("Zenzai disabled", "") == "Zenzai disabled");
    assert(HazkeyState::joinAuxiliaryText("Zenzai enabled", "[Direct Input]") == "Zenzai enabled [Direct Input]");
    assert(HazkeyState::joinAuxiliaryText("Zenzai enabled", "[Press Tab to Select]") == "Zenzai enabled [Press Tab to Select]");

    std::cout << "[PASS] zenzai hint overlays AuxDown\n";
}

/**
 * @brief ライブ変換トグルヒントのAuxDownへの重ね合わせを検証する
 *
 * 前提としてライブ変換トグルは共有の一時ヒントを再利用するためZenzaiヒントと同じ結合で重ねる
 * 待機中は単体で見え、既存AuxDownの前にそれを消さず付ける
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLiveConvertHintOverlay() {
    // ライブ変換トグルは共有の一時ヒントを再利用するため、同じ結合でAuxDownへ重ねる:
    // 待機中は単体で見え、既存AuxDownの前にそれを消さず付ける
    assert(HazkeyState::joinAuxiliaryText("Live conversion enabled", "") == "Live conversion enabled");
    assert(HazkeyState::joinAuxiliaryText("Live conversion disabled", "") == "Live conversion disabled");
    assert(HazkeyState::joinAuxiliaryText("Live conversion enabled", "[Direct Input]") == "Live conversion enabled [Direct Input]");
    assert(HazkeyState::joinAuxiliaryText("Live conversion disabled", "[Press Tab to Select]") == "Live conversion disabled [Press Tab to Select]");

    std::cout << "[PASS] live conversion hint overlays AuxDown\n";
}

/**
 * @brief Shift単体押下相当のモディファイア状態判定を検証する
 *
 * ShiftリリースがRELEASE (直接入力をトグル) とCANCELのどちらを送るかを決める
 * 前提として、ツールキットが[Shift]のKeyPressをShift適用前の採取state (state 0) で報告しても単体の[Shift]を検出しなければならない
 * 単体の[Shift]ではSHIFTビットの有無を問わず、ロックキーは無視する
 *
 * 他のモディファイアがあれば単体ではなく、Mod4は[Super]へ畳み、[AltGr]相当のMod5 / Mod3は単体[Shift]の条件を満たさない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLoneShiftModifierState() {
    // [Shift]キーリリースがRELEASE (直接入力をトグル) と CANCELのどちらを送るかを決める
    // ツールキットが[Shift]のKeyPressを[Shift]適用前の採取state (state 0) で報告しても、単体の[Shift]を検出しなければならない
    using hazkey::ibus::isLoneShiftModifierState;

    // 単体の[Shift]
    // SHIFTビットの有無は問わない
    assert(isLoneShiftModifierState(IBUS_SHIFT_MASK));
    assert(isLoneShiftModifierState(0));

    // ロックキーは無視する
    assert(isLoneShiftModifierState(IBUS_SHIFT_MASK | IBUS_LOCK_MASK));

    // 他のモディファイアが ([Shift]より先に) あれば単体ではない
    assert(!isLoneShiftModifierState(IBUS_CONTROL_MASK));
    assert(!isLoneShiftModifierState(IBUS_CONTROL_MASK | IBUS_SHIFT_MASK));
    assert(!isLoneShiftModifierState(IBUS_MOD1_MASK));
    assert(!isLoneShiftModifierState(IBUS_MOD1_MASK | IBUS_SHIFT_MASK));
    assert(!isLoneShiftModifierState(IBUS_SUPER_MASK));
    assert(!isLoneShiftModifierState(IBUS_META_MASK));

    // Mod4は[Super]へ畳む
    assert(!isLoneShiftModifierState(IBUS_MOD4_MASK));

    // [AltGr]相当のMod5 / Mod3は単体[Shift]の条件を満たさない
    assert(!isLoneShiftModifierState(IBUS_SHIFT_MASK | IBUS_MOD5_MASK));
    assert(!isLoneShiftModifierState(IBUS_SHIFT_MASK | IBUS_MOD3_MASK));

    std::cout << "[PASS] lone-Shift modifier state predicate\n";
}

/**
 * @brief 候補モードにおける[Alt]と[Shift]と[Space]や[Tab]の無操作組み合わせ判定を検証する
 *
 * 前提としてFcitxのちょうどAltとShiftな候補モードNOP組み合わせを置く
 * [Alt]と[Shift]の[Space]と[Tab]だけを消費する
 *
 * [Shift]と[Tab]は、IBusクライアントからISO_Left_Tabとして報告されることが多いため含め、
 * [Alt]無しのISO_Left_Tabや余分なモディファイア付き、対象外キーは消費しない
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testAltShiftSpaceOrTabPredicate() {
    // 前提: Fcitxの[Alt] + [Shift]キーな候補モードNOP組み合わせ
    // 実行・検証: [Alt] + [Shift]の[Space]と[Tab]だけを消費する
    const guint altShift = IBUS_MOD1_MASK | IBUS_SHIFT_MASK;
    assert(HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_space, altShift));
    assert(HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_Tab, altShift));
    // [Shift] + [Tab]キーは、IBusクライアントからISO_Left_Tabとして報告されることが多い
    assert(HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_ISO_Left_Tab, altShift));
    assert(!HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_ISO_Left_Tab, IBUS_SHIFT_MASK));
    assert(!HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_space, altShift | IBUS_CONTROL_MASK));
    assert(!HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_Tab, altShift | IBUS_SUPER_MASK));
    assert(!HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_space, altShift | IBUS_MOD5_MASK));
    assert(!HazkeyState::isAltShiftSpaceOrTab(IBUS_KEY_Return, altShift));

    std::cout << "[PASS] Alt+Shift Space/Tab no-op predicate\n";
}

/**
 * @brief IBusページ内枠向けのFcitx互換数字ラベルを検証する
 *
 * 前提としてfcitxのdefaultSelectionKeysに対応するIBusページ内枠を置く
 * 枠0から8に1から9を付け、枠9に0を付け、それ以外の番号は空にする
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testSelectionLabels() {
    // 前提: FcitxのdefaultSelectionKeysに対応するIBusページ内枠
    // 実行・検証: 枠0..9に1..9、0を付け、それ以外の番号は空にする
    for (int index = 0; index < 9; ++index) {
        assert(HazkeyState::selectionLabelForIndex(index) ==
               std::to_string(index + 1));
    }
    assert(HazkeyState::selectionLabelForIndex(9) == "0");
    assert(HazkeyState::selectionLabelForIndex(-1).empty());
    assert(HazkeyState::selectionLabelForIndex(10).empty());

    std::cout << "[PASS] Fcitx-compatible candidate selection labels\n";
}

void testCandidatePageSizeMatchesSelectionLabels() {
    assert(hazkey::ibus::clampCandidatePageSize(0) == 1);
    assert(hazkey::ibus::clampCandidatePageSize(10) == 10);
    assert(hazkey::ibus::clampCandidatePageSize(16) ==
           hazkey::ibus::kCandidateSelectionLabelCount);
    const int pageSize = hazkey::ibus::clampCandidatePageSize(16);
    assert(HazkeyState::pageLocalToGlobalIndex(pageSize, 20, 0, 9) == 9);
    assert(HazkeyState::pageLocalToGlobalIndex(pageSize, 20, 0, 10) == -1);

    std::cout << "[PASS] candidate page size matches selection labels\n";
}

void testSecureInputContentType() {
#if IBUS_CHECK_VERSION(1, 5, 4)
    assert(HazkeyFrontend::isSecureInputContentType(
        IBUS_INPUT_PURPOSE_PASSWORD, 0));
    assert(HazkeyFrontend::isSecureInputContentType(IBUS_INPUT_PURPOSE_PIN, 0));
#endif
#if IBUS_CHECK_VERSION(1, 5, 26)
    assert(HazkeyFrontend::isSecureInputContentType(
        0, IBUS_INPUT_HINT_PRIVATE));
#endif
    assert(!HazkeyFrontend::isSecureInputContentType(0, 0));

    std::cout << "[PASS] secure input content-type decision\n";
}

void testInvalidUtf8IsMadeValid() {
    const std::string invalid = std::string("before") + "\xff" + "after";
    const std::string valid = hazkey::ibus::makeValidUtf8(invalid);
    assert(g_utf8_validate(valid.c_str(), -1, nullptr));
    assert(valid.starts_with("before"));
    assert(valid.ends_with("after"));

    std::cout << "[PASS] invalid UTF-8 is replaced before IBus rendering\n";
}

/**
 * @brief IBusケーパビリティの利用可否ゲートを検証する
 *
 * 前提としてset_capabilitiesを呼ばないレガシークライアントでは従来の全capabilityありの挙動を保つ
 * 明示のcapability集合では通知された機能だけが利用可能になる
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testCapabilityAvailability() {
    // 前提: set_capabilitiesを呼ばないレガシークライアント
    // 実行・検証: 従来の全capabilityありの挙動を保つ
    assert(HazkeyState::capabilityIsAvailable(
        0, false, IBUS_CAP_SURROUNDING_TEXT));

    // 前提: 明示のcapability集合
    // 実行・検証: 通知された機能だけが利用可能になる
    assert(HazkeyState::capabilityIsAvailable(IBUS_CAP_SURROUNDING_TEXT, true, IBUS_CAP_SURROUNDING_TEXT));
    assert(!HazkeyState::capabilityIsAvailable(IBUS_CAP_PREEDIT_TEXT, true, IBUS_CAP_SURROUNDING_TEXT));

    std::cout << "[PASS] capability availability gate\n";
}

/**
 * @brief roundがFALSEのIBus候補テーブル移動と等価な純粋計算を検証する
 *
 * 前提として候補テーブルはメインループ上で構築されるようになったため、roundがFALSEのページとカーソル移動を純粋な計算として再実装している
 * これらの表明は、挙動をIBusのibus_lookup_table_{page,cursor}_{up,down}()に固定する
 * カーソルは末尾で折り返し、最終ページ上ではそのページ先頭に留まり、prevPageは1ページ分引いてからそのページ先頭へ正規化する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testLookupPageArithmetic() {
    // カーソルの折り返し (round=FALSE -> 呼び出し元が先頭 / 末尾へ折り返す)
    assert(HazkeyState::advanceCursorIndex(0, 3) == 1);
    assert(HazkeyState::advanceCursorIndex(2, 3) == 0);
    assert(HazkeyState::advanceCursorIndex(-1, 3) == 0);
    assert(HazkeyState::advanceCursorIndex(0, 0) == 0);
    assert(HazkeyState::backCursorIndex(0, 3) == 2);
    assert(HazkeyState::backCursorIndex(2, 3) == 1);
    assert(HazkeyState::backCursorIndex(-1, 3) == 0);

    // 13候補、1ページ 5件 -> ページは[0..4][5..9][10..12]
    assert(HazkeyState::nextPageStart(0, 5, 13) == 5);
    assert(HazkeyState::nextPageStart(4, 5, 13) == 5);
    assert(HazkeyState::nextPageStart(7, 5, 13) == 10);
    // 最終ページ上ではこのページの先頭に留まる。
    assert(HazkeyState::nextPageStart(12, 5, 13) == 10);

    // 最終ページ上では、prevPageはカーソルから1ページ分引いてからそのページ先頭へ正規化する (IBusの[page_up]の意味)
    assert(HazkeyState::prevPageStart(12, 5) == 5);
    assert(HazkeyState::prevPageStart(7, 5) == 0);
    assert(HazkeyState::prevPageStart(3, 5) == 0);

    std::cout << "[PASS] lookup page/cursor arithmetic\n";
}

/**
 * @brief 同期的消費判定が保守的かつ精密であることを検証する
 *
 * 前提としてワーカーが後で転送するキーにTRUEを返してもよいが、動作中の組成や候補リストが所有するキーにFALSEを返してはならない
 * 待機中は印字可能キーをIMEが所有し、[Enter]と[Esc]と[矢印]やリリースと[Shift]、ショートカットでない[Ctrl]組み合わせはアプリケーション側に残す
 *
 * 組成中は確定や取消や直接変換や[Alt]と[数字]をIMEが所有し、候補モードは移動と確定キーをControl分岐より先に扱う
 * プロファイル読み込み前はモディファイア付き組み合わせを暫定的に消費する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testConsumeDecision() {
    using hazkey::ibus::HazkeyFrontend;
    using hazkey::ibus::HazkeyState;

    HazkeyFrontend::DecisionInput idle;
    idle.profileLoaded = true;
    idle.liveConvert = HazkeyState::parseHotkey("", "Control+Shift+L");
    idle.zenzaiToggle = HazkeyState::parseHotkey("", "Control+Alt+Z");
    idle.acceptPrediction = HazkeyState::parseHotkey("", "F5");
    idle.deleteLearning = HazkeyState::parseHotkey("", "Control+D");

    // 印字可能キーは常にIMEが所有する
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_a, 0, idle));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_space, 0, idle));
    // 待機中のReturn/Escape/矢印はアプリケーション側
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Return, 0, idle));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Escape, 0, idle));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Left, 0, idle));
    // リリースと[Shift]キーは消費しない
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_a, IBUS_RELEASE_MASK, idle));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Shift_L, 0, idle));
    // ショートカットでない[Ctrl]組み合わせはアプリケーション側に残る
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_c, IBUS_CONTROL_MASK, idle));

    auto composing = idle;
    composing.composing = true;
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Return, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Escape, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_u, IBUS_CONTROL_MASK, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_1, IBUS_MOD1_MASK, composing));
    // 組成が無ければ、[Alt] + [数字]キーは選択にならない
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_1, IBUS_MOD1_MASK, idle));

    auto candidate = idle;
    candidate.listFocused = true;
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_d, IBUS_CONTROL_MASK, candidate));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_3, 0, candidate));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_0, 0, candidate));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_1, 0, candidate));
    assert(HazkeyFrontend::decideConsumeKey(
        IBUS_KEY_KP_0, IBUS_MOD2_MASK, candidate));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_End, 0, candidate));
    assert(!HazkeyFrontend::decideConsumeKey(
        IBUS_KEY_KP_1, IBUS_CONTROL_MASK, candidate));
    // 候補モードは移動/確定キーをControl分岐より先に扱う
    // (HazkeyState::candidateKeyEvent に対応) ため、[Ctrl]+ [Enter]キーと[Ctrl] + [F6]キーはIMEのキーになる
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Return, IBUS_CONTROL_MASK, candidate));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_F6, IBUS_CONTROL_MASK, candidate));
    // [Ctrl] + [英字]キーはショートカットでなくアプリケーション側
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_x, IBUS_CONTROL_MASK, candidate));
    // 候補モードの[Alt] + [英字]キーはアプリケーションへ転送する
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_x, IBUS_MOD1_MASK, candidate));

    // プロファイル読み込み前は、モディファイア付き組み合わせは暫定的に消費する
    HazkeyFrontend::DecisionInput unloaded;
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_c, IBUS_CONTROL_MASK, unloaded));

    std::cout << "[PASS] synchronous consume decision\n";
}

/**
 * @brief カナ種切替キーの同期消費判定を検証する
 *
 * - 既定の[無変換]キーは、組成中と候補の選択中に消費し、未入力時はアプリケーションへ渡す
 * - [Ctrl]を含むキーへ割り当てた場合も、組成中と候補の選択中はモディファイア透過より先に消費する
 * - 別のキーへ割り当てた場合や無効にした場合も、組成中と候補の選択中の[無変換]キーは消費する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testKanaCycleConsumeDecision() {
    HazkeyFrontend::DecisionInput idle;
    idle.profileLoaded = true;
    idle.liveConvert = HazkeyState::parseHotkey("", "Control+Shift+L");
    idle.zenzaiToggle = HazkeyState::parseHotkey("", "Control+Alt+Z");
    idle.acceptPrediction = HazkeyState::parseHotkey("", "F5");
    idle.deleteLearning = HazkeyState::parseHotkey("", "Control+D");
    idle.kanaCycle = HazkeyState::parseHotkey("", "Muhenkan");
    assert(idle.kanaCycle.keyval == IBUS_KEY_Muhenkan);
    assert(idle.kanaCycle.modifiers == 0);

    auto composing = idle;
    composing.composing = true;
    auto candidate = idle;
    candidate.listFocused = true;

    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, idle));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, candidate));

    const auto rebound = HazkeyState::parseHotkey("Control+K", "Muhenkan");
    for (auto* in : {&idle, &composing, &candidate}) {
        in->kanaCycle = rebound;
    }
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, idle));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, candidate));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, candidate));

    for (auto* in : {&idle, &composing, &candidate}) {
        in->kanaCycle = HazkeyState::HotkeySpec{};
    }
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_k, IBUS_CONTROL_MASK, composing));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, idle));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Muhenkan, 0, candidate));

    std::cout << "[PASS] kana cycle consume decision\n";
}

/**
 * @brief HomeとEndを組成中のみ消費することを検証する
 *
 * [Home]と[End]キーは、組成カーソルを動かす (fcitx5-hazkey-communityも同じく消費する) ため、組成中はアプリケーションへ届けてはならない
 * 組成が無ければテンキー版を含め届け続けなければならず、さもないと全テキスト欄でキャレットキーが飲み込まれる
 *
 * [Left]と[Right]キーは従来どおり待機中は、アプリケーション側で組成中はIME側になり、
 * 組成中でもモディファイア付きの[Home]と[End]はIMEのキーでない ([Ctrl]と[Home]は文書単位のアプリケーションショートカット)
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testHomeEndConsumeDecision() {
    using hazkey::ibus::HazkeyFrontend;
    using hazkey::ibus::HazkeyState;

    HazkeyFrontend::DecisionInput idle;
    idle.profileLoaded = true;
    idle.liveConvert = HazkeyState::parseHotkey("", "Control+Shift+L");
    idle.zenzaiToggle = HazkeyState::parseHotkey("", "Control+Alt+Z");
    idle.acceptPrediction = HazkeyState::parseHotkey("", "F5");
    idle.deleteLearning = HazkeyState::parseHotkey("", "Control+D");

    // 待機中:
    // テンキー版を含め、[Home] / [End]キーはアプリケーション側
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Home, 0, idle));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_End, 0, idle));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_Home, 0, idle));
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_End, 0, idle));

    // 組成中:
    // IMEが所有し、開いた組成の下でアプリケーションのカーソルが動かないようにする
    auto composing = idle;
    composing.composing = true;
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Home, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_End, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_Home, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_End, 0, composing));

    // [Left] / [Right]キーは従来どおり:
    // 待機中はアプリケーション側、組成中はIME側 (一時停止モードを駆動するカーソル移動キー)
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Right, 0, idle));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Left, 0, composing));
    assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_Right, 0, composing));

    // 組成中でも[Home] / [End]キーのモディファイア付きは、IMEのキーでない
    // ([Ctrl] + [Home]キーは、文書単位のアプリケーションショートカット)
    assert(!HazkeyFrontend::decideConsumeKey(IBUS_KEY_Home, IBUS_CONTROL_MASK, composing));

    std::cout << "[PASS] Home/End consumed only while composing\n";
}

/**
 * @brief 一時停止モード規則が共有モジュール由来であることを検証する
 *
 * 共有の一時停止モード規則こそIBusフロントエンドが使うべきものであり、独自再実装は両フロントエンドの乖離を招く
 *
 * 前提として末尾ではカーソルが末尾にあり、最終文字上や途中では末尾にないことを確認する
 * IBusは文字数オフセットを受け取るためかなは1文字ずつ数える
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testPauseModeRulesAreShared() {
    using hazkey::frontend::caretCharOffset;
    using hazkey::frontend::composingTextOf;
    using hazkey::frontend::ComposingTextWithCursor;
    using hazkey::frontend::cursorAtEnd;

    const ComposingTextWithCursor atEnd{"あいう", "", ""};
    assert(cursorAtEnd(atEnd));

    // 最終文字上は末尾ではないため、ライブ変換は一時停止のまま。
    const ComposingTextWithCursor onLast{"あい", "う", ""};
    assert(!cursorAtEnd(onLast));
    // IBus は文字数オフセットを受け取るため、かなは1文字ずつ数える。
    assert(caretCharOffset(onLast) == 2);
    assert(composingTextOf(onLast) == "あいう");

    const ComposingTextWithCursor middle{"あ", "い", "うえ"};
    assert(!cursorAtEnd(middle));
    assert(caretCharOffset(middle) == 1);
    assert(composingTextOf(middle) == "あいうえ");

    std::cout << "[PASS] pause-mode rules come from the shared module\n";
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
 * @brief 周辺テキスト待ちの判定条件を検証する
 *
 * フロントエンドはスペース・解放・Shift・修飾子付き・組成中・候補焦点中のキーで判定を依頼せず、
 * プロファイル読込後は右文脈と周辺テキスト対応の報告がある場合だけ依頼する
 * ワーカーは右文脈ON・周辺テキスト対応・未固定・未受信の全てを満たす入力可能キーだけを保留する
 *
 * @internal 匿名名前空間内の実装専用テスト
 */
void testSurroundingGateConditions() {
    using hazkey::ibus::HazkeyFrontend;
    using hazkey::ibus::HazkeyState;

    // 未組成の入力可能キーは、プロファイル未読込なら設定が不明なため依頼し、読込後はヒントに従う
    assert(HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, 0, false, false, false, false, kPassthrough));
    assert(HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, 0, false, false, true, true, kPassthrough));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, 0, false, false, true, false, kPassthrough));
    // スペース・解放・Shift・修飾子付き・非入力キーは依頼しない
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_space, 0, false, false, true, true, kPassthrough));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, IBUS_RELEASE_MASK, false, false, true, true, kPassthrough));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_Shift_L, 0, false, false, true, true, kPassthrough));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, IBUS_CONTROL_MASK, false, false, true, true, kPassthrough));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_Return, 0, false, false, true, true, kPassthrough));
    // 組成中と候補焦点中は新しい組成ではないため依頼しない
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, 0, true, false, true, true, kPassthrough));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_a, 0, false, true, true, true, kPassthrough));

    // ワーカーは全条件を満たすときだけ保留する
    assert(HazkeyState::shouldGateFirstInput(IBUS_KEY_a, true, true, false, false, 0, kPassthrough));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_space, true, true, false, false, 0, kPassthrough));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_Return, true, true, false, false, 0, kPassthrough));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_a, false, true, false, false, 0, kPassthrough));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_a, true, false, false, false, 0, kPassthrough));
    // 確定直後に退避・復元した固定内容を持つ組成は待たない
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_a, true, true, true, false, 0, kPassthrough));
    // 周辺テキストを受信済みなら待たない
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_a, true, true, false, true, 0, kPassthrough));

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
        candidateDigitKeyActionUnspecified_ = false;
    }

    void setCandidateDigitKeyActionUnspecified() {
        std::lock_guard<std::mutex> lock(mutex_);
        candidateDigitKeyMovesCursor_.reset();
        candidateDigitKeyActionUnspecified_ = true;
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

    void blockNextContext() {
        std::lock_guard<std::mutex> lock(mutex_);
        blockNextContext_ = true;
    }

    void blockNextConfig() {
        std::lock_guard<std::mutex> lock(mutex_);
        blockNextConfig_ = true;
    }

    void blockNextCommit() {
        std::lock_guard<std::mutex> lock(mutex_);
        blockNextCommit_ = true;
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

    /** @brief get_composing_stringの返却文字列を上書きする */
    void setComposingTextOverride(std::optional<std::string> text) {
        std::lock_guard<std::mutex> lock(mutex_);
        composingTextOverride_ = std::move(text);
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

    int undoLastCommitRequests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return undoLastCommitRequests_;
    }

    void setRejectNextCommit(bool reject) {
        std::lock_guard<std::mutex> lock(mutex_);
        rejectNextCommit_ = reject;
    }

    void setDropNextCommitResponse(bool drop) {
        std::lock_guard<std::mutex> lock(mutex_);
        dropNextCommitResponse_ = drop;
    }

    void setEmptyEchoNextCommit(bool empty) {
        std::lock_guard<std::mutex> lock(mutex_);
        emptyEchoNextCommit_ = empty;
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

    std::string kana(bool katakana) const { return kanaOf(romaji_, katakana); }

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
                if (rejectNextCommit_) {
                    rejectNextCommit_ = false;
                    response.set_status(hazkey::FAILED);
                    response.set_error_message("Candidates are stale");
                    break;
                }
                const auto& req = request.commit_composition();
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
                if (emptyEchoNextCommit_) {
                    emptyEchoNextCommit_ = false;
                    res->clear_committed_text();
                }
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
                break;
            }
            case hazkey::RequestEnvelope::kUndoLastCommit: {
                ++undoLastCommitRequests_;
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
                pendingUndo_.reset();
                romaji_.clear();
                cursor_ = 0;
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
                if (blockNextContext_) {
                    blockNextContext_ = false;
                    contextBlocked_ = true;
                    contextCondition_.notify_all();
                    contextCondition_.wait(lock, [this] {
                        return releaseContext_ || stop_.load();
                    });
                    contextBlocked_ = false;
                    releaseContext_ = false;
                }
                break;
            case hazkey::RequestEnvelope::kInputChar:
                pendingUndo_.reset();
                ++inputChars_;
                inputCharRequests_.emplace_back(request.input_char().text(),
                                                request.input_char().bypass_keymap());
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
                response.set_text(composingTextOverride_.value_or(
                    kana(request.get_composing_string().char_type() ==
                         hazkey::commands::GetComposingString_CharType_KATAKANA_FULL)));
                break;
            case hazkey::RequestEnvelope::kGetHiraganaWithCursor:
            {
                auto* parts = response.mutable_text_with_cursor();
                parts->set_beforecursosr(kanaOf(romaji_.substr(0, cursor_), false));
                if (cursor_ < romaji_.size()) {
                    parts->set_oncursor(kanaOf(romaji_.substr(cursor_, 1), false));
                    parts->set_aftercursor(kanaOf(romaji_.substr(cursor_ + 1), false));
                }
                break;
            }
            case hazkey::RequestEnvelope::kGetCandidates: {
                const std::string hiragana = kana(false);
                const std::string converted = hiragana == "あい" ? "愛" : hiragana;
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
            case hazkey::RequestEnvelope::kGetCurrentInputMode:
                response.mutable_current_input_mode_info()->set_input_mode(
                    hazkey::commands::CurrentInputModeInfo_InputMode_NORMAL);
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
                if (candidateDigitKeyActionUnspecified_) {
                    profile->set_candidate_digit_key_action(
                        hazkey::config::Profile::CANDIDATE_DIGIT_KEY_ACTION_UNSPECIFIED);
                } else if (candidateDigitKeyMovesCursor_.has_value()) {
                    profile->set_candidate_digit_key_action(
                        *candidateDigitKeyMovesCursor_
                            ? hazkey::config::Profile::CANDIDATE_DIGIT_MOVE_CURSOR
                            : hazkey::config::Profile::CANDIDATE_DIGIT_SELECT_AND_COMMIT);
                }
                if (kanaCycleHotkey_.has_value()) {
                    profile->set_kana_cycle_hotkey(*kanaCycleHotkey_);
                }
                if (undoCommitHotkey_.has_value()) {
                    profile->set_undo_commit_hotkey(*undoCommitHotkey_);
                }
                if (keypadInputMode_.has_value()) {
                    profile->set_keypad_input_mode(*keypadInputMode_);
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
    bool candidateDigitKeyActionUnspecified_ = false;
    int candidatePageSize_ = 9;
    int suggestCandidateRequests_ = 0;
    bool blockNextContext_ = false;
    bool blockNextConfig_ = false;
    bool blockNextCommit_ = false;
    bool blockNextUndo_ = false;
    bool contextBlocked_ = false;
    bool releaseContext_ = false;
    bool undoBlocked_ = false;
    bool releaseUndo_ = false;
    std::optional<std::string> kanaCycleHotkey_;
    std::optional<std::string> undoCommitHotkey_;
    bool kanaCycleFails_ = false;
    int kanaCycleRequests_ = 0;
    int commitCompositionRequests_ = 0;
    int undoLastCommitRequests_ = 0;
    bool rejectNextCommit_ = false;
    bool dropNextCommitResponse_ = false;
    bool emptyEchoNextCommit_ = false;  ///< 次の確定応答の確定文字列を空にする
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
    uint64_t revision_ = 1;
    hazkey::config::Profile_AutoConvertMode autoConvertMode_ =
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS;  ///< プロファイルで返す自動変換モード
    bool emptyCandidates_ = false;                                    ///< 候補0件応答を強制するか
    std::optional<std::string> liveTextOverride_;                     ///< live_textの上書き値
    std::optional<std::string> composingTextOverride_;                ///< get_composing_stringの上書き値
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
    // 組成中と候補の選択中の両方でカナ種切替が優先する (Fcitx版と同じ)
    struct Rebinding {
        const char* hotkey;
        guint keyval;
        guint modifiers;
    };
    for (const Rebinding& rebinding :
         {Rebinding{"Control+U", IBUS_KEY_u, IBUS_CONTROL_MASK},
          Rebinding{"Alt+1", IBUS_KEY_1, IBUS_MOD1_MASK}}) {
        for (const bool candidateFocused : {false, true}) {
            run([&](SurroundingFakeServer& server) {
                    server.setKanaCycleHotkey(std::string(rebinding.hotkey));
                    server.setSelectableCandidates(candidateFocused);
                },
                [&](SurroundingFakeServer& server, hazkey::frontend::SerialTaskExecutor& executor,
                    const std::shared_ptr<HazkeyState>& state) {
                    typeKey(executor, state, IBUS_KEY_a);
                    if (candidateFocused) {
                        typeKey(executor, state, IBUS_KEY_Tab);
                    }
                    assert(press(executor, state, rebinding.keyval, rebinding.modifiers) == TRUE);
                    assert(server.kanaCycleRequests() == 1);
                    assert(server.prefixCompletions() == 0);
                });
        }
    }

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
            state->resumeGatedInput(IBUS_KEY_a, 0, true);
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
            state->setOperationEpoch(2);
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
            state->setOperationEpoch(2);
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
        std::vector<Attribute> attributes;  ///< 文字列へ付与された装飾属性一覧
    };
    /** @brief UpdateLookupTableシグナルの受信内容 */
    struct LookupSignal {
        bool visible = false;        ///< 候補テーブルを表示するか
        guint cursorPos = 0;         ///< 候補テーブルのカーソル位置
        bool cursorVisible = false;  ///< 候補カーソルがフォーカス表示か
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
        } else if (g_strcmp0(member, "DeleteSurroundingText") == 0) {
            gint offset = 0;
            guint nchars = 0;
            g_variant_get(g_dbus_message_get_body(message), "(iu)", &offset,
                          &nchars);
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->deleteSurroundings_.emplace_back(offset, nchars);
        } else if (g_strcmp0(member, "UpdateAuxiliaryText") == 0 ||
                   g_strcmp0(member, "HideAuxiliaryText") == 0) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            ++self->auxEventCount_;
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

    /** @brief UpdateAuxiliaryTextおよびHideAuxiliaryTextの累計受信回数を返す */
    int auxEventCount() {
        std::lock_guard<std::mutex> lock(mutex_);
        return auxEventCount_;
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

   private:
    std::mutex mutex_;
    std::vector<Event> events_;
    int commitTextCount_ = 0;
    std::vector<std::string> commitTexts_;
    int preeditUpdateCount_ = 0;
    int lookupTableUpdateCount_ = 0;
    int hideLookupTableCount_ = 0;
    int hidePreeditCount_ = 0;       ///< HidePreeditTextの受信回数
    int auxEventCount_ = 0;          ///< Aux更新・非表示シグナルの累計受信回数
    guint lastSyncBarrier_ = 0;      ///< 最後に受信したTestSyncBarrierの連番
    std::vector<UiSignal> uiSignals_;  ///< 受信順に記録したUI系シグナル列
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
        bool unspecified = false;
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
        if (scenario.unspecified) {
            server.setCandidateDigitKeyActionUnspecified();
        } else {
            server.setCandidateDigitKeyAction(scenario.moveCursor);
        }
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
            assert(driver.press(IBUS_KEY_0, 0) == TRUE);
            assert(server.completedCandidateIndices() ==
                   std::vector<int>{9});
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

    run(Scenario{true, 9, makeCandidates(3)},
        [&](SurroundingFakeServer& server, const Driver& driver) {
            driver.type(IBUS_KEY_a);
            driver.type(IBUS_KEY_Tab);
            const int inputCount = server.inputChars();
            assert(driver.press(IBUS_KEY_2, 0) == TRUE);
            assert(server.prefixCompletions() == 0);
            assert(server.inputChars() == inputCount);
            assert(driver.press(IBUS_KEY_Return, 0) == TRUE);
            assert(server.completedCandidateIndices() ==
                   std::vector<int>{1});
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

    run(Scenario{false, 9, makeCandidates(3), true},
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
 * @brief テンキーの文字キーの同期消費判定を、状態・入力方法・修飾・プロファイル読込の組み合わせで検証する
 *
 * - 候補の選択中は、数字 (候補選択) も非数字も全ての入力方法で消費する
 * - 組成中は全ての入力方法で消費する (素通しでもワーカーが組成を確定してから半角の文字を確定する)
 * - 未入力時は、読込済みで半角・全角のときだけ消費し、素通しとプロファイル未読込はアプリケーションへ渡す
 * - NumLock (Mod2) は修飾なしとして扱う
 * - [Ctrl] / [Alt]付きは、読込済みなら全ての入力方法でアプリケーションへ渡し、未読込なら従来どおり投機的に消費する
 * - [Shift] / [AltGr] (Mod5) 付きも全ての状態・全ての入力方法でアプリケーションへ渡す
 */
void testKeypadConsumeDecision() {
    using hazkey::config::Profile;
    enum class Phase { Idle, Composing, ListFocused };
    const Profile::KeypadInputMode modes[] = {
        Profile::KEYPAD_INPUT_PASSTHROUGH, Profile::KEYPAD_INPUT_HALFWIDTH,
        Profile::KEYPAD_INPUT_FULLWIDTH, Profile::KEYPAD_INPUT_MODE_UNSPECIFIED};
    const guint keys[] = {IBUS_KEY_KP_Add, IBUS_KEY_KP_Decimal, IBUS_KEY_KP_3,
                          IBUS_KEY_KP_0, IBUS_KEY_KP_Separator};
    for (const Phase phase : {Phase::Idle, Phase::Composing, Phase::ListFocused}) {
        for (const auto mode : modes) {
            for (const bool profileLoaded : {false, true}) {
                for (const guint keyval : keys) {
                    HazkeyFrontend::DecisionInput in;
                    in.composing = phase != Phase::Idle;
                    in.listFocused = phase == Phase::ListFocused;
                    in.profileLoaded = profileLoaded;
                    in.keypadInputMode = mode;
                    const bool capturingMode = mode == Profile::KEYPAD_INPUT_HALFWIDTH ||
                                               mode == Profile::KEYPAD_INPUT_FULLWIDTH;
                    const gboolean unmodifiedExpected =
                        phase != Phase::Idle || (profileLoaded && capturingMode) ? TRUE : FALSE;
                    assert(HazkeyFrontend::decideConsumeKey(keyval, 0, in) == unmodifiedExpected);
                    assert(HazkeyFrontend::decideConsumeKey(keyval, IBUS_MOD2_MASK, in) ==
                           unmodifiedExpected);
                    assert(HazkeyFrontend::decideConsumeKey(keyval, IBUS_LOCK_MASK, in) ==
                           unmodifiedExpected);
                    for (const guint modifier : {IBUS_CONTROL_MASK, IBUS_MOD1_MASK, IBUS_SUPER_MASK}) {
                        assert(HazkeyFrontend::decideConsumeKey(keyval, modifier, in) ==
                               (profileLoaded ? FALSE : TRUE));
                    }
                    assert(HazkeyFrontend::decideConsumeKey(keyval, IBUS_SHIFT_MASK, in) == FALSE);
                    assert(HazkeyFrontend::decideConsumeKey(keyval, IBUS_MOD5_MASK, in) == FALSE);
                    // 解放は常に消費しない
                    assert(HazkeyFrontend::decideConsumeKey(keyval, IBUS_RELEASE_MASK, in) == FALSE);
                }
            }
        }
    }
    // テンキーの文字キーでないキー (NumLock OFFのKP_End、KP_Enter) は本機能の対象外で、未入力時は従来どおり渡す
    for (const auto mode : modes) {
        HazkeyFrontend::DecisionInput in;
        in.profileLoaded = true;
        in.keypadInputMode = mode;
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_End, 0, in) == FALSE);
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_Enter, 0, in) == FALSE);
        in.composing = true;
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_Enter, 0, in) == TRUE);
        in.listFocused = true;
        assert(HazkeyFrontend::decideConsumeKey(IBUS_KEY_KP_Enter, 0, in) == TRUE);
    }
    // 修飾なし・修飾付きの判定はcandidateDigitIndex()と同じ規則に従う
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
    std::cout << "[PASS] keypad consume decision\n";
}

/**
 * @brief 素通しのテンキーの文字キーが、周辺テキスト待ちの対象から外れることを検証する
 *
 * - 読込済みで素通しなら依頼せず、ワーカーも保留しない (組成を開始しないため)
 * - 半角・全角は通常の入力と同じく依頼・保留する
 * - 未読込の間は入力方法が不明なため依頼し、ワーカーが読込後の設定で決める
 * - [Shift] / [Ctrl]付きは全モードでアプリケーションへ渡すため、依頼・保留しない
 */
void testKeypadSurroundingGateConditions() {
    using hazkey::config::Profile;
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, 0, false, false, true, true,
                                                       Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, IBUS_MOD2_MASK, false, false, true,
                                                       true, Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, 0, false, false, true, true,
                                                      Profile::KEYPAD_INPUT_HALFWIDTH));
    assert(HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_Add, 0, false, false, true, true,
                                                      Profile::KEYPAD_INPUT_FULLWIDTH));
    assert(HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, 0, false, false, false, false,
                                                      Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, IBUS_CONTROL_MASK, false, false,
                                                       true, true, Profile::KEYPAD_INPUT_HALFWIDTH));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, IBUS_SHIFT_MASK, false, false,
                                                       true, true, Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(!HazkeyFrontend::isSurroundingGateCandidate(IBUS_KEY_KP_1, IBUS_SHIFT_MASK, false, false,
                                                       true, true, Profile::KEYPAD_INPUT_HALFWIDTH));

    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_1, true, true, false, false, 0,
                                              Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_Divide, true, true, false, false,
                                              IBUS_MOD2_MASK, Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_1, true, true, false, false, 0,
                                              Profile::KEYPAD_INPUT_MODE_UNSPECIFIED));
    assert(HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_1, true, true, false, false, 0,
                                             Profile::KEYPAD_INPUT_HALFWIDTH));
    assert(HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_1, true, true, false, false, 0,
                                             Profile::KEYPAD_INPUT_FULLWIDTH));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_1, true, true, false, false, IBUS_SHIFT_MASK,
                                              Profile::KEYPAD_INPUT_PASSTHROUGH));
    assert(!HazkeyState::shouldGateFirstInput(IBUS_KEY_KP_1, true, true, false, false, IBUS_SHIFT_MASK,
                                              Profile::KEYPAD_INPUT_HALFWIDTH));
    std::cout << "[PASS] keypad surrounding gate conditions\n";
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
          Capture{Profile::KEYPAD_INPUT_HALFWIDTH, IBUS_KEY_KP_Subtract, "-"},
          Capture{Profile::KEYPAD_INPUT_FULLWIDTH, IBUS_KEY_KP_1, "１"},
          Capture{Profile::KEYPAD_INPUT_FULLWIDTH, IBUS_KEY_KP_Decimal, "．"},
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
    // 素通し (明示とフィールドが無い場合): 未入力時は処理せず、組成中・候補の選択中は文字を組成へ入れずに確定する
    for (const auto mode : {std::optional<Profile::KeypadInputMode>(Profile::KEYPAD_INPUT_PASSTHROUGH),
                            std::optional<Profile::KeypadInputMode>()}) {
        run(mode, false,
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
        run(mode, true,
            [&](SurroundingFakeServer& server, const auto& press, const auto& type) {
                type(IBUS_KEY_a);
                type(IBUS_KEY_Tab);
                const int inputCount = server.inputChars();
                assert(press(IBUS_KEY_KP_Decimal, 0) == TRUE);
                assert(server.inputChars() == inputCount);
                assert(server.romaji().empty());
                assert(press(IBUS_KEY_KP_Decimal, 0) == FALSE);
            });
    }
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
            // [i]は間引きタイマ経由になり得るため、新たなPreeditとLookup/HideLookupの2件到着を待ってから境界を確定する
            assert(pumpMainLoopUntil(
                [&] { return recorder.uiSignals().size() >= beforeI + 2; },
                std::chrono::milliseconds(5000)));
            syncBarrier();
            return signalsSince(beforeI);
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

        // 1. ライブ変換ONは表示中の表記の末尾へカーソルを置く
        expectEndOrder(typeAi(), "愛", /*expectLookupVisible=*/false);

        // 2. ライブ変換OFFはひらがな全体の末尾へカーソルを置く
        server.setAutoConvertMode(
            hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED);
        reloadProfile();
        expectEndOrder(typeAi(), "あい", /*expectLookupVisible=*/false);

        // 3. 絵文字・ZWJはUTF-8バイト数ではなく符号点数で数える
        server.setAutoConvertMode(
            hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS);
        const std::string emojiText = "あ😀い";
        server.setCandidates({{emojiText, ""}});
        server.setLiveTextOverride(emojiText);
        reloadProfile();
        const auto emojiSlice = typeAi();
        expectEndOrder(emojiSlice, emojiText, /*expectLookupVisible=*/true);
        assert(emojiSlice[0].preedit.cursorPos == 3);
        assert(emojiText.size() != 3);

        const std::string zwjText = "あ👩‍💻";
        server.setCandidates({{zwjText, ""}});
        server.setLiveTextOverride(zwjText);
        reloadProfile();
        const auto zwjSlice = typeAi();
        expectEndOrder(zwjSlice, zwjText, /*expectLookupVisible=*/true);
        assert(zwjSlice[0].preedit.cursorPos == 4);
        assert(zwjText.size() != 4);

        // 4. 途中キャレットは組成全体を下線表示し、末尾復帰で表示中の表記へ戻る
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
            // 時計を固定しているため[i]のリフレッシュは即時実行もタイマ発火もせず保留のまま残る
            assert(server.suggestCandidateRequests() == suggestBeforeTab);
            assert(signalsSince(iStart).empty());

            const size_t tabStart = recorder.uiSignals().size();
            pressKey(IBUS_KEY_Tab, 23);
            assert(server.suggestCandidateRequests() == suggestBeforeTab + 1);
            expectSingleSelection(tabStart, "愛", 1);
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
 * @brief 確定取消ホットキーの同期消費判定を検証する
 *
 * 取消窓保持中のアイドル時だけ投機的に消費し、窓なし・組成中・無効化時は消費しないことを確認する
 */
void testUndoCommitConsumeDecision() {
    HazkeyFrontend::DecisionInput in;
    in.profileLoaded = true;
    in.undoCommit = HazkeyState::parseHotkey("", "Control+Alt+U");

    // 取消窓が無ければアイドル時でも消費しない
    in.hasPendingUndo = false;
    assert(HazkeyFrontend::decideConsumeKey(
               IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, in) == FALSE);

    // 取消窓保持中のアイドル時は投機的に消費する
    in.hasPendingUndo = true;
    assert(HazkeyFrontend::decideConsumeKey(
               IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, in) == TRUE);

    // 組成中や候補フォーカス中は確定取消ホットキーとして消費しない
    in.composing = true;
    assert(HazkeyFrontend::decideConsumeKey(
               IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, in) == FALSE);
    in.composing = false;
    in.listFocused = true;
    assert(HazkeyFrontend::decideConsumeKey(
               IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, in) == FALSE);
    in.listFocused = false;

    // 空設定 (無効化) では取消窓があっても消費しない
    in.undoCommit = HazkeyState::HotkeySpec{};
    assert(HazkeyFrontend::decideConsumeKey(
               IBUS_KEY_u, IBUS_CONTROL_MASK | IBUS_MOD1_MASK, in) == FALSE);
    std::cout << "undo commit consume decision: OK\n";
}

/**
 * @brief 実IBusEngineとpeer D-Bus接続でIBus確定取消の配線・非同期ゲート・競合保護・拒否/通信断を検証する
 *
 * 以下の系統を検証する
 * 1. 全確定→確定後周辺テキスト一致→[Ctrl]+[Alt]+[U]でDeleteSurroundingTextと復元、リピート/解放抑止 (Escape後も維持)
 * 2. 確定直後に確定後周辺テキストが未着でもゲートで待機し、遅延到着後にUndoと後続打鍵を順序どおり処理する
 * 3. 別位置・非BMP・タイムアウト未着では削除せず転送して取消窓を失効させる
 * 4. 候補選択時のstale拒否ではCommitTextせず再描画し、応答喪失では選択候補B+残り読みを1回だけ送出し再送しない
 * 5. focusOutとパスワード欄切替がそれぞれ独立した有効な取消窓を破棄し、通常欄復帰でも復活しないこと
 * 6. マウス移動で元位置へ戻しても取消窓が失効していること
 * 7. Undo RPC待機中またはメインループ適用直前のカーソル移動・focusOutで削除・復元表示・再確定せずサーバ組成を破棄すること
 * 8. ゲート待機中に届いたUndoキーのリピートがUndo成功時に抑止され漏れないこと
 * 9. 右文脈ON＋無修飾の独自Undoキーでワーカー判定に従いUndoまたは通常入力となり、通常入力のリピートを落とさないこと
 */
void testUndoCommitUiAndAsyncGateWiring() {
    char rootTemplate[] = "/tmp/hazkey-ibus-undo-ui-XXXXXX";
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
    struct MainLoopHold {
        std::mutex mutex;
        bool hold = false;
        std::vector<std::function<void()>> held;
    };
    auto mainLoopHold = std::make_shared<MainLoopHold>();
    auto scheduleOnIdle = [](std::function<void()> task) {
        auto* heap = new std::function<void()>(std::move(task));
        g_idle_add(
            [](gpointer data) -> gboolean {
                auto* fn = static_cast<std::function<void()>*>(data);
                (*fn)();
                delete fn;
                return G_SOURCE_REMOVE;
            },
            heap);
    };
    hazkey::frontend::setMainLoopPoster(
        [mainLoopHold, scheduleOnIdle](std::function<void()> task) {
            {
                std::lock_guard<std::mutex> lock(mainLoopHold->mutex);
                if (mainLoopHold->hold) {
                    mainLoopHold->held.push_back(std::move(task));
                    return;
                }
            }
            scheduleOnIdle(std::move(task));
        });

    {
        SurroundingFakeServer server(socketPath);
        server.setRightContext(false);
        auto frontend = std::make_shared<HazkeyFrontend>(engine);
        guint nextBarrier = 1;
        const auto syncBarrier = [&] {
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
        };
        const auto sendSurrounding = [&](const std::string& text, guint cursor,
                                         guint anchor) {
            IBusText* t = ibus_text_new_from_string(text.c_str());
            g_object_ref_sink(t);
            frontend->setSurroundingText(t, cursor, anchor);
            g_object_unref(t);
        };
        const auto pressAndRelease = [&](guint keyval, guint keycode,
                                         guint state = 0) {
            const gboolean consumed =
                frontend->processKeyEvent(keyval, keycode, state);
            syncBarrier();
            frontend->processKeyEvent(keyval, keycode,
                                      state | IBUS_RELEASE_MASK);
            syncBarrier();
            return consumed;
        };

        frontend->setCapabilities(IBUS_CAP_PREEDIT_TEXT | IBUS_CAP_AUXILIARY_TEXT |
                                  IBUS_CAP_LOOKUP_TABLE | IBUS_CAP_FOCUS |
                                  IBUS_CAP_PROPERTY | IBUS_CAP_SURROUNDING_TEXT);
        frontend->focusIn();
        syncBarrier();

        // 1. 全確定→純修飾キー維持→確定後周辺テキスト一致→[Ctrl]+[Alt]+[U]で削除・復元・Escape後も解放抑止
        sendSurrounding("前", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        assert(recorder.commitTexts().size() == 1);
        assert(recorder.commitTexts().back() == "愛");

        // [Control_L]・[Alt_L]単独押下では取消窓を消さない
        assert(frontend->processKeyEvent(IBUS_KEY_Control_L, 37, 0) == FALSE);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_Alt_L, 64, IBUS_CONTROL_MASK) == FALSE);
        syncBarrier();
        sendSurrounding("前愛", 2, 2);
        syncBarrier();

        // [Ctrl]+[Alt]+[U] 押下で即Undo成立
        const guint undoMods = IBUS_CONTROL_MASK | IBUS_MOD1_MASK;
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 1);
        assert(recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
        assert(recorder.events().empty());
        assert(server.romaji() == "ai");
        // 押下中のリピートと、[Escape]を挟んだ後の解放もアプリへ漏れない
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        pressAndRelease(IBUS_KEY_Escape, 9);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        assert(recorder.events().empty());

        // 2. 非同期周辺テキスト待ちゲート: 確定直後に確定前周辺テキストのまま[Ctrl]+[Alt]+[U]を押し、
        //    待機中に後続キー[u]を打鍵してから遅延到着した確定後周辺テキストでUndoと後続打鍵が順に処理される
        sendSurrounding("文", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        assert(recorder.commitTexts().back() == "愛");
        // 確定後通知はまだ未着 ("文", 1, 1 のまま) で [Ctrl]+[Alt]+[U]
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        // 待機中に後続キー[u]を押下・解放 (ゲートキューに保持される)
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
        // 確定後の周辺テキストが遅延到着 → Undo後に後続[u]が"ai"へ繋がり"aiu"になる
        sendSurrounding("文愛", 2, 2);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 2);
        assert(recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
        assert(server.romaji() == "aiu");
        assert(recorder.events().empty());
        pressAndRelease(IBUS_KEY_Escape, 9);

        // 3. 確実な別位置・タイムアウト未着・非BMP絵文字では削除せず転送して窓を失効させる
        sendSurrounding("文", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        sendSurrounding("文愛", 0, 0);  // カーソルが別位置 → setSurroundingTextの時点で取消窓が失効する
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == FALSE);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == FALSE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 2);  // 増えない
        assert(recorder.events().empty());
        // 窓が失効しているため、元の正しい位置へ戻ってもUndoは発動しない
        sendSurrounding("文愛", 2, 2);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == FALSE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 2);

        // バリア中に別位置の周辺テキスト通知と同時にUndoキーが押された場合は投機消費後にForwardKeyEventで転送する
        sendSurrounding("文", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        sendSurrounding("文愛", 0, 0);  // syncBarrier前なのでpendingOps_ > 0 (バリア)
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == FALSE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 2);
        assert(recorder.events().size() == 1);
        assert(recorder.events()[0].keyval == IBUS_KEY_u);
        assert((recorder.events()[0].state & IBUS_RELEASE_MASK) == 0);

        // タイムアウト未着: 確定後通知が届かないまま50ms経過したら削除せず押下・解放を転送して窓を失効させる
        sendSurrounding("遅", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        const size_t eventsBeforeTimeout = recorder.events().size();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        // ゲート待機中に解放も届く → タイムアウト後に押下・解放が順序どおりForwardKeyEventで転送される
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->surroundingGatePhaseForTest() ==
                           HazkeyFrontend::SurroundingGateMachine::Phase::Idle &&
                       frontend->pendingOpsForTest() == 0;
            },
            std::chrono::milliseconds(5000)));
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 2);
        assert(recorder.events().size() == eventsBeforeTimeout + 2);
        assert((recorder.events()[eventsBeforeTimeout].state &
                IBUS_RELEASE_MASK) == 0);
        assert((recorder.events()[eventsBeforeTimeout + 1].state &
                IBUS_RELEASE_MASK) != 0);

        // 非BMP絵文字を含む周辺テキストでは窓を作らず削除しない
        sendSurrounding("😀", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        sendSurrounding("😀愛", 2, 2);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == FALSE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == 2);

        // 4. 確定RPCの拒否・応答喪失・確定文字列が空の応答では、見えている文字列を1回だけ送出し、確定RPCを再送しない
        // 確定文字列が空の応答は、同じバージョン番号のまま常駐した古いレイアウトのサーバの応答を新しいクライアントが読んだ形である
        const auto expectSingleFallbackCommit =
            [&](const std::function<void()>& injectFailure,
                const std::function<void()>& commitKeys,
                const std::string& expected) {
                const size_t commitsBefore = recorder.commitTexts().size();
                const int requestsBefore = server.commitCompositionRequests();
                injectFailure();
                commitKeys();
                assert(recorder.commitTexts().size() == commitsBefore + 1);
                assert(recorder.commitTexts().back() == expected);
                assert(server.commitCompositionRequests() == requestsBefore + 1);
            };
        sendSurrounding("", 0, 0);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        expectSingleFallbackCommit(
            [&] { server.setEmptyEchoNextCommit(true); },
            [&] { pressAndRelease(IBUS_KEY_Return, 36); }, "愛");

        server.setCandidates({{"候補A", "のこり"}, {"候補B", "のこり"}});
        server.setSelectableCandidates(true);
        const auto selectSecondCandidate = [&] {
            pressAndRelease(IBUS_KEY_a, 38);
            pressAndRelease(IBUS_KEY_Tab, 23);
            pressAndRelease(IBUS_KEY_2, 11);
        };
        expectSingleFallbackCommit([&] { server.setRejectNextCommit(true); },
                                   selectSecondCandidate, "候補Bのこり");
        expectSingleFallbackCommit(
            [&] { server.setDropNextCommitResponse(true); },
            selectSecondCandidate, "候補Bのこり");
        expectSingleFallbackCommit(
            [&] { server.setEmptyEchoNextCommit(true); },
            selectSecondCandidate, "候補Bのこり");

        // 5. focusOut / パスワード欄切替はそれぞれ独立した有効な取消窓を破棄する
        server.setCandidates({});
        server.setSelectableCandidates(false);
        const auto commitWithValidWindow = [&](const std::string& prefix) {
            sendSurrounding(prefix, 1, 1);
            syncBarrier();
            pressAndRelease(IBUS_KEY_a, 38);
            pressAndRelease(IBUS_KEY_i, 31);
            pressAndRelease(IBUS_KEY_Return, 36);
            sendSurrounding(prefix + "愛", 2, 2);
            syncBarrier();
        };

        // 5a. focusOutで取消窓が破棄される
        commitWithValidWindow("末");
        frontend->focusOut();
        syncBarrier();
        frontend->focusIn();
        syncBarrier();
        sendSurrounding("末愛", 2, 2);
        syncBarrier();
        assert(pressAndRelease(IBUS_KEY_u, 30, undoMods) == FALSE);
        assert(recorder.deleteSurroundings().size() == 2);

        // 5b. 独立した有効な取消窓からパスワード欄へ切り替えると破棄され、通常欄へ戻っても復活しない
        commitWithValidWindow("秘");
        frontend->setContentType(IBUS_INPUT_PURPOSE_PASSWORD, 0);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == FALSE);
        assert(recorder.deleteSurroundings().size() == 2);
        frontend->setContentType(IBUS_INPUT_PURPOSE_FREE_FORM, 0);
        syncBarrier();
        sendSurrounding("秘愛", 2, 2);
        syncBarrier();
        assert(pressAndRelease(IBUS_KEY_u, 30, undoMods) == FALSE);
        assert(recorder.deleteSurroundings().size() == 2);

        // 6. マウスによるカーソル移動で元位置へ戻しても取消窓は既に失効している
        commitWithValidWindow("移");
        sendSurrounding("移愛", 0, 0);
        syncBarrier();
        sendSurrounding("移愛", 2, 2);
        syncBarrier();
        assert(pressAndRelease(IBUS_KEY_u, 30, undoMods) == FALSE);
        assert(recorder.deleteSurroundings().size() == 2);

        // 7a. Undo RPC応答待ち中のカーソル移動 (別位置のまま / 同期なしで元位置へ復帰) と同フォーカス中止時の解放抑止
        const auto runUndoRpcMoveRace = [&](const std::string& prefix,
                                            bool moveBack) {
            commitWithValidWindow(prefix);
            const size_t deletesBefore = recorder.deleteSurroundings().size();
            const size_t commitsBefore = recorder.commitTexts().size();
            const size_t uiBefore = recorder.uiSignals().size();
            const size_t eventsBefore = recorder.events().size();
            server.blockNextUndo();
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
            assert(server.waitForBlockedUndo(std::chrono::milliseconds(5000)));
            sendSurrounding(prefix + "愛", 0, 0);
            if (moveBack) {
                sendSurrounding(prefix + "愛", 2, 2);
            }
            server.releaseBlockedUndo();
            syncBarrier();
            // 同じ入力欄での押下中止では解放も抑止し、アプリへ漏らさない
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                             undoMods | IBUS_RELEASE_MASK) == TRUE);
            syncBarrier();
            assert(recorder.deleteSurroundings().size() == deletesBefore);
            assert(recorder.commitTexts().size() == commitsBefore);
            assert(recorder.uiSignals().size() == uiBefore);
            assert(recorder.events().size() == eventsBefore);
            assert(server.romaji().empty());
            frontend->focusOut();
            syncBarrier();
            assert(recorder.commitTexts().size() == commitsBefore);
            frontend->focusIn();
            syncBarrier();
        };
        runUndoRpcMoveRace("競", /*moveBack=*/false);
        runUndoRpcMoveRace("戻", /*moveBack=*/true);

        // 7b. Undo RPC応答待ち中のfocusOutは削除・復元表示・再確定・転送せずサーバ組成を破棄する
        commitWithValidWindow("離");
        const size_t deletesBeforeFocusRace = recorder.deleteSurroundings().size();
        const size_t commitsBeforeFocusRace = recorder.commitTexts().size();
        const size_t uiBeforeFocusRace = recorder.uiSignals().size();
        const size_t eventsBeforeFocusRace = recorder.events().size();
        server.blockNextUndo();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(server.waitForBlockedUndo(std::chrono::milliseconds(5000)));
        frontend->focusOut();
        server.releaseBlockedUndo();
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforeFocusRace);
        assert(recorder.commitTexts().size() == commitsBeforeFocusRace);
        assert(recorder.events().size() == eventsBeforeFocusRace);
        const auto focusRaceUi = recorder.uiSignals();
        for (size_t i = uiBeforeFocusRace; i < focusRaceUi.size(); ++i) {
            assert(focusRaceUi[i].kind == EngineSignalRecorder::UiKind::HideLookup ||
                   focusRaceUi[i].kind == EngineSignalRecorder::UiKind::HidePreedit);
        }
        assert(server.romaji().empty());
        frontend->focusIn();
        syncBarrier();

        // 7c. メインループidle適用直前のカーソル移動 (別位置のまま / 同期なしで元位置へ復帰)
        const auto runUndoIdleMoveRace = [&](const std::string& prefix,
                                             bool moveBack) {
            commitWithValidWindow(prefix);
            const size_t deletesBefore = recorder.deleteSurroundings().size();
            const size_t commitsBefore = recorder.commitTexts().size();
            const size_t uiBefore = recorder.uiSignals().size();
            const size_t eventsBefore = recorder.events().size();
            {
                std::lock_guard<std::mutex> lock(mainLoopHold->mutex);
                mainLoopHold->hold = true;
                mainLoopHold->held.clear();
            }
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
            assert(pumpMainLoopUntil(
                [&] {
                    std::lock_guard<std::mutex> lock(mainLoopHold->mutex);
                    return mainLoopHold->held.size() >= 2;
                },
                std::chrono::milliseconds(5000)));
            sendSurrounding(prefix + "愛", 0, 0);
            if (moveBack) {
                sendSurrounding(prefix + "愛", 2, 2);
            }
            std::vector<std::function<void()>> heldTasks;
            {
                std::lock_guard<std::mutex> lock(mainLoopHold->mutex);
                mainLoopHold->hold = false;
                heldTasks.swap(mainLoopHold->held);
            }
            for (auto& task : heldTasks) {
                scheduleOnIdle(std::move(task));
            }
            syncBarrier();
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                             undoMods | IBUS_RELEASE_MASK) == TRUE);
            syncBarrier();
            assert(recorder.deleteSurroundings().size() == deletesBefore);
            assert(recorder.commitTexts().size() == commitsBefore);
            assert(recorder.uiSignals().size() == uiBefore);
            assert(recorder.events().size() == eventsBefore);
            assert(server.romaji().empty());
            frontend->focusOut();
            syncBarrier();
            assert(recorder.commitTexts().size() == commitsBefore);
            frontend->focusIn();
            syncBarrier();
        };
        runUndoIdleMoveRace("遅", /*moveBack=*/false);
        runUndoIdleMoveRace("復", /*moveBack=*/true);

        // 7d. Undo受付後・RPC開始前にfocusInまたはカーソル往復が入った場合はUndo RPC・削除・復元表示・転送を一切行わない
        //     移動なしの対照ケースではUndoが成立する
        const auto commitWithConfigReload = [&](const std::string& prefix,
                                                uint64_t rev) {
            sendSurrounding(prefix, 1, 1);
            syncBarrier();
            pressAndRelease(IBUS_KEY_a, 38);
            pressAndRelease(IBUS_KEY_i, 31);
            server.setRevision(rev);  // 次応答で設定再読込を発生させ、Undo開始前のワーカーを止める
            pressAndRelease(IBUS_KEY_Return, 36);
            sendSurrounding(prefix + "愛", 2, 2);
            syncBarrier();
        };
        commitWithConfigReload("境", 100);
        const int undoReqsBeforeBoundary = server.undoLastCommitRequests();
        const size_t deletesBeforeBoundary = recorder.deleteSurroundings().size();
        const size_t uiBeforeBoundary = recorder.uiSignals().size();
        const size_t eventsBeforeBoundary = recorder.events().size();
        server.blockNextConfig();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(server.waitForBlockedContext(std::chrono::milliseconds(5000)));
        frontend->focusIn();
        server.releaseBlockedContext();
        syncBarrier();
        assert(server.undoLastCommitRequests() == undoReqsBeforeBoundary);
        assert(recorder.deleteSurroundings().size() == deletesBeforeBoundary);
        assert(recorder.events().size() == eventsBeforeBoundary);
        const auto boundaryUi = recorder.uiSignals();
        for (size_t i = uiBeforeBoundary; i < boundaryUi.size(); ++i) {
            assert(boundaryUi[i].kind == EngineSignalRecorder::UiKind::HideLookup ||
                   boundaryUi[i].kind == EngineSignalRecorder::UiKind::HidePreedit);
        }

        // 7e. RPC開始前のカーソル往復 (A→B→A) ではUndo RPC・削除・復元表示・転送ゼロ、移動なしなら成立
        commitWithConfigReload("往", 101);
        const int undoReqsBeforePreRpcMove = server.undoLastCommitRequests();
        const size_t deletesBeforePreRpcMove = recorder.deleteSurroundings().size();
        const size_t uiBeforePreRpcMove = recorder.uiSignals().size();
        const size_t eventsBeforePreRpcMove = recorder.events().size();
        server.blockNextConfig();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(server.waitForBlockedContext(std::chrono::milliseconds(5000)));
        sendSurrounding("往愛", 0, 0);
        sendSurrounding("往愛", 2, 2);
        server.releaseBlockedContext();
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        assert(server.undoLastCommitRequests() == undoReqsBeforePreRpcMove);
        assert(recorder.deleteSurroundings().size() == deletesBeforePreRpcMove);
        assert(recorder.uiSignals().size() == uiBeforePreRpcMove);
        assert(recorder.events().size() == eventsBeforePreRpcMove);

        // 対照: 同じblockNextConfig経路で移動なしならUndoが成立する
        commitWithConfigReload("無", 102);
        const size_t deletesBeforePreRpcControl = recorder.deleteSurroundings().size();
        server.blockNextConfig();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(server.waitForBlockedContext(std::chrono::milliseconds(5000)));
        server.releaseBlockedContext();
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforePreRpcControl + 1);
        assert(server.romaji() == "ai");
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        pressAndRelease(IBUS_KEY_Escape, 9);

        // 7f. 設定変更直後の新しいUndoキー ([Ctrl]+[Alt]+[J]) は素通しと削除が両立しない (投機消費してUndoする)
        sendSurrounding("変", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        server.setUndoCommitHotkey(std::string("Control+Alt+J"));  // revisionも進む
        pressAndRelease(IBUS_KEY_Return, 36);
        sendSurrounding("変愛", 2, 2);
        syncBarrier();
        const size_t deletesBeforeRebind = recorder.deleteSurroundings().size();
        const size_t eventsBeforeRebind = recorder.events().size();
        assert(frontend->processKeyEvent(IBUS_KEY_j, 44, undoMods) == TRUE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforeRebind + 1);
        assert(server.romaji() == "ai");
        assert(frontend->processKeyEvent(IBUS_KEY_j, 44,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        assert(recorder.events().size() == eventsBeforeRebind);
        pressAndRelease(IBUS_KEY_Escape, 9);
        // 確定後に設定が変わって同期判定がFALSEで素通ししたキーでは、ワーカーもUndoを実行しない
        commitWithValidWindow("素");
        server.setUndoCommitHotkey(std::string("Control+Alt+K"));
        const size_t deletesBeforePassthrough = recorder.deleteSurroundings().size();
        assert(frontend->processKeyEvent(IBUS_KEY_k, 45, undoMods) == FALSE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforePassthrough);

        // 確定応答の完了通知より前 (pendingOps_>0・旧ホットキーのまま) に新Undoキーとリピート・解放が届いた場合:
        // 未着ならUndoCommit待機へ入り、一致済みなら1回だけ削除してリピート・解放を転送しない
        struct ScopedGateTimeout {
            explicit ScopedGateTimeout(guint ms) {
                HazkeyFrontend::setSurroundingGateTimeoutMsForTest(ms);
            }
            ~ScopedGateTimeout() {
                HazkeyFrontend::setSurroundingGateTimeoutMsForTest(0);
            }
        };
        const auto runBlockedCommitRebind = [&](const std::string& prefix,
                                                bool preSendPostCommit) {
            ScopedGateTimeout longTimeout(5000);
            server.setUndoCommitHotkey(std::string("Control+Alt+U"));
            frontend->focusOut();
            syncBarrier();
            frontend->focusIn();
            syncBarrier();
            sendSurrounding(prefix, 1, 1);
            syncBarrier();
            pressAndRelease(IBUS_KEY_a, 38);
            pressAndRelease(IBUS_KEY_i, 31);
            server.setUndoCommitHotkey(std::string("Control+Alt+J"));
            server.blockNextCommit();
            const size_t deletesBefore = recorder.deleteSurroundings().size();
            const size_t eventsBefore = recorder.events().size();
            assert(frontend->processKeyEvent(IBUS_KEY_Return, 36, 0) == TRUE);
            assert(server.waitForBlockedContext(std::chrono::milliseconds(5000)));
            assert(frontend->processKeyEvent(IBUS_KEY_Return, 36,
                                             IBUS_RELEASE_MASK) == TRUE);
            if (preSendPostCommit) {
                sendSurrounding(prefix + "愛", 2, 2);
            }
            // 確定完了通知がメインループへ戻る前に新ホットキー[Ctrl]+[Alt]+[J]とリピート・解放を投入する
            assert(frontend->processKeyEvent(IBUS_KEY_j, 44, undoMods) == TRUE);
            assert(frontend->processKeyEvent(IBUS_KEY_j, 44, undoMods) == TRUE);
            assert(frontend->processKeyEvent(IBUS_KEY_j, 44,
                                             undoMods | IBUS_RELEASE_MASK) == TRUE);
            server.releaseBlockedContext();
            if (!preSendPostCommit) {
                assert(pumpMainLoopUntil(
                    [&] {
                        return frontend->surroundingGatePhaseForTest() ==
                               HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
                    },
                    std::chrono::milliseconds(5000)));
                sendSurrounding(prefix + "愛", 2, 2);
            }
            syncBarrier();
            assert(recorder.deleteSurroundings().size() == deletesBefore + 1);
            assert(server.romaji() == "ai");
            assert(recorder.events().size() == eventsBefore);
            pressAndRelease(IBUS_KEY_Escape, 9);
        };
        runBlockedCommitRebind("切", /*preSendPostCommit=*/false);
        runBlockedCommitRebind("即", /*preSendPostCommit=*/true);

        // 元の既定ホットキーへ戻す
        server.setUndoCommitHotkey(std::string("Control+Alt+U"));
        frontend->focusOut();
        syncBarrier();
        frontend->focusIn();
        syncBarrier();

        // 8. ゲート待機中のUndoリピート抑止と、確定前通知の再送で待機を継続すること (制御可能な期限で検証)
        {
            ScopedGateTimeout longTimeout(5000);

            sendSurrounding("重", 1, 1);
            syncBarrier();
            pressAndRelease(IBUS_KEY_a, 38);
            pressAndRelease(IBUS_KEY_i, 31);
            pressAndRelease(IBUS_KEY_Return, 36);
            const size_t eventsBeforeGatedRepeat = recorder.events().size();
            const size_t deletesBeforeGatedRepeat = recorder.deleteSurroundings().size();
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
            assert(pumpMainLoopUntil(
                [&] {
                    return frontend->surroundingGatePhaseForTest() ==
                           HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
                },
                std::chrono::milliseconds(5000)));
            // 確定前通知の再送が届いても待機を継続する
            sendSurrounding("重", 1, 1);
            while (g_main_context_iteration(nullptr, FALSE)) {
            }
            assert(frontend->surroundingGatePhaseForTest() ==
                   HazkeyFrontend::SurroundingGateMachine::Phase::Waiting);
            // 確定後周辺テキストが到着する前にリピート押下が届く
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
            sendSurrounding("重愛", 2, 2);
            syncBarrier();
            assert(recorder.deleteSurroundings().size() == deletesBeforeGatedRepeat + 1);
            assert(server.romaji() == "ai");
            // 成功後にさらに届くリピートと解放も抑止される
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
            assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                             undoMods | IBUS_RELEASE_MASK) == TRUE);
            syncBarrier();
            assert(recorder.events().size() == eventsBeforeGatedRepeat);
            pressAndRelease(IBUS_KEY_Escape, 9);
        }

        // 10. 最初のChecking中にEnter→Undo→リピート→解放を投入してもUndo待機と抑止が機能する
        frontend->focusOut();
        syncBarrier();
        const size_t deletesBeforeHeldUndo = recorder.deleteSurroundings().size();
        const size_t eventsBeforeHeldUndo = recorder.events().size();
        frontend->focusIn();  // syncBarrier前なのでprofileLoaded_==false
        sendSurrounding("組", 1, 1);
        assert(frontend->processKeyEvent(IBUS_KEY_a, 38, 0) == TRUE);
        assert(frontend->surroundingGatePhaseForTest() ==
               HazkeyFrontend::SurroundingGateMachine::Phase::Checking);
        assert(frontend->processKeyEvent(IBUS_KEY_a, 38, IBUS_RELEASE_MASK) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_i, 31, 0) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_i, 31, IBUS_RELEASE_MASK) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_Return, 36, 0) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_Return, 36, IBUS_RELEASE_MASK) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, undoMods) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30,
                                         undoMods | IBUS_RELEASE_MASK) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        sendSurrounding("組愛", 2, 2);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforeHeldUndo + 1);
        assert(server.romaji() == "ai");
        assert(recorder.events().size() == eventsBeforeHeldUndo);
        pressAndRelease(IBUS_KEY_Escape, 9);

        // 9. 右文脈ON + 無修飾の独自Undoキー("u"): 待機後はワーカー判定に従いUndoが走り、
        //    取消窓が無いバリア中の通常入力ではリピートを飲み込まない
        server.setRightContext(true);
        server.setUndoCommitHotkey(std::string("u"));
        frontend->focusOut();
        syncBarrier();
        frontend->focusIn();
        syncBarrier();
        sendSurrounding("右", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        const size_t deletesBeforeCustomUndo = recorder.deleteSurroundings().size();
        // 確定前通知のまま無修飾[u]を押下 → ワーカーがUndoCommit待機を返し、遅延到着後にUndoが走る
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        sendSurrounding("右愛", 2, 2);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforeCustomUndo + 1);
        assert(server.romaji() == "ai");
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        pressAndRelease(IBUS_KEY_Escape, 9);

        // 取消窓が無い状態でバリア中に無修飾[u]を通常入力＋リピートしても、リピートが飲み込まれず"uu"になる
        sendSurrounding("右", 1, 1);
        syncBarrier();
        frontend->setCursorLocation(10, 20, 1, 16);  // pendingOps_ > 0 でバリアを作る
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        assert(server.romaji() == "uu");
        pressAndRelease(IBUS_KEY_Escape, 9);

        // 右文脈ON・周辺テキスト未着・取消窓なしでは無修飾[u]がFirstInput待機になり通常入力される
        frontend->reset();
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        assert(pumpMainLoopUntil(
            [&] {
                return frontend->surroundingGatePhaseForTest() ==
                       HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
            },
            std::chrono::milliseconds(5000)));
        sendSurrounding("先", 1, 1);
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == FALSE);
        syncBarrier();
        assert(server.romaji() == "u");
        pressAndRelease(IBUS_KEY_Escape, 9);

        // 11. ibus-daemonは前回と同じ周辺テキストを再転送しないため、境界の後に値が届かなくても
        //     最後に届いた値の写しを基準に取消できる
        //     (a) 空の文書: 境界の後に何も届かず、右文脈の待機が期限切れになってから組成を始める
        const auto waitGateIdleAfterWaiting = [&] {
            assert(pumpMainLoopUntil(
                [&] {
                    return frontend->surroundingGatePhaseForTest() ==
                           HazkeyFrontend::SurroundingGateMachine::Phase::Waiting;
                },
                std::chrono::milliseconds(5000)));
            assert(pumpMainLoopUntil(
                [&] {
                    return frontend->surroundingGatePhaseForTest() ==
                           HazkeyFrontend::SurroundingGateMachine::Phase::Idle;
                },
                std::chrono::milliseconds(5000)));
            syncBarrier();
        };
        sendSurrounding("", 0, 0);
        syncBarrier();
        frontend->reset();
        syncBarrier();
        assert(frontend->processKeyEvent(IBUS_KEY_a, 38, 0) == TRUE);
        waitGateIdleAfterWaiting();
        frontend->processKeyEvent(IBUS_KEY_a, 38, IBUS_RELEASE_MASK);
        syncBarrier();
        pressAndRelease(IBUS_KEY_i, 31);
        pressAndRelease(IBUS_KEY_Return, 36);
        assert(recorder.commitTexts().back() == "愛");
        sendSurrounding("愛", 1, 1);
        syncBarrier();
        const size_t deletesBeforeMirrorUndo = recorder.deleteSurroundings().size();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforeMirrorUndo + 1);
        assert(recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
        assert(server.romaji() == "ai");
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        pressAndRelease(IBUS_KEY_Escape, 9);

        //     (b) Kate型: 組成中の通知にpreeditが混入し、確定直前の値が確定後の期待値と同じになる
        //         確定後はpreeditを除いた中間の値が届いてから、確定後の値が届く
        sendSurrounding("前", 1, 1);
        syncBarrier();
        pressAndRelease(IBUS_KEY_a, 38);
        pressAndRelease(IBUS_KEY_i, 31);
        sendSurrounding("前愛", 2, 2);
        syncBarrier();
        pressAndRelease(IBUS_KEY_Return, 36);
        assert(recorder.commitTexts().back() == "愛");
        sendSurrounding("前", 1, 1);
        syncBarrier();
        sendSurrounding("前愛", 2, 2);
        syncBarrier();
        const size_t deletesBeforeKateUndo = recorder.deleteSurroundings().size();
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, 0) == TRUE);
        syncBarrier();
        assert(recorder.deleteSurroundings().size() == deletesBeforeKateUndo + 1);
        assert(recorder.deleteSurroundings().back() == std::make_pair(-1, 1u));
        assert(server.romaji() == "ai");
        assert(frontend->processKeyEvent(IBUS_KEY_u, 30, IBUS_RELEASE_MASK) == TRUE);
        syncBarrier();
        pressAndRelease(IBUS_KEY_Escape, 9);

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
    std::cout << "undo commit UI and async gate wiring: OK\n";
}

}  // namespace

/**
 * @brief 全てのHazkeyState候補インデックステストを実行する
 *
 * 各テスト関数を順に呼び出し、全て通過すれば候補インデックス計算が正しいことを報告する
 *
 * @return 全テスト通過時は0
 */
int main() {
    testMultiPageResolution();
    testServerPageShapes();
    testInvalidInput();
    testLiveConvertModeTransition();
    testHotkeyParsingAndMatching();
    testAltDigitKeyPredicate();
    testCandidateDigitIndex();
    testDirectConversionShortcut();
    testAuxiliaryTextJoin();
    testZenzaiHintOverlay();
    testLiveConvertHintOverlay();
    testLoneShiftModifierState();
    testAltShiftSpaceOrTabPredicate();
    testSelectionLabels();
    testCandidatePageSizeMatchesSelectionLabels();
    testSecureInputContentType();
    testInvalidUtf8IsMadeValid();
    testCapabilityAvailability();
    testLookupPageArithmetic();
    testConsumeDecision();
    testKanaCycleConsumeDecision();
    testHomeEndConsumeDecision();
    testPauseModeRulesAreShared();
    testForwardedKeyPairing();
    testLookupDisplayText();
    testSurroundingGateConditions();
    testSurroundingGateMachine();
    testSurroundingTextWiring();
    testGatedFirstInputDiscardedAfterSecureRequest();
    testCompleteCandidateDoesNotCompleteAfterSecureRequest();
    testKanaCycleWiring();
    testCandidateDigitKeyActionWiring();
    testCandidateDigitMoveCursorUiWiring();
    testQueuedKeyAfterSecureRequestIsDiscarded();
    testFrontendForwardsReleaseOfFrameworkForwardedPress();
    testFrontendWorkerExceptionRecoversGate();
    testKeypadConsumeDecision();
    testKeypadSurroundingGateConditions();
    testKeypadInputWiring();
    testKeypadPassthroughCommitUiWiring();
    testPreeditCursorPositionUiWiring();
    testUndoCommitConsumeDecision();
    testUndoCommitUiAndAsyncGateWiring();
    std::cout << "\nAll HazkeyState candidate-index tests passed.\n";
    return 0;
}
