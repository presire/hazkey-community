/**
 * @file hazkey_state.cpp
 * @brief IBusフロントエンドの入力状態機械の実装
 *
 * 公開APIの仕様はヘッダ (hazkey_state.h) を参照のこと
 */
#include "hazkey_state.h"
#include <algorithm>
#include <functional>
#include <stdexcept>
#include <utility>
#include "candidate_annotation.h"
#include "composing_cursor_view.h"
#include "hazkey_frontend_hooks.h"
#include "hazkey_candidate_selection.h"
#include "hazkey_utf8.h"
#include "jis_kana_key.h"
#include "keypad_input.h"
#include "live_convert_mode.h"
#include "surrounding_text_snapshot.h"

// サポートするIBusの下限は、1.5.32 (Debian 13 Trixie / Fedora 44 / openSUSE Leap 16は、1.5.33 / 1.5.34を搭載)
// パネルがpreedit選択範囲を独自スタイルで描画できるIBUS_ATTR_TYPE_HINTマクロは1.5.33以降にしか存在しないため、使用可能な場合にのみ適用する
// 1.5.32では、hintの横で無条件に設定する素朴なIBUS_ATTR_TYPE_UNDERLINE属性により選択範囲は依然として可視である
#if IBUS_CHECK_VERSION(1, 5, 33)
#define HAZKEY_IBUS_HAS_ATTR_TYPE_HINT 1
#else
#define HAZKEY_IBUS_HAS_ATTR_TYPE_HINT 0
#endif

namespace hazkey::ibus {

namespace {

#ifdef HAZKEY_IBUS_TESTING
std::atomic<bool> throwNextProcessKeyEventForTest{false};     ///< 次回のキー処理で一度だけ例外を送出するか
std::atomic<bool> fixedCoalesceClockEnabledForTest{false};    ///< テスト用の固定時計を有効にするか
std::atomic<uint64_t> fixedCoalesceClockUsecForTest{0};       ///< テスト用に固定する単調時刻 (マイクロ秒)
#endif

/**
 * @brief 候補リフレッシュ間引き用の単調時刻を返す
 *
 * テストで固定時計が有効な間はその値を返し、実時間依存を排除する
 *
 * @return 単調時刻 (マイクロ秒)
 */
uint64_t coalesceMonotonicNowUsec() {
#ifdef HAZKEY_IBUS_TESTING
    if (fixedCoalesceClockEnabledForTest.load(std::memory_order_acquire)) {
        return fixedCoalesceClockUsecForTest.load(std::memory_order_acquire);
    }
#endif
    return static_cast<uint64_t>(g_get_monotonic_time());
}

/**
 * @brief プロセス共有のサーバ接続を取得する
 *
 * エンジン構築時にHazkeyState経由で呼ばれる
 * 構築時の接続ループをGLibメインループ上で回さないようautoConnectを無効化して作る
 *
 * @return 共有 HazkeyServerConnectorへの参照
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
HazkeyServerConnector& sharedServerConnector() {
    // autoConnect=false:
    // connectorに最初に触れるのはワーカースレッド上のため、構築時にブロックする接続ループをGLibメインループ上で回してはならない
    // (エンジン構築時に、HazkeyState経由で呼ばれる)
    static HazkeyServerConnector connector(/*autoConnect=*/false);
    return connector;
}

/**
 * @brief エンジン固有ドメインでメッセージを翻訳する
 *
 * 導入先は、<datadir>/locale/<lang>/LC_MESSAGES/ibus-hazkey.moである
 * IBusパネルはエンジンの <longname>/<description> に同じドメインを使用する
 *
 * @param messageId 翻訳対象のメッセージID
 * @return 翻訳後の文字列
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
const char* tr(const char* messageId) {
    return g_dgettext("ibus-hazkey-community", messageId);
}

/**
 * @brief ホットキー照合用にモディファイアマスクを正規化する
 *
 * IBusクライアント / ツールキットは[Super]を異なるマスクで報告する (X11は、概ねMod4で送る)
 * Mod4をIBUS_SUPER_MASKに畳み込むことにより、[Super]ホットキーがどちらの符号化にも一致するようにし、ロックキー (CapsLock / NumLock) は無視する
 *
 * @param state 正規化前のIBusモディファイア状態
 * @return 正規化後のモディファイアマスク
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
guint normalizeHotkeyModifiers(guint state) {
    guint modifiers =
        state & (IBUS_SHIFT_MASK | IBUS_CONTROL_MASK | IBUS_MOD1_MASK |
                 IBUS_MOD4_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK |
                 IBUS_META_MASK);
    if ((modifiers & IBUS_MOD4_MASK) != 0) {
        // Mod4を置換する (ORではない)
        // [Super]指定がMod4符号化イベントに一致し、逆方向も一致するようにするため
        modifiers &= ~IBUS_MOD4_MASK;
        modifiers |= IBUS_SUPER_MASK;
    }
    return modifiers;
}

/**
 * @brief ホットキー照合用にキーシンボルを正規化する
 *
 * hazkey-community-settingsはホットキーを大文字キー字を含むFcitx 5キー文字列で保存する (例: [Control] + [D])
 * IBusは、多くのクライアントで[Ctrl] + [文字]をシフトなしの小文字keyvalとして報告する
 *
 * 文字は大文字小文字を区別せず比較する
 *
 * @param keyval 正規化前のキーシンボル
 * @return 正規化後のキーシンボル
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
guint normalizeHotkeyKeyval(guint keyval) {
    if (keyval >= 'A' && keyval <= 'Z') {
        return keyval - 'A' + 'a';
    }
    return keyval;
}

/**
 * @brief [AltGr]相当のモディファイアが含まれているかを判定する
 *
 * Mod3 (Mode_switch) / Mod5 (ISO_Level3_Shift = AltGr) は、keysymグループ選択用で、厳密モディファイア述語がモデル化するFcitx KeyState集合の一部ではない
 * これらを除外することにより、 "厳密に Alt" / "厳密に Ctrl" の判定を正しく保つ
 *
 * 例: [AltGr] + [数字]を[Alt] + [数字]の候補選択と見なさず、[Ctrl] + [AltGr] + [U]を[Ctrl] + [U]直接変換と見なさない
 *
 * @param state 判定対象のIBusモディファイア状態
 * @return AltGr相当を含んでいればtrue
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
bool hasAltGrLikeModifier(guint state) {
    return (state & (IBUS_MOD3_MASK | IBUS_MOD5_MASK)) != 0;
}

/** @brief 補助テキスト枠に一時的トグルヒントを表示し続ける時間 (Fcitx 5の表示とibus-rimeの待機時間に合わせた1秒) */
constexpr uint64_t kTransientHintTimeoutUsec = 1'000'000;

/**
 * @brief ASCII英字だけを小文字化する
 *
 * @param value 変換対象の文字列
 * @return 英字を小文字化した文字列
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
std::string asciiLower(const std::string& value) {
    std::string lowered = value;
    for (char& c : lowered) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return lowered;
}

/**
 * @brief Qtキー表記のトークンをIBusキーシンボルへ解決する
 *
 * Qt QKeySequence::PortableText (hazkey-community-settingsの保存形式) は一部のキー表記がibus_keyval_from_name()受理のX11/IBus keysym名と異なる
 * 異なる表記のみ対応付けし、それ以外 (文字、数字、F1-F35、矢印) は直接検索する
 *
 * @param token ホットキー文字列のキー部分トークン
 * @return 解決したキーシンボル、不明な表記では0またはVoidSymbol
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
guint keyvalFromHotkeyToken(const std::string& token) {
    /** @brief Qt表記とIBus keysym名の対応表 (綴りが異なる表記のみ) */
    static const struct {
        const char* qt;      ///< Qt PortableTextの表記
        const char* keysym;  ///< X11 / IBus keysym名
    } kAliases[] = {
        {"Space", "space"},        {"Esc", "Escape"},
        {"Backspace", "BackSpace"}, {"Enter", "Return"},
        {"Ins", "Insert"},         {"Del", "Delete"},
        {"PgUp", "Page_Up"},       {"PgDown", "Page_Down"},
        {"CapsLock", "Caps_Lock"}, {"NumLock", "Num_Lock"},
        {"ScrollLock", "Scroll_Lock"},
    };
    for (const auto& alias : kAliases) {
        if (token == alias.qt) {
            return ibus_keyval_from_name(alias.keysym);
        }
    }
    return ibus_keyval_from_name(token.c_str());
}

/**
 * @brief 固定中の表記として強調する文字数を返す
 * @param text 表示するプレエディット文字列
 * @param pinnedText 先頭に固定している表記 (固定が無い場合は空)
 * @return textの先頭がpinnedTextと一致する場合はその文字数、一致しない場合は0
 */
glong pinnedCharLength(const std::string& text, const std::string& pinnedText) {
    return text.starts_with(pinnedText)
               ? g_utf8_strlen(pinnedText.c_str(), -1)
               : 0;
}

}  // namespace

bool isLoneShiftModifierState(guint state) {
    const guint heldModifiers = normalizeHotkeyModifiers(state);
    return (heldModifiers == IBUS_SHIFT_MASK || heldModifiers == 0) &&
           !hasAltGrLikeModifier(state);
}

HazkeyState::HazkeyState(std::shared_ptr<HazkeyUi> ui,
                         hazkey::frontend::SerialTaskExecutor* executor,
                         std::shared_ptr<UndoLiveGuard> undoGuard)
    : ui_(std::move(ui)),
      executor_(executor),
      server_(sharedServerConnector()),
      undoGuard_(std::move(undoGuard)) {
    // 初回のgetServerConfig()が遅い・失敗してもホットキーが効くよう組込み既定値を入れる
    // サーバプロファイル取得後に、loadServerProfile()が上書きする
    liveConvertHotkey_ = parseHotkey("", "Control+Shift+L");
    acceptPredictionHotkey_ = parseHotkey("", "F5");
    unpinCandidateHotkey_ = parseHotkey("", "Shift+F5");
    zenzaiToggleHotkey_ = parseHotkey("", "Control+Alt+Z");
    deleteLearningHotkey_ = parseHotkey("", "Control+D");
    kanaCycleHotkey_ = parseHotkey("", "Muhenkan");
    undoCommitHotkey_ = parseHotkey("", "Control+Alt+U");
    // サーバ側compositionはここではリセットしない
    // フォーカスイン/enable時のresetState()からnewComposingText()を送るため、
    // 非フォーカスの入力コンテキスト用にstateを構築しても共有シングルトンconnectorのlive compositionを壊さない
}

HazkeyState::~HazkeyState() {
    // 予約済みの遅延リフレッシュと一時ヒントはいずれもこのオブジェクトをshared_ptrで保持するため、
    // 破棄中には実行待ちで残らない
    // 実行器の破棄中にcancel()を呼ぶとキューの破棄と競合するため、ここでは実行器へ触れずにトークンだけ無効化する
    refreshToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;
    hintToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;
    // IBus/GObjectはここでは所有しない
    // 共有HazkeyUiがメインループ上で所有し、破棄も行う
}

void HazkeyState::postUi(std::function<void(HazkeyUi&)> fn) {
    if (capturingUiBatch_ != nullptr) {
        capturingUiBatch_->push_back(std::move(fn));
        return;
    }
    auto ui = ui_;
    auto state = shared_from_this();
    const uint64_t operationEpoch = operationEpoch_;
    const uint64_t focusEpoch = operationFocusEpoch_;
    hazkey::frontend::postToMainLoop(
        [state, ui, operationEpoch, focusEpoch, fn = std::move(fn)]() mutable {
            if (ui &&
                operationEpoch ==
                    state->contentEpoch_.load(std::memory_order_acquire) &&
                focusEpoch == state->focusEpoch()) {
                fn(*ui);
            }
        });
}

HazkeyState::IngressSnapshot HazkeyState::ingressSnapshot() const {
    IngressSnapshot snapshot;
    snapshot.composing = !preeditText_.empty() || listVisible_;
    snapshot.listFocused = listVisible_ && cursorIndex_ >= 0;
    // 設定変更を観測済みで未再読込の場合は、未読込として扱う
    // 古い右文脈の設定で、フロントエンドが周辺テキスト待ちの要否を決めないようにする
    snapshot.profileLoaded = serverProfileLoaded_ && !server_.configChangePending();
    // 確定取消ホットキーが有効なら、フォーカス取得後は最初の入力で周辺テキストを待つ
    const bool requestForUndo =
        undoCommitHotkey_.keyval != 0 && !surroundingRequestedSinceFocus_;
    snapshot.surroundingGate =
        (cachedRightContext_ || requestForUndo) &&
        capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT);
    snapshot.liveConvert = liveConvertHotkey_;
    snapshot.zenzaiToggle = zenzaiToggleHotkey_;
    snapshot.acceptPrediction = acceptPredictionHotkey_;
    snapshot.unpinCandidate = unpinCandidateHotkey_;
    snapshot.deleteLearning = deleteLearningHotkey_;
    snapshot.kanaCycle = kanaCycleHotkey_;
    snapshot.fullwidthDirect = fullwidthDirectHotkey_;
    snapshot.undoCommit = undoCommitHotkey_;
    snapshot.hasPendingUndo = lastCommit_.has_value();
    snapshot.keypadInputMode = keypadInputMode_;
    return snapshot;
}

HazkeyState::HotkeySpec HazkeyState::parseHotkey(
    const std::string& keyString, const std::string& fallback) {
    const std::string& spec = keyString.empty() ? fallback : keyString;
    HotkeySpec hotkey;
    bool sawKeyToken = false;
    bool invalid = false;
    size_t position = 0;
    while (position <= spec.size()) {
        const size_t next = spec.find('+', position);
        const std::string token =
            spec.substr(position, next == std::string::npos
                                      ? std::string::npos
                                      : next - position);
        if (!token.empty()) {
            const std::string lowered = asciiLower(token);
            if (lowered == "control" || lowered == "ctrl") {
                hotkey.modifiers |= IBUS_CONTROL_MASK;
            } else if (lowered == "shift") {
                hotkey.modifiers |= IBUS_SHIFT_MASK;
            } else if (lowered == "alt" || lowered == "mod1") {
                hotkey.modifiers |= IBUS_MOD1_MASK;
            } else if (lowered == "super") {
                hotkey.modifiers |= IBUS_SUPER_MASK;
            } else if (lowered == "meta") {
                hotkey.modifiers |= IBUS_META_MASK;
            } else if (lowered == "hyper") {
                hotkey.modifiers |= IBUS_HYPER_MASK;
            } else if (sawKeyToken) {
                invalid = true;  // ホットキーが持てる非モディファイアキーはちょうど1つ
            } else {
                const guint keyval = keyvalFromHotkeyToken(token);
                if (keyval == 0 || keyval == IBUS_KEY_VoidSymbol) {
                    invalid = true;
                } else {
                    hotkey.keyval = normalizeHotkeyKeyval(keyval);
                    sawKeyToken = true;
                }
            }
        }
        if (next == std::string::npos) {
            break;
        }
        position = next + 1;
    }
    if (!sawKeyToken || invalid) {
        return HotkeySpec{};  // 閉鎖側に倒す: 不正な指定は決して一致しない
    }
    return hotkey;
}

bool HazkeyState::hotkeyMatches(guint keyval, guint state,
                                const HotkeySpec& hotkey) {
    if (hotkey.keyval == 0) {
        return false;
    }
    if (normalizeHotkeyKeyval(keyval) != hotkey.keyval) {
        return false;
    }
    return normalizeHotkeyModifiers(state) == hotkey.modifiers;
}

bool HazkeyState::isAltDigitKey(guint keyval, guint state) {
    // FcitxのisAltDigitKeyEvent()は、厳密にKeyState::Altを要求する
    // [Alt] + [Shift] / [Ctrl] + [Alt]は選択にならず、[1]〜[9]のみが対象
    // [Alt] + [0]は何も選択しない
    //
    // [AltGr]系モディファイアは、その集合外 (hasAltGrLikeModifier参照)
    //
    // normalizeHotkeyModifiers()のMod4 -> [Super]畳み込みとロックキー除外は、hotkeyMatches()と同じ正規化である
    if (hasAltGrLikeModifier(state)) {
        return false;
    }
    if (normalizeHotkeyModifiers(state) != IBUS_MOD1_MASK) {
        return false;
    }
    return keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_9;
}

std::optional<int> HazkeyState::candidateDigitIndex(guint keyval,
                                                     guint state) {
    if (hasAltGrLikeModifier(state) || normalizeHotkeyModifiers(state) != 0) {
        return std::nullopt;
    }
    if (keyval == IBUS_KEY_0 || keyval == IBUS_KEY_KP_0) {
        return 9;
    }
    if (keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_9) {
        return static_cast<int>(keyval - IBUS_KEY_1);
    }
    if (keyval >= IBUS_KEY_KP_1 && keyval <= IBUS_KEY_KP_9) {
        return static_cast<int>(keyval - IBUS_KEY_KP_1);
    }
    return std::nullopt;
}

bool HazkeyState::isUnmodifiedKeypadCharKey(guint keyval, guint state) {
    // 修飾の規則はcandidateDigitIndex()と同じ (NumLock / CapsLockは無視し、それ以外の修飾付きは対象外)
    if (hasAltGrLikeModifier(state) || normalizeHotkeyModifiers(state) != 0) {
        return false;
    }
    return hazkey::frontend::isKeypadCharKeySym(keyval);
}

bool HazkeyState::isModifiedKeypadCharKey(guint keyval, guint state) {
    // 修飾の規則はcandidateDigitIndex()およびisUnmodifiedKeypadCharKey()と同じ
    return hazkey::frontend::isKeypadCharKeySym(keyval) &&
           (hasAltGrLikeModifier(state) ||
            normalizeHotkeyModifiers(state) != 0);
}

bool HazkeyState::isDirectConversionShortcut(guint keyval, guint state) {
    // FcitxのctrlShortcutHandler()には、厳密にKeyState::Ctrlの場合のみ到達する
    // [AltGr]系モディファイア付きはアプリケーション側に残す
    if (hasAltGrLikeModifier(state)) {
        return false;
    }
    if (normalizeHotkeyModifiers(state) != IBUS_CONTROL_MASK) {
        return false;
    }
    switch (normalizeHotkeyKeyval(keyval)) {
        case IBUS_KEY_u:
        case IBUS_KEY_i:
        case IBUS_KEY_o:
        case IBUS_KEY_p:
        case IBUS_KEY_t:
            return true;
        default:
            return false;
    }
}

bool HazkeyState::isCtrlBackSpaceAlias(guint keyval, guint state) {
    // 直接変換ショートカットと同じく、厳密な[Ctrl]だけを対象にする
    if (hasAltGrLikeModifier(state)) {
        return false;
    }
    if (normalizeHotkeyModifiers(state) != IBUS_CONTROL_MASK) {
        return false;
    }
    const guint normalized = normalizeHotkeyKeyval(keyval);
    return normalized == IBUS_KEY_h || normalized == IBUS_KEY_BackSpace;
}

bool HazkeyState::isAltShiftSpaceOrTab(guint keyval, guint state) {
    // IBusクライアントは[Shift] + [Tab]をIBUS_KEY_ISO_Left_Tabとして報告する
    // [Tab]として扱うことで、候補モード時の[Alt] + [Shift] NOPがこの符号化も覆う
    // ([Alt]なしのISO_Left_Tabは従来どおり後方移動ブランチを使用する)
    if (keyval != IBUS_KEY_space && keyval != IBUS_KEY_Tab &&
        keyval != IBUS_KEY_ISO_Left_Tab) {
        return false;
    }
    return !hasAltGrLikeModifier(state) &&
           normalizeHotkeyModifiers(state) ==
               (IBUS_MOD1_MASK | IBUS_SHIFT_MASK);
}

bool HazkeyState::capabilityIsAvailable(guint caps, bool capsKnown,
                                        guint capability) {
    return !capsKnown || (caps & capability) != 0;
}

std::string HazkeyState::joinAuxiliaryText(const std::string& auxUp,
                                           const std::string& auxDown) {
    // fcitxはAuxUp / AuxDownの2枠を持つが、IBusの補助テキスト枠は1つだけ
    // ここで結合し、区切りの空白は両方が非空のときだけ付ける
    // 空の生ひらがなAuxUp (auxTextMode無効、または組成末尾のカーソル時) の前に余分な先行空白を残してはならない
    if (auxUp.empty()) {
        return auxDown;
    }
    if (auxDown.empty()) {
        return auxUp;
    }
    return auxUp + " " + auxDown;
}

bool HazkeyState::isModifierKeyval(guint keyval) {
    switch (keyval) {
        case IBUS_KEY_Shift_L:
        case IBUS_KEY_Shift_R:
        case IBUS_KEY_Control_L:
        case IBUS_KEY_Control_R:
        case IBUS_KEY_Alt_L:
        case IBUS_KEY_Alt_R:
        case IBUS_KEY_Meta_L:
        case IBUS_KEY_Meta_R:
        case IBUS_KEY_Super_L:
        case IBUS_KEY_Super_R:
        case IBUS_KEY_Hyper_L:
        case IBUS_KEY_Hyper_R:
        case IBUS_KEY_ISO_Level3_Shift:
        case IBUS_KEY_ISO_Level5_Shift:
        case IBUS_KEY_Caps_Lock:
        case IBUS_KEY_Shift_Lock:
        case IBUS_KEY_Num_Lock:
        case IBUS_KEY_Scroll_Lock:
            return true;
        default:
            return false;
    }
}

gboolean HazkeyState::processKeyEvent(
    guint keyval, guint keycode, guint state, bool allowSurroundingGate,
    KeyEventOutcome* outcome, std::optional<uint64_t> acceptedBoundaryEpoch,
    bool allowUndo) {
    if (outcome != nullptr) {
        *outcome = KeyEventOutcome{};
    }
#ifdef HAZKEY_IBUS_TESTING
    if (throwNextProcessKeyEventForTest.exchange(false,
                                                  std::memory_order_acq_rel)) {
        throw std::runtime_error("injected key-event failure");
    }
#endif
    if (discardIfSecureInput()) {
        return FALSE;
    }
    reconcileUnappliedUndo();
    const gboolean isRelease = (state & IBUS_RELEASE_MASK) != 0;
    const gboolean shiftKey =
        (keyval == IBUS_KEY_Shift_L || keyval == IBUS_KEY_Shift_R);
    if (isRelease) {
        if (shiftKey) {
            // [Shift]単体タップはサーバ側サブ入力 (直接入力) モードを切り替える
            // AuxDownの"[Direct Input]"表示を次のキーイベントまで古いままにせず、ここで再計算する
            // fcitxのkeyEvent()も[Shift]分岐で戻る前にsetAuxDownText()を呼ぶ
            // shiftKeyEvent()がconnectorキャッシュを無効化するため、下のcurrentInputModeIsDirect()は新モードを読む
            if (discardIfSecureInput()) {
                return FALSE;
            }
            server_.shiftKeyEvent(true, shiftPressedAlone_);
            shiftPressedAlone_ = false;
            if (discardIfSecureInput()) {
                return FALSE;
            }
            updateInputModeProperty();
            updateAuxiliaryText();
        } else {
            // Fcitxもrelease時にAuxDownを更新する
            // アプリケーションがこのキーを受け取る場合も、IBus側の結合済み補助テキストを最新に保つ
            updateAuxiliaryText();
        }
        return FALSE;
    }
    if (shiftKey) {
        // "[Shift]単体"は、[Shift]以外のモディファイアが押されていない状態を指す
        // IBUS_SHIFT_MASK自体は要求しない
        // 修飾キー自身のKeyPressは、修飾が適用される前のstateで報告されることが多い
        // そのため、[Shift]単体でも、stateが正当に0になり得る
        shiftPressedAlone_ = isLoneShiftModifierState(state);
        if (discardIfSecureInput()) {
            return FALSE;
        }
        server_.shiftKeyEvent(false);
        return FALSE;
    }
    shiftPressedAlone_ = false;

    if (!serverProfileLoaded_ || server_.consumeConfigChanged()) {
        loadServerProfile();
    }
    if (discardIfSecureInput()) {
        return FALSE;
    }

    // 全体トグルはモディファイア透過フィルタより先に照合する
    // 設定済みの[Ctrl] / [Alt]組み合わせを転送せず、hazkey側で消費するため
    if (hotkeyMatches(keyval, state, liveConvertHotkey_)) {
        clearLastCommitWindow();
        handleLiveConvertToggle();
        updateAuxiliaryText();
        return TRUE;
    }
    if (hotkeyMatches(keyval, state, zenzaiToggleHotkey_)) {
        clearLastCommitWindow();
        handleZenzaiToggle();
        return TRUE;
    }
    if (hotkeyMatches(keyval, state, fullwidthDirectHotkey_)) {
        // 組成と候補には触れずに入力モードのみを切り替え、表示を更新する
        clearLastCommitWindow();
        server_.toggleFullwidthDirect();
        if (discardIfSecureInput()) {
            return FALSE;
        }
        updateInputModeProperty();
        updateAuxiliaryText();
        if (outcome != nullptr) {
            outcome->consumeUntilRelease = true;
        }
        return TRUE;
    }

    const std::string composingText = server_.getComposingText(
        hazkey::commands::GetComposingString_CharType_HIRAGANA, preeditText_);
    if (discardIfSecureInput()) {
        return FALSE;
    }

    const bool isIdle =
        !listVisible_ && preeditText_.empty() && composingText.empty();
    if (isIdle && lastCommit_.has_value() &&
        hotkeyMatches(keyval, state, undoCommitHotkey_)) {
        if (!allowUndo) {
            // メインループの同期判定で既にアプリへ素通し済みのため、二重作用を防ぐためUndoを実行しない
            clearLastCommitWindow();
            return FALSE;
        }
        if (acceptedBoundaryEpoch.has_value() &&
            !undoGuardBoundaryMatches(*acceptedBoundaryEpoch)) {
            // 受付後にfocusIn等のフォーカス境界をまたいだため、古い取消窓での削除もキー転送も行わない
            clearLastCommitWindow();
            if (outcome != nullptr) {
                outcome->undoAbortedAfterRpc = true;
            }
            return FALSE;
        }
        if (undoGuard_) {
            bool invalidatedOnMainLoop = false;
            {
                std::lock_guard<std::mutex> lock(undoGuard_->mutex);
                invalidatedOnMainLoop = undoGuard_->lastCommitInvalidated;
            }
            if (invalidatedOnMainLoop) {
                // ワーカー実行前にメインループ側でカーソル往復等の失効条件を観測済みのため、Undo RPCへ進まない
                clearLastCommitWindow();
                if (outcome != nullptr) {
                    outcome->undoAbortedAfterRpc = true;
                }
                return FALSE;
            }
        }
        const bool liveAvailable = surroundingAvailableForUndo();
        const int liveCursor = static_cast<int>(surroundingCursor_);
        const int liveAnchor = static_cast<int>(surroundingAnchor_);
        if (liveAvailable &&
            hazkey::frontend::matchesPostCommitSurrounding(
                *lastCommit_, surroundingText_, liveCursor, liveAnchor,
                /*rejectNonBmp=*/true)) {
            uint64_t applyId = 0;
            bool abortedAfterRpc = false;
            if (handleUndoLastCommit(&applyId, &abortedAfterRpc,
                                     acceptedBoundaryEpoch)) {
                if (outcome != nullptr) {
                    outcome->undoSucceeded = true;
                    outcome->undoApplyId = applyId;
                }
                return TRUE;
            }
            if (abortedAfterRpc && outcome != nullptr) {
                outcome->undoAbortedAfterRpc = true;
            }
            return FALSE;
        }
        const bool surroundingCapable = capabilityIsAvailable(
            caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT);
        const bool matchesPreCommitBase =
            !lastCommitPostObserved_ && liveAvailable &&
            liveCursor == liveAnchor &&
            surroundingText_ == lastCommit_->preCommitFrozenContext.text &&
            liveCursor == lastCommit_->preCommitFrozenContext.anchor;
        const bool mayBeStale =
            !hasSurroundingText_ ||
            (liveAvailable && !lastCommitPostObserved_ &&
             (hazkey::frontend::isStalePreCommitSurrounding(
                  *lastCommit_, surroundingText_, liveCursor, liveAnchor) ||
              matchesPreCommitBase));
        if (allowSurroundingGate && surroundingCapable && mayBeStale) {
            // 確定後の周辺テキスト通知が未着の可能性があるため、フロントエンドへ再要求と短期待機を依頼する
            if (outcome != nullptr) {
                outcome->gateKind = SurroundingGateKind::UndoCommit;
                outcome->gatedUndoWindow = *lastCommit_;
            }
            return TRUE;
        }
        if (!surroundingCapable || !liveAvailable || liveCursor != liveAnchor ||
            !mayBeStale) {
            // 非対応・選択あり・確実な位置または内容変更では取消窓を失効させる
            clearLastCommitWindow();
        }
        return FALSE;
    }

    gboolean handled = FALSE;
    const bool pinKey = hotkeyMatches(keyval, state, acceptPredictionHotkey_);
    const bool unpinKey = hotkeyMatches(keyval, state, unpinCandidateHotkey_);
    if (listVisible_ && cursorIndex_ >= 0) {
        // フォーカス済み候補リストは学習データ削除に必要なモディファイア組み合わせを持つ
        // 下のフィルタより先に振り分ける
        handled = candidateKeyEvent(keyval, keycode, state);
        if (outcome != nullptr) {
            outcome->consumeUntilRelease = handled && (pinKey || unpinKey);
        }
    } else if (!composingText.empty() && (pinKey || unpinKey)) {
        // 両方に同じキーを割り当てた場合は固定を優先する
        if (pinKey) {
            // 候補を選択していない時は、表示中のライブ変換の結果を固定する (固定中は後ろへ延ばす)
            flushPendingRefresh();
            handlePinCandidate(livePreeditIndex_);
        } else {
            handleUnpin();
        }
        handled = TRUE;
        if (outcome != nullptr) {
            outcome->consumeUntilRelease = true;
        }
    } else if (!composingText.empty() &&
               hotkeyMatches(keyval, state, kanaCycleHotkey_)) {
        // カナ種切替キーは、[Alt] + [数字]・[Ctrl] + [U]等・[F6]〜[F10]等の固定キーへ割り当てた場合も優先する
        // (FcitxのpreeditKeyEvent()先頭の判定と同じ)
        // [Ctrl]等を含めた場合も、下のモディファイア透過より先に扱う
        directCharactorConversion(ConversionMode::KanaCycle);
        handled = TRUE;
    } else if (!composingText.empty() && isAltDigitKey(keyval, state)) {
        // フォーカスなしsuggestリストでは、FcitxのpreeditKeyEvent()にある[Alt] + [数字]分岐に従う
        // 遅延リフレッシュを解決してからページ内候補を確定する
        // 数字が候補を指さない場合も、FcitxのfilterAndAccept()と同様にキーを消費する
        selectPageLocalAltDigit(keyval, /*flushFirst=*/true);
        handled = TRUE;
    } else if (!composingText.empty() && isDirectConversionShortcut(keyval, state)) {
        // FcitxのpreeditKeyEvent()既定分岐は、厳密な[Ctrl]組み合わせをctrlShortcutHandler()へ渡す
        // [Ctrl] + [U]、[Ctrl] + [I]、[Ctrl] + [O]、[Ctrl] + [P]、[Ctrl] + [T]は組成をその場で変換する
        // 下のモディファイア透過より先に扱わないと、アプリケーションへ転送される
        ctrlShortcutHandler(keyval);
        handled = TRUE;
    } else if (!composingText.empty() && isCtrlBackSpaceAlias(keyval, state)) {
        // [Ctrl] + [H] / [Ctrl] + [BackSpace]は[BackSpace]と同じく、カーソルの左の1文字を削除する
        // 下のモディファイア透過より先に扱わないと、アプリケーションへ転送される
        handled = preeditKeyEvent(IBUS_KEY_BackSpace, 0, 0);
    } else if ((state & (IBUS_CONTROL_MASK | IBUS_MOD1_MASK |
                         IBUS_SUPER_MASK | IBUS_HYPER_MASK | IBUS_META_MASK |
                         IBUS_MOD4_MASK)) != 0) {
        if (composingText.empty() && !isModifierKeyval(keyval)) {
            // 修飾キー単体以外を転送すると入力先のカーソルや内容が変わり得るため、取消窓と持ち越し文脈を捨てる
            clearLastCommitWindow();
            surroundingFreeze_.release();
        }
        return FALSE;
    } else if (!composingText.empty()) {
        handled = preeditKeyEvent(keyval, keycode, state);
    } else {
        if (isModifierKeyval(keyval)) {
            // [Ctrl]や[Alt]等の純修飾キー単独押下では取消窓と持ち越し文脈を維持する
            return FALSE;
        }
        // 組成開始時の周辺テキストが未着なら、固定する前にフロントエンドへ待機を依頼する
        // 待機はメインループ側が持ち、このワーカーでは待たない (setSurroundingTextも同じワーカーに積まれるため)
        const bool requestForUndo =
            undoCommitHotkey_.keyval != 0 && !surroundingRequestedSinceFocus_;
        if (allowSurroundingGate &&
            shouldGateFirstInput(
                keyval, cachedRightContext_, requestForUndo,
                capabilityIsAvailable(caps_, capsKnown_,
                                      IBUS_CAP_SURROUNDING_TEXT),
                surroundingFreeze_.frozen(), hasSurroundingText_, state,
                keypadInputMode_)) {
            surroundingRequestedSinceFocus_ = true;
            if (outcome != nullptr) {
                outcome->gateKind = SurroundingGateKind::FirstInput;
            }
            return TRUE;
        }
        handled = noPreeditKeyEvent(keyval, keycode, state);
    }

    if (handled) {
        updateAuxiliaryText();
    }
    return handled;
}

bool HazkeyState::shouldGateFirstInput(
    guint keyval, bool rightContext, bool requestForUndo,
    bool surroundingCapable, bool frozen, bool hasSurroundingText, guint state,
    hazkey::config::Profile::KeypadInputMode keypadInputMode) {
    // 修飾キー付きのテンキーおよび素通しのテンキーの文字キーは組成を開始せずアプリケーションへ渡すため、周辺テキストを待たない
    if (isModifiedKeypadCharKey(keyval, state)) {
        return false;
    }
    if (isUnmodifiedKeypadCharKey(keyval, state) &&
        !hazkey::frontend::keypadCharForMode(keyval, keypadInputMode)
             .has_value()) {
        return false;
    }
    return keyval != IBUS_KEY_space && isInputableKey(keyval) &&
           (rightContext || requestForUndo) && surroundingCapable && !frozen &&
           !hasSurroundingText;
}

void HazkeyState::resumeGatedInput(guint keyval, guint keycode, guint state,
                                   bool surroundingArrived) {
    if (discardIfSecureInput()) {
        return;
    }
    if (!surroundingArrived) {
        surroundingFreeze_.resolve("", 0, 0, "", undoMirrorSnapshot());
    }
    if (noPreeditKeyEvent(keyval, keycode, state)) {
        updateAuxiliaryText();
    }
}

gboolean HazkeyState::resumeGatedUndo(
    bool surroundingArrived, uint64_t* undoApplyIdOut,
    bool* undoAbortedAfterRpcOut,
    std::optional<uint64_t> acceptedBoundaryEpoch) {
    (void)surroundingArrived;
    if (undoApplyIdOut != nullptr) {
        *undoApplyIdOut = 0;
    }
    if (undoAbortedAfterRpcOut != nullptr) {
        *undoAbortedAfterRpcOut = false;
    }
    if (discardIfSecureInput()) {
        return FALSE;
    }
    reconcileUnappliedUndo();
    if (acceptedBoundaryEpoch.has_value() &&
        !undoGuardBoundaryMatches(*acceptedBoundaryEpoch)) {
        clearLastCommitWindow();
        if (undoAbortedAfterRpcOut != nullptr) {
            *undoAbortedAfterRpcOut = true;
        }
        return FALSE;
    }
    if (undoGuard_) {
        bool invalidatedOnMainLoop = false;
        {
            std::lock_guard<std::mutex> lock(undoGuard_->mutex);
            invalidatedOnMainLoop = undoGuard_->lastCommitInvalidated;
        }
        if (invalidatedOnMainLoop) {
            clearLastCommitWindow();
            return FALSE;
        }
    }
    if (!lastCommit_.has_value()) {
        return FALSE;
    }
    if (!listVisible_ && preeditText_.empty() && surroundingAvailableForUndo() &&
        hazkey::frontend::matchesPostCommitSurrounding(
            *lastCommit_, surroundingText_,
            static_cast<int>(surroundingCursor_),
            static_cast<int>(surroundingAnchor_), /*rejectNonBmp=*/true)) {
        return handleUndoLastCommit(undoApplyIdOut, undoAbortedAfterRpcOut,
                                    acceptedBoundaryEpoch)
                   ? TRUE
                   : FALSE;
    }
    // 待機後も一致しない場合はフロントエンドがキーをアプリへ転送するため、取消窓を確実に失効させる
    clearLastCommitWindow();
    return FALSE;
}

gboolean HazkeyState::noPreeditKeyEvent(guint keyval, guint keycode,
                                        guint state) {
    if (discardIfSecureInput()) {
        return FALSE;
    }
    const gboolean shift = (state & IBUS_SHIFT_MASK) != 0;
    if (keyval == IBUS_KEY_space) {
        if (shift) {
            // 持ち越しを捨てた後でも空白を次の組成の左文脈へ残せるよう、確定前に周辺テキストを固定する
            // サーバへの送信は次の組成の開始時に任せる
            freezeSurroundingText();
            commitText(" ");
            // 確定直後のアプリの周辺テキストは確定を反映していないため、次の組成の左文脈へ確定文字を残す
            surroundingFreeze_.appendCommitted(" ");
            resetState();
        } else {
            updateSurroundingText();
            if (discardIfSecureInput()) {
                return FALSE;
            }
            server_.inputChar(" ");
            if (discardIfSecureInput()) {
                return FALSE;
            }
            const std::string committed = server_.getComposingText(
                hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
            if (discardIfSecureInput()) {
                return FALSE;
            }
            commitText(committed);
            surroundingFreeze_.appendCommitted(committed);
            resetState();
        }
        return TRUE;
    }
    if (isUnmodifiedKeypadCharKey(keyval, state)) {
        // テンキーの文字キーは設定に従う
        // 素通しはアプリケーションへ渡し、半角・全角はキーマップを通さずにその文字で組成を開始する
        const auto keypadText =
            hazkey::frontend::keypadCharForMode(keyval, keypadInputMode_);
        if (!keypadText.has_value()) {
            // 転送したキーで入力先のカーソルや内容が変わり得るため、取消窓と持ち越し文脈を捨てる
            clearLastCommitWindow();
            surroundingFreeze_.release();
            return FALSE;
        }
        clearLastCommitWindow();
        updateSurroundingText();
        if (discardIfSecureInput()) {
            return FALSE;
        }
        server_.inputChar(*keypadText, /*bypassKeymap=*/true);
        if (discardIfSecureInput()) {
            return FALSE;
        }
        scheduleCandidateRefresh(/*isSuggest=*/true);
        return TRUE;
    }
    if (isModifiedKeypadCharKey(keyval, state)) {
        // 修飾キー付きのテンキーは全モードでアプリケーションへ渡す
        // 転送したキーで入力先のカーソルや内容が変わり得るため、取消窓と持ち越し文脈を捨てる
        clearLastCommitWindow();
        surroundingFreeze_.release();
        return FALSE;
    }
    if (isInputableKey(keyval)) {
        clearLastCommitWindow();
        updateSurroundingText();
        if (discardIfSecureInput()) {
            return FALSE;
        }
        server_.inputChar(
            utf8FromKeyval(keyval), /*bypassKeymap=*/false,
            hazkey::frontend::jisKanaKeyFor(
                keyval, keycode, (state & IBUS_SHIFT_MASK) != 0));
        if (discardIfSecureInput()) {
            return FALSE;
        }
        // 表示専用リフレッシュは連続打鍵を間引く
        // 上のinputChar RPCは同期で順序を保証したまま
        scheduleCandidateRefresh(/*isSuggest=*/true);
        return TRUE;
    }
    if (isModifierKeyval(keyval)) {
        return FALSE;
    }
    // 転送したキーで入力先のカーソルや内容が変わり得るため、取消窓と持ち越し文脈を捨てる
    clearLastCommitWindow();
    surroundingFreeze_.release();
    return FALSE;
}

gboolean HazkeyState::preeditKeyEvent(guint keyval, guint keycode,
                                      guint state) {
    if (discardIfSecureInput()) {
        return FALSE;
    }
    const gboolean shift = (state & IBUS_SHIFT_MASK) != 0;
    switch (keyval) {
        case IBUS_KEY_Return:
        case IBUS_KEY_KP_Enter:
        case IBUS_KEY_ISO_Enter: {
            // 保留中の更新を反映してから、確定する文字列を取る
            flushPendingRefresh();
            if (discardIfSecureInput()) {
                return FALSE;
            }
            const std::string committed = preeditText_;
            const bool preLiveAvailable = surroundingAvailableForUndo();
            const std::string preLiveText = surroundingText_;
            const int preLiveCursor = static_cast<int>(surroundingCursor_);
            const int preLiveAnchor = static_cast<int>(surroundingAnchor_);
            const auto preUndoBase = surroundingFreeze_.frozen()
                                         ? surroundingFreeze_.undoBaseContext()
                                         : undoMirrorSnapshot();
            const auto kind = (livePreeditIndex_ >= 0)
                                  ? hazkey::commands::COMMIT_LIVE
                                  : hazkey::commands::COMMIT_RAW;
            const auto result = server_.commitComposition(
                kind, livePreeditIndex_, committed);
            if (discardIfSecureInput()) {
                return FALSE;
            }
            if (result && result->is_full_commit()) {
                finishFullCommit(committed, preLiveText, preLiveCursor,
                                 preLiveAnchor, preLiveAvailable, preUndoBase);
            } else if (result) {
                hidePreedit();
                commitText(committed);
                surroundingFreeze_.appendCommitted(committed);
                clearLastCommitWindow();
                isClauseBoundaryAdjusting_ = false;
                showNonPredictCandidateList();
            } else {
                // 通信断・拒否・互換性のない応答では確定RPCを再送せず、表示中の全体文字列を1回だけ送出して初期化する
                // 入力した文字を失わず、サーバが組成を保持したまま拒否しても確定不能にしないため
                hidePreedit();
                if (!committed.empty()) {
                    commitText(committed);
                }
                surroundingFreeze_.appendCommitted(committed);
                resetState();
            }
            return TRUE;
        }
        case IBUS_KEY_BackSpace:
            if (discardIfSecureInput()) {
                return FALSE;
            }
            server_.deleteLeft();
            if (discardIfSecureInput()) {
                return FALSE;
            }
            refreshAfterComposingEdit();
            return TRUE;
        case IBUS_KEY_Delete:
            if (discardIfSecureInput()) {
                return FALSE;
            }
            server_.deleteRight();
            if (discardIfSecureInput()) {
                return FALSE;
            }
            refreshAfterComposingEdit();
            return TRUE;
        case IBUS_KEY_F6:
        case IBUS_KEY_F7:
        case IBUS_KEY_F8:
        case IBUS_KEY_F9:
        case IBUS_KEY_F10:
            functionKeyHandler(keyval);
            return TRUE;
        case IBUS_KEY_Muhenkan:
            // カナ種切替を別のキーへ割り当てた場合や無効にした場合も、組成中はアプリケーションへ渡さずに消費する (Fcitx版と同じ)
            return TRUE;
        case IBUS_KEY_Escape:
            resetState();
            return TRUE;
        case IBUS_KEY_space:
            if (!isDirectConversionMode_ && shift) {
                updateSurroundingText();
                if (discardIfSecureInput()) {
                    return FALSE;
                }
                server_.inputChar(" ");
                if (discardIfSecureInput()) {
                    return FALSE;
                }
                refreshAfterComposingEdit();
            } else {
                showNonPredictCandidateList();
            }
            return TRUE;
        case IBUS_KEY_Henkan:
            showNonPredictCandidateList();
            return TRUE;
        case IBUS_KEY_Up:
        case IBUS_KEY_Down:
        case IBUS_KEY_Tab:
            if (!listVisible_) {
                showNonPredictCandidateList();
            } else {
                focusCandidates();
            }
            return TRUE;
        case IBUS_KEY_ISO_Left_Tab:
            showNonPredictCandidateList();
            return TRUE;
        case IBUS_KEY_Left:
            if (shift) {
                showNonPredictCandidateList();
                moveSegmentBoundary(false);
            } else {
                moveComposingCursor(-1);
            }
            return TRUE;
        case IBUS_KEY_Right:
            if (shift) {
                showNonPredictCandidateList();
                moveSegmentBoundary(true);
            } else {
                moveComposingCursor(1);
            }
            return TRUE;
        // 組成中は[Home] / [End]を常に消費し、アプリケーション側ではなく、組成カーソルを動かす
        // 以前はファサードの転送経路に抜け、組成途中でアプリケーション側カーソルが動いた (Fcitx 5では起きない動作)
        case IBUS_KEY_Home:
        case IBUS_KEY_KP_Home:
            moveComposingCursor(-1024);
            return TRUE;
        case IBUS_KEY_End:
        case IBUS_KEY_KP_End:
            moveComposingCursor(1024);
            return TRUE;
        default:
            break;
    }
    // 修飾キー付きのテンキーは全モードでアプリケーションへ渡す ([Shift]付きも印字可能キーとして取り込まない)
    if (isModifiedKeypadCharKey(keyval, state)) {
        return FALSE;
    }
    // テンキーの文字キーは設定に従う
    std::optional<std::string> keypadText;
    if (isUnmodifiedKeypadCharKey(keyval, state)) {
        keypadText =
            hazkey::frontend::keypadCharForMode(keyval, keypadInputMode_);
        if (!keypadText.has_value()) {
            // 素通しは[Enter]と同じく組成を確定してから、半角の文字を確定する
            // メインループの同期判定がキーを消費済みのため、ここで確定することで順序を保つ
            flushPendingRefresh();
            if (discardIfSecureInput()) {
                return FALSE;
            }
            const std::string committed = preeditText_;
            commitPreedit();
            if (livePreeditIndex_ >= 0) {
                if (discardIfSecureInput()) {
                    return FALSE;
                }
                server_.completePrefix(livePreeditIndex_);
                if (discardIfSecureInput()) {
                    return FALSE;
                }
            }
            commitKeypadHalfwidthChar(keyval, committed);
            return TRUE;
        }
    }
    if (keypadText.has_value() || isInputableKey(keyval)) {
        std::string committed;
        if (isDirectConversionMode_) {
            // 直接変換の結果を確定してから続けて入力する
            // 候補フォーカス中の継続入力と同じく、確定した文字列を固定済みの周辺テキストへ積む
            flushPendingRefresh();
            if (discardIfSecureInput()) {
                return FALSE;
            }
            committed = preeditText_;
            commitPreedit();
            const auto carriedFreeze = surroundingFreeze_;
            resetState();
            surroundingFreeze_ = carriedFreeze;
        }
        updateSurroundingText(committed);
        if (discardIfSecureInput()) {
            return FALSE;
        }
        if (keypadText.has_value()) {
            // 半角・全角のテンキー入力は、メインキー向けのキーマップを通さずにその文字を入れる
            server_.inputChar(*keypadText, /*bypassKeymap=*/true);
        } else {
            server_.inputChar(
                utf8FromKeyval(keyval), /*bypassKeymap=*/false,
                hazkey::frontend::jisKanaKeyFor(
                    keyval, keycode, (state & IBUS_SHIFT_MASK) != 0));
        }
        if (discardIfSecureInput()) {
            return FALSE;
        }
        refreshAfterComposingEdit();
        return TRUE;
    }
    return FALSE;
}

gboolean HazkeyState::candidateKeyEvent(guint keyval, guint keycode,
                                        guint state) {
    if (discardIfSecureInput()) {
        return FALSE;
    }
    const gboolean shift = (state & IBUS_SHIFT_MASK) != 0;
    const gboolean control = (state & IBUS_CONTROL_MASK) != 0;

    // 学習データ削除は汎用[Ctrl]透過より先に検査する
    // そうしないと[Ctrl] + [D]がアプリケーションへ転送される
    if (hotkeyMatches(keyval, state, deleteLearningHotkey_)) {
        handleDeleteCandidateLearningData(cursorIndex_);
        return TRUE;
    }

    if (hotkeyMatches(keyval, state, acceptPredictionHotkey_)) {
        handlePinCandidate(cursorIndex_);
        return TRUE;
    }

    if (hotkeyMatches(keyval, state, unpinCandidateHotkey_)) {
        handleUnpin();
        return TRUE;
    }

    // カナ種切替は、学習データ削除キーと候補の固定・解除キーの後、[Ctrl] / [Alt]の透過より先に判定する
    if (hotkeyMatches(keyval, state, kanaCycleHotkey_)) {
        directCharactorConversion(ConversionMode::KanaCycle);
        return TRUE;
    }

    // [Alt] + [1]〜[9]はページ内候補を選択する
    // FcitxのcandidateKeyEvent()にあるisAltDigitKeyEvent()分岐に合わせる
    // 下の[Alt] / [Super]透過ガードより先に検査しないと、アプリケーションへ転送される
    if (isAltDigitKey(keyval, state)) {
        selectPageLocalAltDigit(keyval, /*flushFirst=*/false);
        return TRUE;
    }

    // Fcitxは候補モードで、厳密な[Alt] + [Shift] + [Space] / [Alt] + [Shift] + [Tab]をNOPとして消費する
    // 汎用[Alt] / [Super]透過より先に置き、アプリケーションや候補テーブル操作へ届かないようにする
    if (isAltShiftSpaceOrTab(keyval, state)) {
        return TRUE;
    }

    // ホットキー以外の[Alt] / [Super] / [Meta] / [Hyper]組み合わせはアプリケーション向け
    // FcitxのisInputableEvent()は無修飾の単純キーだけを受理する
    // このガードがないと、[Alt] + [A] / [Super] + [A]がisInputableKey()に抜けて、組成へ入力される
    // [Ctrl]はFcitxの候補移動に合わせ、下のcase別処理に任せる
    if ((state & (IBUS_MOD1_MASK | IBUS_SUPER_MASK | IBUS_MOD4_MASK |
                  IBUS_META_MASK | IBUS_HYPER_MASK)) != 0) {
        return FALSE;
    }

    // [Ctrl] + [H] / [Ctrl] + [BackSpace]は[BackSpace]として扱い、下の[BackSpace]の処理をそのまま使う
    // 上のホットキーの判定には元のキーを使うため、ここで置き換える
    const guint switchKeyval =
        isCtrlBackSpaceAlias(keyval, state) ? IBUS_KEY_BackSpace : keyval;
    switch (switchKeyval) {
        case IBUS_KEY_Right:
            if (shift) {
                moveSegmentBoundary(true);
            } else {
                nextPage();
            }
            return TRUE;
        case IBUS_KEY_Left:
            if (shift) {
                moveSegmentBoundary(false);
            } else {
                prevPage();
            }
            return TRUE;
        case IBUS_KEY_Return:
        case IBUS_KEY_KP_Enter:
        case IBUS_KEY_ISO_Enter:
            if (cursorIndex_ >= 0) {
                completeCandidate(cursorIndex_);
            }
            return TRUE;
        case IBUS_KEY_Escape:
            if (isClauseBoundaryAdjusting_) {
                showNonPredictCandidateList();
                return TRUE;
            }
            isClauseBoundaryAdjusting_ = false;
            [[fallthrough]];
        case IBUS_KEY_BackSpace:
            isClauseBoundaryAdjusting_ = false;
            showPreeditCandidateList();
            return TRUE;
        case IBUS_KEY_space:
        case IBUS_KEY_Tab:
            if (shift) {
                backCandidateCursor();
            } else {
                advanceCandidateCursor();
            }
            return TRUE;
        case IBUS_KEY_ISO_Left_Tab:
            backCandidateCursor();
            return TRUE;
        case IBUS_KEY_Down:
            advanceCandidateCursor();
            return TRUE;
        case IBUS_KEY_Up:
            backCandidateCursor();
            return TRUE;
        case IBUS_KEY_F6:
        case IBUS_KEY_F7:
        case IBUS_KEY_F8:
        case IBUS_KEY_F9:
        case IBUS_KEY_F10:
            functionKeyHandler(keyval);
            return TRUE;
        case IBUS_KEY_Muhenkan:
            // 組成中と同じく消費して、候補の選択中にアプリケーションへ渡さない
            return TRUE;
        default:
            break;
    }
    if (control) {
        // FcitxのcandidateKeyEvent()は厳密な[Ctrl]組み合わせをmctrlShortcutHandler()経由で処理する
        // 直接変換ショートカットは消費し、それ以外の[Ctrl]キーはアプリケーションへ転送する
        // [Ctrl] + 他モディファイア (AltGr系Mod3 / Mod5を含む) は、厳密な[Ctrl]組み合わせではない
        // そのままアプリケーションへ転送する
        if (!hasAltGrLikeModifier(state) &&
            normalizeHotkeyModifiers(state) == IBUS_CONTROL_MASK) {
            return ctrlShortcutHandler(keyval) ? TRUE : FALSE;
        }
        return FALSE;
    }
    // メインキーの数字段でかなを入力する設定では、候補の番号として扱わない (テンキーと直接入力は対象外)
    // 「JIS Kana」が有効なら、設定がOFFでも[Shift] + [0]は「を」を入力する
    const bool isDigitRow = keyval >= IBUS_KEY_0 && keyval <= IBUS_KEY_9;
    const bool digitRowTypesKana =
        isDigitRow &&
        (kanaDigitRowInput_ ||
         (jisKanaKeymapEnabled_ &&
          hazkey::frontend::jisKanaKeyFor(keyval, keycode, shift) ==
              hazkey::commands::InputChar::JIS_KANA_KEY_WO)) &&
        !server_.currentInputModeIsDirect();
    if (const auto localIndex = digitRowTypesKana
                                    ? std::nullopt
                                    : candidateDigitIndex(keyval, state)) {
        const int globalIndex = pageLocalToGlobalIndex(
            pageSize_, static_cast<int>(candidates_.size()), cursorIndex_,
            *localIndex);
        if (globalIndex >= 0) {
            cursorIndex_ = globalIndex;
            if (candidateDigitKeyMovesCursor_) {
                updateCandidateCursor();
            } else {
                completeCandidate(globalIndex);
            }
        }
        return TRUE;
    }
    if (isDigitRow && !digitRowTypesKana) {
        // [Shift] / [AltGr]系モディファイア付きで数字が届く配列 (AZERTY等) は従来どおり選択して確定する
        // Fcitx 5の正規化後のdefaultSelectionKeys一致と同じ扱い
        const int localIndex =
            keyval == IBUS_KEY_0 ? 9 : static_cast<int>(keyval - IBUS_KEY_1);
        const int globalIndex = pageLocalToGlobalIndex(
            pageSize_, static_cast<int>(candidates_.size()), cursorIndex_,
            localIndex);
        if (globalIndex >= 0) {
            cursorIndex_ = globalIndex;
            completeCandidate(globalIndex);
        }
        return TRUE;
    }
    // 修飾キー付きのテンキーは全モードでアプリケーションへ渡す ([Shift]付きも印字可能キーとして取り込まない)
    if (isModifiedKeypadCharKey(keyval, state)) {
        return FALSE;
    }
    // テンキーの文字キー (数字は上のcandidateDigitIndex()が全ての設定で候補選択として扱う) は設定に従う
    std::optional<std::string> keypadText;
    if (isUnmodifiedKeypadCharKey(keyval, state)) {
        keypadText =
            hazkey::frontend::keypadCharForMode(keyval, keypadInputMode_);
        if (!keypadText.has_value()) {
            // 素通しは、選択中の候補 (と残りの読み) を確定してから、半角の文字を確定する
            const auto committed = commitPreeditBeforeInput();
            if (!committed.has_value()) {
                return FALSE;
            }
            commitKeypadHalfwidthChar(keyval, *committed);
            return TRUE;
        }
    }
    if (keypadText.has_value() || isInputableKey(keyval)) {
        const auto committed = commitPreeditBeforeInput();
        if (!committed.has_value()) {
            return FALSE;
        }
        // 確定直後のライブの周囲テキストは更新が遅れ、確定したpreeditを含んだままになる
        // resetState()が解除する前の固定内容を戻し、確定文字を積み重ねる
        const auto carriedFreeze = surroundingFreeze_;
        resetState();
        surroundingFreeze_ = carriedFreeze;
        updateSurroundingText(*committed);
        if (discardIfSecureInput()) {
            return FALSE;
        }
        if (keypadText.has_value()) {
            server_.inputChar(*keypadText, /*bypassKeymap=*/true);
        } else {
            server_.inputChar(
                utf8FromKeyval(keyval), /*bypassKeymap=*/false,
                hazkey::frontend::jisKanaKeyFor(
                    keyval, keycode, (state & IBUS_SHIFT_MASK) != 0));
        }
        if (discardIfSecureInput()) {
            return FALSE;
        }
        showPreeditCandidateList();
        return TRUE;
    }
    return FALSE;
}

std::optional<std::string> HazkeyState::commitPreeditBeforeInput() {
    // 保留リフレッシュは確定の前に解決する
    // 解決しないと確定テキストと周囲テキストの更新が遅れる
    flushPendingRefresh();
    if (discardIfSecureInput()) {
        return std::nullopt;
    }
    const std::string committed = preeditText_;
    // 通常変換の候補が表示のとおりに選ばれている時のみ、サーバへ候補の確定を知らせて学習させる
    // 全確定で保留された学習は、続くnewComposingText()で確定する
    if (!currentListIsSuggest_ && !isDirectConversionMode_ &&
        cursorIndex_ >= 0 &&
        cursorIndex_ < static_cast<int>(candidates_.size())) {
        const auto& selected = candidates_[cursorIndex_];
        if (committed ==
            makeValidUtf8(selected.text + selected.subHiragana)) {
            // 失敗しても再送せず、表示中の文字列はそのままアプリへ送る
            server_.commitComposition(hazkey::commands::COMMIT_CANDIDATE,
                                      cursorIndex_, selected.text);
            if (discardIfSecureInput()) {
                return std::nullopt;
            }
        }
    }
    commitPreedit();
    return committed;
}

void HazkeyState::commitKeypadHalfwidthChar(guint keyval,
                                            const std::string& committed) {
    const std::string text =
        hazkey::frontend::keypadHalfwidthChar(keyval).value_or("");
    if (!text.empty()) {
        commitText(text);
    }
    // 確定直後のアプリの周辺テキストは確定を反映していないため、次の組成の左文脈へ確定文字を残す
    surroundingFreeze_.appendCommitted(committed);
    surroundingFreeze_.appendCommitted(text);
    resetState();
}

void HazkeyState::loadServerProfile() {
    cachedRightContext_ = false;
    candidateDigitKeyMovesCursor_ = false;
    kanaDigitRowInput_ = false;
    jisKanaKeymapEnabled_ = false;
    keypadInputMode_ = hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;
    const auto configOpt = server_.getServerConfig();
    if (!configOpt.has_value() || configOpt->profiles_size() == 0) {
        return;  // サーバ未準備、既定値を維持
    }
    const auto& profile = configOpt->profiles(0);
    keypadInputMode_ = hazkey::frontend::normalizeKeypadInputMode(profile);
    kanaDigitRowInput_ = hazkey::frontend::kanaDigitRowInputEnabled(profile);
    jisKanaKeymapEnabled_ =
        hazkey::frontend::jisKanaKeymapEnabled(profile);
    candidateDigitKeyMovesCursor_ =
        profile.has_candidate_digit_key_action() &&
        profile.candidate_digit_key_action() ==
            hazkey::config::Profile::CANDIDATE_DIGIT_MOVE_CURSOR;
    liveConvertHotkey_ =
        parseHotkey(profile.auto_convert_hotkey(), "Control+Shift+L");
    acceptPredictionHotkey_ =
        parseHotkey(profile.accept_prediction_hotkey(), "F5");
    // 解除キーは、フィールドが無い場合 (旧サーバ) に既定値を使い、空文字列の場合は無効にする
    unpinCandidateHotkey_ =
        profile.has_unpin_candidate_hotkey()
            ? (profile.unpin_candidate_hotkey().empty()
                   ? HotkeySpec{}
                   : parseHotkey(profile.unpin_candidate_hotkey(), "Shift+F5"))
            : parseHotkey("", "Shift+F5");
    zenzaiToggleHotkey_ =
        parseHotkey(profile.zenzai_toggle_hotkey(), "Control+Alt+Z");
    deleteLearningHotkey_ =
        parseHotkey(profile.delete_learning_hotkey(), "Control+D");
    // カナ種切替キーは、フィールドが無い場合 (旧サーバ) に既定値を使い、空文字列の場合は無効 (照合しない) にする
    kanaCycleHotkey_ = profile.has_kana_cycle_hotkey()
                           ? (profile.kana_cycle_hotkey().empty()
                                  ? HotkeySpec{}
                                  : parseHotkey(profile.kana_cycle_hotkey(), "Muhenkan"))
                           : parseHotkey("", "Muhenkan");
    // 全角の直接入力の切替キーは、空文字列の場合と、切替に対応しない旧サーバ (フィールドが無い) の場合は無効にする
    fullwidthDirectHotkey_ =
        profile.fullwidth_direct_hotkey().empty()
            ? HotkeySpec{}
            : parseHotkey(profile.fullwidth_direct_hotkey(), "Shift+Muhenkan");
    // 確定取消キーは、フィールド欠落時は既定値を使い、空文字列は無効として扱う
    undoCommitHotkey_ =
        profile.has_undo_commit_hotkey()
            ? (profile.undo_commit_hotkey().empty()
                   ? HotkeySpec{}
                   : parseHotkey(profile.undo_commit_hotkey(), "Control+Alt+U"))
            : parseHotkey("", "Control+Alt+U");
    cachedAutoConvertMode_ = profile.auto_convert_mode();
    cachedAuxTextMode_ = profile.aux_text_mode();
    cachedRightContext_ = profile.zenzai_right_context();
    updateZenzaiProperty(profile.zenzai_enable());
    updateLiveConvertProperty();
    using M = hazkey::config::Profile_AutoConvertMode;
    // サーバ側モードがDISABLEDでないときだけ、記憶中の"ON"モードを更新する
    // DISABLED時 (例: 直前のホットキーで切り替えた直後) は直前の記憶値を保つ
    // これにより、切り替え直したときに正しいモードへ戻せる
    // rememberedOnMode_はconnector上で入力コンテキスト間に共有される
    // アプリケーション間のフォーカス移動をまたいで保持される
    if (cachedAutoConvertMode_ !=
        M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED) {
        server_.rememberedOnMode() = cachedAutoConvertMode_;
    }
    serverProfileLoaded_ = true;
}

void HazkeyState::handleLiveConvertToggle() {
    if (discardIfSecureInput()) {
        return;
    }
    const auto prevMode = cachedAutoConvertMode_;
    auto& sharedRemembered = server_.rememberedOnMode();
    const auto prevRemembered = sharedRemembered;

    cachedAutoConvertMode_ =
        computeNextAutoConvertMode(cachedAutoConvertMode_, sharedRemembered);

    // 失敗時もプロパティを再送出する
    // [ライブ変換]チェックボックスを楽観的に反転したパネルを実際の状態へ戻すため
    const auto configOpt = server_.getServerConfig();
    if (discardIfSecureInput()) {
        return;
    }
    if (!configOpt.has_value() || configOpt->profiles_size() == 0) {
        cachedAutoConvertMode_ = prevMode;
        sharedRemembered = prevRemembered;
        updateLiveConvertProperty();
        return;
    }

    auto config = configOpt.value();
    config.mutable_profiles(0)->set_auto_convert_mode(cachedAutoConvertMode_);
    if (discardIfSecureInput()) {
        return;
    }
    if (!server_.setServerConfig(config)) {
        cachedAutoConvertMode_ = prevMode;
        sharedRemembered = prevRemembered;
        updateLiveConvertProperty();
        return;
    }
    if (discardIfSecureInput()) {
        return;
    }
    updateLiveConvertProperty();

    const std::string composingText = server_.getComposingText(
        hazkey::commands::GetComposingString_CharType_HIRAGANA, preeditText_);
    if (discardIfSecureInput()) {
        return;
    }
    if (composingText.empty()) {
        // 設定保存などでサーバ側の組成が消えた場合、古いpreedit・候補を残さない
        // resetUiKeepPendingCommit()は一時ヒントも消すため、通知はその後に出す
        if (!preeditText_.empty() || !candidates_.empty() || listVisible_) {
            resetUiKeepPendingCommit();
        }
    } else {
        showCandidateList(true);
    }

    // 切り替え用のフィードバックはZenzaiヒントに合わせる
    // 新モードは切り替えオフ時のDISABLED、切り替えオン時の復帰ONモード
    // 組成が空でも表示し、ホットキーだけの押下でも変化を報告する
    using M = hazkey::config::Profile_AutoConvertMode;
    showTransientHint(
        cachedAutoConvertMode_ ==
                M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED
            ? tr("Live conversion disabled")
            : tr("Live conversion enabled"));
}

void HazkeyState::handlePinCandidate(int candidateIndex) {
    using Result = hazkey::commands::AcceptPredictionResult;
    if (discardIfSecureInput()) {
        return;
    }
    if (candidateIndex < 0) {
        showTransientHint(tr("No conversion result to pin is displayed"));
        return;
    }
    const auto outcome = server_.acceptPrediction(candidateIndex);
    if (discardIfSecureInput()) {
        return;
    }
    switch (outcome) {
        case Result::PINNED:
            isClauseBoundaryAdjusting_ = false;
            showPreeditCandidateList();
            break;
        case Result::NEURAL_CONVERSION_DISABLED:
            showTransientHint(tr(
                "Candidates cannot be pinned while neural conversion is disabled"));
            break;
        default:
            showTransientHint(tr("This candidate cannot be pinned"));
            break;
    }
}

void HazkeyState::handleUnpin() {
    if (discardIfSecureInput()) {
        return;
    }
    const std::string pinnedText =
        server_.getComposingHiraganaWithCursor().pinnedText;
    if (discardIfSecureInput() || pinnedText.empty()) {
        return;
    }
    cancelPendingRefresh();
    server_.unpinCandidate();
    if (discardIfSecureInput()) {
        return;
    }
    if (isClauseBoundaryAdjusting_) {
        // [Esc]で入力中の表示へ戻る場合と同じく、境界に置いたカーソルを末尾へ戻す
        server_.moveCursor(1024);
        if (discardIfSecureInput()) {
            return;
        }
        isClauseBoundaryAdjusting_ = false;
    }
    // 途中にカーソルがある一時停止表示は保たれる
    showPreeditCandidateList();
}

void HazkeyState::handleZenzaiToggle() {
    if (discardIfSecureInput()) {
        return;
    }
    const bool wasPinned = pinned_;
    const auto enabled = server_.toggleZenzai();
    if (discardIfSecureInput()) {
        return;
    }
    if (!enabled.has_value()) {
        return;
    }
    // IBusには全パネルが描画するfcitx5のshowCustomInputMethodInformation()相当のポップアップがない
    // 永続プロパティに加え、新状態を一時的なauxヒントで表示する
    // (ibus-rimeのstatus_hint方式)
    updateZenzaiProperty(enabled.value());
    if (wasPinned && !(listVisible_ && cursorIndex_ >= 0) &&
        !isDirectConversionMode_) {
        // 切り替えると固定が外れるため、固定中の表示を作り直す (候補の選択と直接変換の結果は保つ)
        cancelPendingRefresh();
        showPreeditCandidateList();
    }
    showTransientHint(tr(enabled.value() ? "Neural conversion enabled" : "Neural conversion disabled"));
}

void HazkeyState::showTransientHint(const std::string& text) {
    transientHintText_ = text;
    if (hintToken_ != hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
        executor_->cancel(hintToken_);
    }
    // シリアルワーカー上で遅延させる (GLibタイマは使用しない)
    // HazkeyStateはワーカーが所有するため、自動非表示も同じスレッドで実行する
    // ラムダはshared_from_this()を捕捉し、タスク実行中にstateが破棄されないようにする
    auto self = shared_from_this();
    hintToken_ = executor_->submitDelayed(
        [self] {
            self->hintToken_ =
                hazkey::frontend::SerialTaskExecutor::kInvalidToken;
            self->clearTransientHint();
        },
        kTransientHintTimeoutUsec);
    updateAuxiliaryText();
}

void HazkeyState::clearTransientHint() {
    transientHintText_.clear();
    updateAuxiliaryText();
}

void HazkeyState::cancelPendingHint() {
    if (hintToken_ != hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
        executor_->cancel(hintToken_);
        hintToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;
    }
    transientHintText_.clear();
}

void HazkeyState::handleDeleteCandidateLearningData(int globalIndex) {
    if (discardIfSecureInput()) {
        return;
    }
    const auto result = server_.deleteCandidateLearningData(globalIndex);
    if (discardIfSecureInput()) {
        return;
    }
    if (!result.has_value() || result->deleted_count == 0) {
        return;
    }
    if (currentListIsSuggest_) {
        // suggestモードリストはlive_textから再構築する (従来と同じ表示)
        // 先頭候補へ即時フォーカスし、未フォーカスの通常下線表示を経由した二重通知を避ける
        applyCandidateResponse(result->candidates, std::nullopt, true,
                               /*focusFirstCandidate=*/true);
    } else {
        showNonPredictCandidateList(result->candidates, result->hiragana);
    }
}

void HazkeyState::functionKeyHandler(guint keyval) {
    if (discardIfSecureInput()) {
        return;
    }
    switch (keyval) {
        case IBUS_KEY_F6:
            directCharactorConversion(ConversionMode::Hiragana);
            break;
        case IBUS_KEY_F7:
            directCharactorConversion(ConversionMode::KatakanaFullwidth);
            break;
        case IBUS_KEY_F8:
            directCharactorConversion(ConversionMode::KatakanaHalfwidth);
            break;
        case IBUS_KEY_F9:
            directCharactorConversion(ConversionMode::RawFullwidth);
            break;
        case IBUS_KEY_F10:
            directCharactorConversion(ConversionMode::RawHalfwidth);
            break;
        default:
            return;
    }
}

bool HazkeyState::directCharactorConversion(ConversionMode mode) {
    if (discardIfSecureInput()) {
        return false;
    }
    // 遅延リフレッシュを解決する
    // 下の変換はpreeditText_を読むため、解決しないと古い値になる
    flushPendingRefresh();
    if (discardIfSecureInput()) {
        return false;
    }
    const std::string converted =
        server_.getComposingText(charTypeFor(mode), preeditText_);
    if (discardIfSecureInput()) {
        return false;
    }
    // 組成中の変換結果は空にならないため、空は通信失敗またはKANA_CYCLEを知らない旧サーバを表す
    // 表示中の組成と候補を消さずに、キーの消費だけで終える (Fcitx版と同じ)
    if (converted.empty()) {
        return false;
    }
    // 直接変換は組成全体を対象とするため、カーソルを末尾へ戻し、文節境界の調整も終える
    // 戻さないと、[Left]や文節境界の調整で途中にあるカーソルが残り、
    // 続く[BackSpace]が表示上の末尾ではなく途中の文字を削除する
    server_.moveCursor(1024);
    if (discardIfSecureInput()) {
        return false;
    }
    isClauseBoundaryAdjusting_ = false;
    livePreeditIndex_ = -1;
    preeditText_ = converted;
    isDirectConversionMode_ = true;
    // FcitxのsetSimplePreeditHighlighted()に合わせ、文字列全体を選択強調 (IBus 1.5.33未満では全体への下線のみ) し、カーソルは先頭 (0) に置く
    setPreeditHighlighted(converted);
    if (listVisible_ || !candidates_.empty()) {
        candidates_.clear();
        pageSize_ = 0;
        cursorIndex_ = -1;
        listVisible_ = false;
        currentListIsSuggest_ = false;
        clearLookupTable();
    }
    return true;
}

bool HazkeyState::ctrlShortcutHandler(guint keyval) {
    if (discardIfSecureInput()) {
        return false;
    }
    // fcitx5-hazkey-communityのfcitx::HazkeyState::ctrlShortcutHandler()から移植
    // [Ctrl] + [U]はHiragana、[Ctrl] + [I]はKatakanaFullwidth
    // [Ctrl] + [O]はKatakanaHalfwidth、[Ctrl] + [P]はRawFullwidth
    // [Ctrl] + [T]はRawHalfwidth
    // ここに到達するのは、厳密な[Ctrl]組み合わせのみ (isDirectConversionShortcut()参照)
    switch (normalizeHotkeyKeyval(keyval)) {
        case IBUS_KEY_u:
            directCharactorConversion(ConversionMode::Hiragana);
            break;
        case IBUS_KEY_i:
            directCharactorConversion(ConversionMode::KatakanaFullwidth);
            break;
        case IBUS_KEY_o:
            directCharactorConversion(ConversionMode::KatakanaHalfwidth);
            break;
        case IBUS_KEY_p:
            directCharactorConversion(ConversionMode::RawFullwidth);
            break;
        case IBUS_KEY_t:
            directCharactorConversion(ConversionMode::RawHalfwidth);
            break;
        default:
            return false;
    }
    return !discardIfSecureInput();
}

void HazkeyState::moveSegmentBoundary(bool expand) {
    if (discardIfSecureInput()) {
        return;
    }
    const auto result = server_.adjustClauseBoundary(expand ? 1 : -1);
    if (discardIfSecureInput()) {
        return;
    }
    if (!result.has_value()) {
        isClauseBoundaryAdjusting_ = false;
        return;
    }
    isClauseBoundaryAdjusting_ = true;
    showNonPredictCandidateList(result->candidates, result->hiragana);
}

hazkey::commands::GetComposingString::CharType HazkeyState::charTypeFor(
    ConversionMode mode) {
    switch (mode) {
        case ConversionMode::Hiragana:
            return hazkey::commands::GetComposingString_CharType_HIRAGANA;
        case ConversionMode::KatakanaFullwidth:
            return hazkey::commands::GetComposingString_CharType_KATAKANA_FULL;
        case ConversionMode::KatakanaHalfwidth:
            return hazkey::commands::GetComposingString_CharType_KATAKANA_HALF;
        case ConversionMode::RawFullwidth:
            return hazkey::commands::GetComposingString_CharType_ALPHABET_FULL;
        case ConversionMode::RawHalfwidth:
            return hazkey::commands::GetComposingString_CharType_ALPHABET_HALF;
        case ConversionMode::KanaCycle:
            return hazkey::commands::GetComposingString_CharType_KANA_CYCLE;
    }
    return hazkey::commands::GetComposingString_CharType_HIRAGANA;
}

bool HazkeyState::showCandidateList(bool isSuggest, bool focusFirstCandidate) {
    if (discardIfSecureInput()) {
        return false;
    }
    currentListIsSuggest_ = isSuggest;
    // 一時停止するのはライブ変換表示のみ
    // 非予測変換は、showNonPredictCandidateList()ですでにカーソルを末尾へ寄せている
    // または、フォーカス済みの文節境界調整でカーソル内在が正当であるため
    if (isSuggest && showPausedPreeditIfCursorInside()) {
        return false;
    }
    const auto response = server_.getCandidates(isSuggest);
    if (discardIfSecureInput()) {
        return false;
    }
    return applyCandidateResponse(response, std::nullopt, isSuggest,
                                  focusFirstCandidate);
}

void HazkeyState::showPausedRawPreedit(
    const hazkey::frontend::ComposingTextWithCursor& parts) {
    auto validParts = parts;
    validParts.before = makeValidUtf8(validParts.before);
    validParts.onCursor = makeValidUtf8(validParts.onCursor);
    validParts.after = makeValidUtf8(validParts.after);
    const std::string text = hazkey::frontend::composingTextOf(validParts);
    preeditText_ = text;
    shownReading_ = text;
    isDirectConversionMode_ = false;
    // 画面上にlive_textがないため、[Return]は見えない候補ではなく生かなを確定する
    livePreeditIndex_ = -1;
    const glong charLen = g_utf8_strlen(text.c_str(), -1);
    // 一時停止preeditは生かな上にサーバ側の実キャレットを置く
    setPreeditUnderline(text, 0, charLen,
                        static_cast<guint>(hazkey::frontend::caretCharOffset(validParts)));
    if (listVisible_ || !candidates_.empty()) {
        candidates_.clear();
        pageSize_ = 0;
        cursorIndex_ = -1;
        listVisible_ = false;
        clearLookupTable();
    }
}

bool HazkeyState::showPausedPreeditIfCursorInside() {
    if (discardIfSecureInput()) {
        return true;
    }
    const auto parts = server_.getComposingHiraganaWithCursor();
    if (discardIfSecureInput()) {
        return true;
    }
    if (hazkey::frontend::cursorAtEnd(parts)) {
        return false;
    }
    showPausedRawPreedit(parts);
    return true;
}

void HazkeyState::moveComposingCursor(int offset) {
    if (discardIfSecureInput()) {
        return;
    }
    if (offset > 0) {
        const auto current = server_.getComposingHiraganaWithCursor();
        if (discardIfSecureInput()) {
            return;
        }
        if (hazkey::frontend::cursorAtEnd(current)) {
            // 組成末尾での[Right] / [End]には移動先がない
            // 呼び出し側はキーを消費するが、RPCも再描画も行わない
            return;
        }
    }
    if (discardIfSecureInput()) {
        return;
    }
    // 保留リフレッシュは下の同期描画で置き換える
    // 取り消し、描画、リスト非表示は全てこの1ワーカー上でこの順に実行する
    cancelPendingRefresh();
    server_.moveCursor(offset);
    if (discardIfSecureInput()) {
        return;
    }
    // moveCursor()はconnectorキャッシュを無効化するため、この再読込は新しい位置を読む
    // サーバがオフセットをクランプするため、+-1024は安全
    const auto parts = server_.getComposingHiraganaWithCursor();
    if (discardIfSecureInput()) {
        return;
    }
    if (hazkey::frontend::cursorAtEnd(parts)) {
        showPreeditCandidateList();
        return;
    }
    showPausedRawPreedit(parts);
}

void HazkeyState::refreshAfterComposingEdit() {
    if (discardIfSecureInput()) {
        return;
    }
    const auto parts = server_.getComposingHiraganaWithCursor();
    if (discardIfSecureInput()) {
        return;
    }
    if (hazkey::frontend::composingTextOf(parts).empty()) {
        // 全て削除した場合は直ちに初期化し、消した文字の表示や保留を残さない
        cancelPendingRefresh();
        showPreeditCandidateList();
        return;
    }
    if (!hazkey::frontend::cursorAtEnd(parts)) {
        cancelPendingRefresh();
        showPausedRawPreedit(parts);
        return;
    }
    // 表示専用リフレッシュは間引く (scheduleCandidateRefresh()参照)
    scheduleCandidateRefresh(/*isSuggest=*/true);
    if (refreshCoalescer_.hasPending()) {
        showProvisionalPreedit(parts);
    }
}

void HazkeyState::showProvisionalPreedit(
    const hazkey::frontend::ComposingTextWithCursor& parts) {
    const std::string reading = hazkey::frontend::composingTextOf(parts);
    livePreeditIndex_ = -1;
    // 直接変換の表示を終えないと、次の入力で表示中の文字列を直接変換の結果として確定してしまう
    isDirectConversionMode_ = false;
    const auto provisional = hazkey::frontend::provisionalPreedit(
        preeditText_, shownReading_, reading);
    if (!provisional.has_value()) {
        return;
    }
    preeditText_ = *provisional;
    shownReading_ = reading;
    const glong charLen = g_utf8_strlen(preeditText_.c_str(), -1);
    setPreeditUnderline(preeditText_, 0, charLen, static_cast<guint>(charLen),
                        pinnedCharLength(preeditText_, parts.pinnedText));
}

bool HazkeyState::applyCandidateResponse(
    const hazkey::commands::CandidatesResult& response,
    const std::optional<std::string>& fallback, bool isSuggest,
    bool focusFirstCandidate) {
    if (discardIfSecureInput()) {
        return false;
    }
    // 固定中の表記は、候補一覧の行表示とプレエディットの強調に使用する
    // 候補の作成途中で破棄しないよう、候補の取り込み前に取得する
    const auto parts = server_.getComposingHiraganaWithCursor();
    if (discardIfSecureInput()) {
        return false;
    }
    const std::string& currentPinnedText = parts.pinnedText;
    shownReading_ = hazkey::frontend::composingTextOf(parts);
    currentListIsSuggest_ = isSuggest;
    // 組成を表示し直すため、直接変換の表示を終える
    // 終えないと、[BackSpace]等の後の入力が、表示中の変換結果を直接変換の結果として確定してしまう
    isDirectConversionMode_ = false;
    // カーソルの移動のみでは世代を進めない (描画の反映前に続けたクリックも、同じ候補を指すため有効にする)
    ++lookupGeneration_;
    candidates_.clear();
    for (const auto& c : response.candidates()) {
        HazkeyCandidate cand;
        cand.text = makeValidUtf8(c.text());
        cand.displayText =
            hazkey::frontend::candidateDisplayText(cand.text, currentPinnedText);
        cand.subHiragana = makeValidUtf8(c.sub_hiragana());
        cand.hasLearningEntry = c.has_learning_entry();
        cand.isTypoCorrection = c.is_typo_correction();
        candidates_.push_back(std::move(cand));
    }
    pageSize_ = 0;
    const int rawPageSize = static_cast<int>(response.page_size());
    const bool hasCandidates = rawPageSize > 0 && !candidates_.empty();

    // 即時フォーカス要求では、未フォーカスの通常下線表示を送らず、
    // 選択強調のpreeditとフォーカス済み候補テーブルだけを1回ずつ送る
    if (focusFirstCandidate && hasCandidates) {
        livePreeditIndex_ = -1;
        pageSize_ = clampCandidatePageSize(rawPageSize);
        cursorIndex_ = 0;
        listVisible_ = true;
        updateCandidateCursor();
        return true;
    }

    std::string display;
    std::string pinnedText;
    // livePreeditIndex_は、このlive_textがユーザに見えていることを表す
    // レスポンスがindexを持つことを表すわけではない
    // [Return]はその候補を確定するため、実際にlive_textを表示する分岐だけで設定する
    livePreeditIndex_ = -1;
    if (cachedAutoConvertMode_ !=
            hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED &&
        !response.live_text().empty()) {
        display = response.live_text();
        livePreeditIndex_ = response.live_text_index();
        pinnedText = currentPinnedText;
    } else if (fallback.has_value()) {
        display = *fallback;
    } else {
        display = server_.getComposingText(
            hazkey::commands::GetComposingString_CharType_HIRAGANA,
            preeditText_);
        if (discardIfSecureInput()) {
            return false;
        }
    }
    display = makeValidUtf8(display);
    preeditText_ = display;
    const glong charLen = g_utf8_strlen(display.c_str(), -1);
    // 通常下線preeditのカーソルは組成末尾 (Unicode符号点数) に置く
    // 文節境界調整中の非予測表示だけは先頭に置き、予測へ戻ったときはフラグが残っていても末尾にする
    const guint cursorChar =
        (!isSuggest && isClauseBoundaryAdjusting_)
            ? 0u
            : static_cast<guint>(std::max<glong>(0, charLen));
    setPreeditUnderline(display, 0, charLen, cursorChar,
                        pinnedCharLength(display, pinnedText));

    if (hasCandidates) {
        pageSize_ = clampCandidatePageSize(rawPageSize);
        cursorIndex_ = -1;
        listVisible_ = true;
        pushLookupTable();
        return true;
    }
    pageSize_ = 0;
    clearLookupTable();
    cursorIndex_ = -1;
    listVisible_ = false;
    return false;
}

void HazkeyState::showPreeditCandidateList(bool focusFirstCandidate) {
    if (discardIfSecureInput()) {
        return;
    }
    const std::string composingText = server_.getComposingText(
        hazkey::commands::GetComposingString_CharType_HIRAGANA, preeditText_);
    if (discardIfSecureInput()) {
        return;
    }
    if (composingText.empty()) {
        resetState();
        return;
    }
    showCandidateList(true, focusFirstCandidate);
}

/// 候補リフレッシュの間引き
//
// fcitx5-hazkeyのHazkeyState::scheduleCandidateRefresh() / firePendingCandidateRefresh()の写し
// 先頭の即時実行と、後続を最新の1回にまとめる方針は、hazkey-frontend-common/candidate_refresh_coalescer.hを参照
//
// フロントエンド固有なのはタイマ適合層だけ、Fcitx 5はイベントループ上のEventSourceTimeを使用して、IBusは共有SerialTaskExecutorに遅延タスクを積む
// executorを使うことで間引き状態を全て単一ワーカースレッド上に保つ
// これにより、スレッドをまたぐタイマ寿命の危険 (生の`this`を捕捉するGLibタイムアウトソース) を除く
//
// 間引きはinputChar・deleteLeft・deleteRightによる状態変更に続く表示専用リフレッシュのみに適用する
// 対象は入力可能キーと[BackSpace] / [Delete]の処理である
// 候補移動、ページング、文節境界調整、確定、リセットは同期のまま
//
// 以下のメソッドは全て単一ワーカースレッド上で実行するため、ロックは不要
void HazkeyState::scheduleCandidateRefresh(bool isSuggest) {
    pendingRefreshIsSuggest_ = isSuggest;
    const uint64_t nowUsec = coalesceMonotonicNowUsec();

    // 立ち上がりエッジでは、保留がなく前回リフレッシュから静寂期間が1回分過ぎている
    // 遅延なしで即時実行する
    if (refreshCoalescer_.shouldRunImmediately(
            nowUsec, hazkey::frontend::kCandidateRefreshCoalesceUsec)) {
        // 即時実行後に予約済みの遅延タスクを残してはならない
        // onRun()が保留枠を消費するため、古いタスクは重複になる
        // cancel()は実行済みの後でも安全
        if (refreshToken_ != hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
            executor_->cancel(refreshToken_);
            refreshToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;
        }
        refreshCoalescer_.onRun(nowUsec);
        runPendingCandidateRefresh();
        return;
    }

    if (refreshCoalescer_.shouldSchedule(
            nowUsec, hazkey::frontend::kCandidateRefreshCoalesceUsec)) {
        // 保留中の後続要求では予約し直さず、予約済みの1回にまとめる
        // 遅延はcoalescer自身の期限から導き、投入遅延で静寂期間を縮めない
        const uint64_t deadline = refreshCoalescer_.pendingDeadlineUsec();
        const uint64_t delayUsec = deadline > nowUsec ? deadline - nowUsec : 0;
        auto self = shared_from_this();
        refreshToken_ = executor_->submitDelayed(
            [self] {
                self->refreshToken_ =
                    hazkey::frontend::SerialTaskExecutor::kInvalidToken;
                self->firePendingCandidateRefresh();
            },
            delayUsec);
    }
}

void HazkeyState::firePendingCandidateRefresh() {
    const uint64_t nowUsec = coalesceMonotonicNowUsec();
    if (!refreshCoalescer_.shouldFire(nowUsec)) {
        // 防御的処理
        // 遅延タスクは早回りしないはずだが、早回りした場合もリフレッシュを落とさない
        // 残り時間で再予約する
        if (refreshCoalescer_.hasPending()) {
            const uint64_t deadline = refreshCoalescer_.pendingDeadlineUsec();
            const uint64_t remaining = deadline > nowUsec ? deadline - nowUsec : 0;
            auto self = shared_from_this();
            refreshToken_ = executor_->submitDelayed(
                [self] {
                    self->refreshToken_ =
                        hazkey::frontend::SerialTaskExecutor::kInvalidToken;
                    self->firePendingCandidateRefresh();
                },
                remaining == 0 ? 1 : remaining);
        }
        return;
    }
    refreshCoalescer_.onRun(nowUsec);
    runPendingCandidateRefresh();
}

void HazkeyState::runPendingCandidateRefresh(bool focusFirstCandidate) {
    if (discardIfSecureInput()) {
        executingPendingRefresh_ = false;
        return;
    }
    executingPendingRefresh_ = true;
    if (pendingRefreshIsSuggest_) {
        showPreeditCandidateList(focusFirstCandidate);
    } else {
        showNonPredictCandidateList();
    }
    executingPendingRefresh_ = false;
    // 次の静寂期間は、この変換の開始ではなく完了から測る
    // 変換が遅い場合にも同じ
    // onRunFinished()を参照
    refreshCoalescer_.onRunFinished(coalesceMonotonicNowUsec());
}

void HazkeyState::cancelPendingRefresh() {
    if (refreshToken_ != hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
        executor_->cancel(refreshToken_);
        refreshToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;
    }
    // resetPolicy()を使用、onCancel()は使用しない
    // 新しい組成エポックが前のエポックの実行時刻を引き継いではならない
    // 引き継ぐと初回リフレッシュが静寂期間の全体に渡り遅延する
    refreshCoalescer_.resetPolicy();
}

// 保留の間引きリフレッシュを捨てずに即時実行する
// preeditText_を使用する処理 ([Return]確定、直接変換) を、古い表示ではなく最新のサーバ状態に対して実行するためである
//
// これがないと、間引き窓内に遅延した打鍵が確定テキストから抜け落ちる
// 例: [A] [I] [U] [E] [O]の直後に[Return]を押すと、立ち上がりエッジの先頭1文字だけが確定される
void HazkeyState::flushPendingRefresh(bool focusFirstCandidate) {
    if (discardIfSecureInput()) {
        return;
    }
    if (!refreshCoalescer_.hasPending()) {
        return;
    }
    // 予約タスクを先に取り消し、下のonRun()が枠を保持する
    // 古いタスクが後から実行されるのを防ぐ
    if (refreshToken_ != hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
        executor_->cancel(refreshToken_);
        refreshToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;
    }
    const uint64_t nowUsec = coalesceMonotonicNowUsec();
    refreshCoalescer_.onRun(nowUsec);
    runPendingCandidateRefresh(focusFirstCandidate);
}

void HazkeyState::showNonPredictCandidateList() {
    if (discardIfSecureInput()) {
        return;
    }
    // 保留中の遅延suggestリフレッシュが後から実行され、非予測リストを上書きしてはならない
    // coalescer自身の保留リフレッシュ実行中は除く
    // その場合は正当に非予測となることがある
    if (!executingPendingRefresh_) {
        cancelPendingRefresh();
    }
    server_.moveCursor(1024);
    if (discardIfSecureInput()) {
        return;
    }
    isClauseBoundaryAdjusting_ = false;
    showCandidateList(false, /*focusFirstCandidate=*/true);
}

void HazkeyState::showNonPredictCandidateList(
    const hazkey::commands::CandidatesResult& response,
    const std::string& hiragana) {
    if (discardIfSecureInput()) {
        return;
    }
    if (!executingPendingRefresh_) {
        cancelPendingRefresh();
    }
    applyCandidateResponse(response, hiragana, false,
                           /*focusFirstCandidate=*/true);
}

void HazkeyState::focusCandidates() {
    // 遅延表示リフレッシュを先頭候補への即時フォーカス付きで先に解決し、フォーカス後のリストへ全打鍵を反映する
    // 未フォーカスの通常下線表示を経由しないため、同じ応答で末尾→先頭の二重通知にならない
    flushPendingRefresh(/*focusFirstCandidate=*/true);
    if (discardIfSecureInput()) {
        return;
    }
    if (listVisible_ && cursorIndex_ < 0) {
        livePreeditIndex_ = -1;
        cursorIndex_ = 0;
        updateCandidateCursor();
        return;
    }
    if (!listVisible_) {
        // リフレッシュでsuggestリストが消えた
        // フォーカスキーを飲み込まず、非予測変換へフォールバックする
        showNonPredictCandidateList();
    }
}

void HazkeyState::updateCandidateCursor() {
    if (cursorIndex_ < 0 ||
        cursorIndex_ >= static_cast<int>(candidates_.size())) {
        return;
    }
    const HazkeyCandidate& c = candidates_[static_cast<size_t>(cursorIndex_)];
    preeditText_ = makeValidUtf8(c.text + c.subHiragana);
    // Fcitxは、変換対象をハイライト表示する
    // 末尾読みなし候補は文字列全体を対象にする
    // それ以外はc.textだけを対象にし、末尾のsubHiraganaは意図的に素通しにする
    const std::string selection = makeValidUtf8(
        c.subHiragana.empty() ? preeditText_ : c.text);
    const glong selectionLen = g_utf8_strlen(selection.c_str(), -1);
    postUi([text = preeditText_, selectionLen](HazkeyUi& ui) {
        ui.updatePreeditSelection(text, selectionLen);
    });
    pushLookupTable();
}

void HazkeyState::advanceCandidateCursor() {
    if (candidates_.empty()) {
        return;
    }
    if (cursorIndex_ < 0) {
        // 表示済みだが未フォーカスの場合、fcitxのmoveCursor()は暗黙位置から進めない
        // 先頭候補へフォーカスする
        cursorIndex_ = 0;
        updateCandidateCursor();
        return;
    }
    // round=FALSEのibus_lookup_table_cursor_down()を再現する
    // 最終候補まで進み、次は先頭へ戻る
    cursorIndex_ = advanceCursorIndex(cursorIndex_, static_cast<int>(candidates_.size()));
    updateCandidateCursor();
}

void HazkeyState::backCandidateCursor() {
    if (candidates_.empty()) {
        return;
    }
    if (cursorIndex_ < 0) {
        cursorIndex_ = 0;
        updateCandidateCursor();
        return;
    }
    // round=FALSEのibus_lookup_table_cursor_up()を再現する
    // 先頭候補まで戻り、次は末尾へ戻る
    cursorIndex_ = backCursorIndex(cursorIndex_, static_cast<int>(candidates_.size()));
    updateCandidateCursor();
}

void HazkeyState::nextPage() {
    if (pageSize_ <= 0 || candidates_.empty()) {
        return;
    }
    cursorIndex_ = nextPageStart(cursorIndex_, pageSize_, static_cast<int>(candidates_.size()));
    updateCandidateCursor();
}

void HazkeyState::prevPage() {
    if (pageSize_ <= 0 || candidates_.empty()) {
        return;
    }
    cursorIndex_ = prevPageStart(cursorIndex_, pageSize_);
    updateCandidateCursor();
}

// round=FALSEのibus_lookup_table_page_down() / page_up()を純粋に再現する
// 続けて呼び出し側のpageStartを正規化する
// 元コードではpage_downがfalseなら現在のページ先頭に留まる
// それ以外は、新しいカーソルのページ先頭へ移動する
int HazkeyState::nextPageStart(int cursorIndex, int pageSize, int total) {
    if (pageSize <= 0 || total <= 0) {
        return cursorIndex;
    }
    const int cur = cursorIndex >= 0 ? cursorIndex : 0;
    const int page = cur / pageSize;
    const int pageCount = (total + pageSize - 1) / pageSize;
    if (page >= pageCount - 1) {
        return page * pageSize;
    }
    int next = cur + pageSize;
    if (next > total - 1) {
        next = total - 1;
    }
    return (next / pageSize) * pageSize;
}

int HazkeyState::prevPageStart(int cursorIndex, int pageSize) {
    if (pageSize <= 0) {
        return cursorIndex;
    }
    const int cur = cursorIndex >= 0 ? cursorIndex : 0;
    if (cur < pageSize) {
        return 0;
    }
    return ((cur - pageSize) / pageSize) * pageSize;
}

int HazkeyState::advanceCursorIndex(int cursorIndex, int total) {
    if (total <= 0) {
        return cursorIndex;
    }
    if (cursorIndex < 0) {
        return 0;
    }
    return (cursorIndex + 1) % total;
}

int HazkeyState::backCursorIndex(int cursorIndex, int total) {
    if (total <= 0) {
        return cursorIndex;
    }
    if (cursorIndex < 0) {
        return 0;
    }
    return (cursorIndex + total - 1) % total;
}

int HazkeyState::pageLocalToGlobalIndex(int pageSize, int totalSize,
                                        int cursorPos, int localIndex) {
    if (pageSize <= 0 || totalSize <= 0 || cursorPos < 0 ||
        cursorPos >= totalSize || localIndex < 0) {
        return -1;
    }
    const int page = cursorPos / pageSize;
    const int pageStart = page * pageSize;
    const int pageCount = std::min(pageSize, totalSize - pageStart);
    if (localIndex >= pageCount) {
        return -1;
    }
    return pageStart + localIndex;
}

void HazkeyState::selectPageLocalAltDigit(guint keyval, bool flushFirst) {
    // Fcitxの[Alt] + [数字]選択を移植する
    // candidateKeyEvent()は振り分け時のリストから選択する (flushなし)
    // preeditKeyEvent()は先に遅延リフレッシュを解決し、古いリストへの選択を防ぐ
    // どちらも数字が指すページ内の候補を選ぶ
    if (flushFirst) {
        flushPendingRefresh();
    }
    if (!listVisible_ || candidates_.empty() || pageSize_ <= 0) {
        return;
    }
    if (keyval < IBUS_KEY_1 || keyval > IBUS_KEY_9) {
        return;
    }
    // フォーカスなしリストはページ0にいる
    // IBusはカーソルを隠しても候補テーブルのカーソルを0に残す
    // fcitxのフォーカスなしリストも、フォーカスまでは先頭ページにいる
    // フォーカス済みリストはHazkeyCandidateList::setCursorIndexと同様に、現在の全体カーソル位置からページを決める
    const int cursorPos = cursorIndex_ >= 0 ? cursorIndex_ : 0;
    const int local = static_cast<int>(keyval - IBUS_KEY_1);
    const int global = pageLocalToGlobalIndex(
        pageSize_, static_cast<int>(candidates_.size()), cursorPos, local);
    if (global < 0) {
        return;
    }
    cursorIndex_ = global;
    completeCandidate(global);
}

void HazkeyState::completeCandidate(int globalIndex) {
    if (discardIfSecureInput()) {
        return;
    }
    if (globalIndex < 0 ||
        globalIndex >= static_cast<int>(candidates_.size())) {
        return;
    }
    const HazkeyCandidate cand =
        candidates_[static_cast<size_t>(globalIndex)];
    const bool preLiveAvailable = surroundingAvailableForUndo();
    const std::string preLiveText = surroundingText_;
    const int preLiveCursor = static_cast<int>(surroundingCursor_);
    const int preLiveAnchor = static_cast<int>(surroundingAnchor_);
    const auto preUndoBase = surroundingFreeze_.frozen()
                                 ? surroundingFreeze_.undoBaseContext()
                                 : undoMirrorSnapshot();
    const auto result = server_.commitComposition(
        hazkey::commands::COMMIT_CANDIDATE, globalIndex, cand.text);
    if (discardIfSecureInput()) {
        return;
    }
    if (result && !result->is_full_commit()) {
        // 部分確定: 残り組成のZenzai左文脈を更新して次文節の候補へ進む
        updateSurroundingText(cand.text);
        if (discardIfSecureInput()) {
            return;
        }
        hidePreedit();
        commitText(cand.text);
        clearLastCommitWindow();
        isClauseBoundaryAdjusting_ = false;
        showNonPredictCandidateList();
    } else if (result) {
        finishFullCommit(cand.text, preLiveText, preLiveCursor, preLiveAnchor,
                         preLiveAvailable, preUndoBase);
    } else {
        // 通信断・拒否・互換性のない応答では確定RPCを再送せず、選択した候補の表記と残りの読みを1回だけ送出して初期化する
        // 入力した文字を失わず、古い候補をサーバが拒否しても確定不能にしないため
        const std::string fallback = cand.text + cand.subHiragana;
        hidePreedit();
        commitText(fallback);
        surroundingFreeze_.appendCommitted(fallback);
        resetState();
    }
}

void HazkeyState::pushLookupTable() {
    // 候補テーブルは単純なスナップショットからメインループ上だけで構築して送出する
    // ワーカーがIBusLookupTableを所有することはない
    // generationにより、後続のクリックをこの候補の内容へ対応付けられる
    const uint64_t generation = lookupGeneration_;
    if (pageSize_ <= 0 || candidates_.empty()) {
        postUi([generation](HazkeyUi& ui) {
            ui.hideLookupTable(static_cast<int>(generation));
        });
        return;
    }
    std::vector<LookupCandidate> texts;
    texts.reserve(candidates_.size());
    for (const auto& c : candidates_) {
        texts.push_back(LookupCandidate{c.displayText, c.isTypoCorrection});
    }
    const int pageSize = pageSize_;
    const int cursorIndex = cursorIndex_;
    postUi([texts = std::move(texts), pageSize, cursorIndex,
            generation](HazkeyUi& ui) {
        ui.updateLookupTable(texts, pageSize, cursorIndex,
                             static_cast<int>(generation));
    });
}

void HazkeyState::clearLookupTable() {
    const uint64_t generation = ++lookupGeneration_;
    postUi([generation](HazkeyUi& ui) {
        ui.hideLookupTable(static_cast<int>(generation));
    });
}

void HazkeyState::resetUiKeepPendingCommit() {
    // このリセット後に保留中の間引きリフレッシュを実行してはならない
    // フォーカスアウト、disable、enableの経路にも当てはまる
    // Fcitx 5のHazkeyState::reset()に合わせて明示的に取り消す
    cancelPendingRefresh();
    cancelPendingHint();
    isDirectConversionMode_ = false;
    isClauseBoundaryAdjusting_ = false;
    livePreeditIndex_ = -1;
    candidates_.clear();
    pageSize_ = 0;
    cursorIndex_ = -1;
    listVisible_ = false;
    currentListIsSuggest_ = false;
    pinned_ = false;
    preeditText_.clear();
    shownReading_.clear();
    // 確定直後のアプリの周辺テキストは確定を反映しておらず、Kateでは組成中のpreedit混入済みの値のままのことがある
    // 固定内容 (確定文字を含む) を次の組成へ持ち越し、アプリが周辺テキストを報告し直したらライブ値を使う
    surroundingFreeze_.finish(
        capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT) &&
            hasSurroundingText_,
        surroundingText_, static_cast<int>(surroundingCursor_),
        static_cast<int>(surroundingAnchor_));
    // 修復や範囲の補正をした値では持ち越しを捨てない
    if (surroundingValidForUndo_) {
        surroundingFreeze_.observeLive(surroundingText_,
                                       static_cast<int>(surroundingCursor_),
                                       static_cast<int>(surroundingAnchor_));
    }
    clearLookupTable();
    hidePreedit();
    setAuxiliaryText("");
}

void HazkeyState::clearLastCommitWindow() {
    lastCommit_.reset();
    lastCommitPostObserved_ = false;
    if (undoGuard_) {
        std::lock_guard<std::mutex> lock(undoGuard_->mutex);
        undoGuard_->activeUndoWindow.reset();
        undoGuard_->lastCommitPostSeq = 0;
        undoGuard_->lastCommitInvalidated = false;
    }
}

void HazkeyState::resetState() {
    clearLastCommitWindow();
    unconfirmedUndoId_ = 0;
    unconfirmedUndoEpoch_ = 0;
    unconfirmedUndoSurroundingSeq_ = 0;
    unconfirmedUndoWindow_.reset();
    resetUiKeepPendingCommit();
    server_.newComposingText();
    refreshInputModeProperty();
}

bool HazkeyState::surroundingAvailableForUndo() const {
    return capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT) &&
           surroundingValidForUndo_;
}

std::optional<hazkey::frontend::SurroundingSnapshot>
HazkeyState::undoMirrorSnapshot() const {
    if (!surroundingAvailableForUndo() ||
        surroundingCursor_ != surroundingAnchor_) {
        return std::nullopt;
    }
    return hazkey::frontend::SurroundingSnapshot{
        surroundingText_, static_cast<int>(surroundingCursor_)};
}

void HazkeyState::finishFullCommit(
    const std::string& outText, const std::string& preLiveText,
    int preLiveCursor, int preLiveAnchor, bool preLiveAvailable,
    const std::optional<hazkey::frontend::SurroundingSnapshot>& preUndoBase) {
    hidePreedit();
    commitText(outText);
    surroundingFreeze_.appendCommitted(outText);
    resetUiKeepPendingCommit();
    // 全体の確定でサーバはかなへ戻る
    refreshInputModeProperty();
    clearLastCommitWindow();
    if (!secureInputActive() && preLiveAvailable &&
        preLiveCursor == preLiveAnchor && preUndoBase) {
        // 組成開始時に固定し部分確定も積んだ基準を使う (Kate等のpreedit混入や部分確定直後の通知遅延に備える)
        // IBusはクライアントによりUTF-16位置となり得るため非BMP符号点は安全側で拒否する
        lastCommit_ = hazkey::frontend::makeLastCommitWindow(
            preUndoBase->text, preUndoBase->anchor, preUndoBase->anchor,
            outText, /*rejectNonBmp=*/true, preLiveText, preLiveCursor,
            preLiveAnchor);
        if (lastCommit_) {
            lastCommit_->preCommitFrozenContext = *preUndoBase;
            if (undoGuard_) {
                std::lock_guard<std::mutex> lock(undoGuard_->mutex);
                undoGuard_->activeUndoWindow = lastCommit_;
                undoGuard_->lastCommitInvalidated = false;
                undoGuard_->lastCommitPostSeq = 0;
                const std::string& text = undoGuard_->surroundingText;
                const int cursor =
                    static_cast<int>(undoGuard_->surroundingCursor);
                const int anchor =
                    static_cast<int>(undoGuard_->surroundingAnchor);
                // 確定直前の値と同じ (Kate等のpreedit混入) なら確定後の通知とは言えないため観測済みにしない
                if (undoGuard_->surroundingCapable &&
                    undoGuard_->surroundingValid &&
                    hazkey::frontend::matchesPostCommitSurrounding(
                        *lastCommit_, text, cursor, anchor,
                        /*rejectNonBmp=*/true) &&
                    !hazkey::frontend::isStalePreCommitSurrounding(
                        *lastCommit_, text, cursor, anchor)) {
                    undoGuard_->lastCommitPostSeq = undoGuard_->surroundingSeq;
                }
            }
        }
    }
}

bool HazkeyState::undoGuardBoundaryMatches(uint64_t expectedEpoch) const {
    if (!undoGuard_) {
        return true;
    }
    std::lock_guard<std::mutex> lock(undoGuard_->mutex);
    return !undoGuard_->retired && !undoGuard_->secureInput &&
           undoGuard_->boundaryEpoch == expectedEpoch;
}

bool HazkeyState::undoGuardMatches(
    const hazkey::frontend::LastCommitWindow& window,
    std::optional<uint64_t> expectedEpoch,
    std::optional<uint64_t> expectedSurroundingSeq, uint64_t* outEpoch,
    uint64_t* outSurroundingSeq) const {
    if (!undoGuard_) {
        if (outEpoch != nullptr) {
            *outEpoch = 0;
        }
        if (outSurroundingSeq != nullptr) {
            *outSurroundingSeq = 0;
        }
        return true;
    }
    std::lock_guard<std::mutex> lock(undoGuard_->mutex);
    if (outEpoch != nullptr) {
        *outEpoch = undoGuard_->boundaryEpoch;
    }
    if (outSurroundingSeq != nullptr) {
        *outSurroundingSeq = undoGuard_->surroundingSeq;
    }
    if (undoGuard_->retired || undoGuard_->secureInput ||
        undoGuard_->lastCommitInvalidated) {
        return false;
    }
    if (expectedEpoch.has_value() &&
        undoGuard_->boundaryEpoch != *expectedEpoch) {
        return false;
    }
    if (expectedSurroundingSeq.has_value() &&
        undoGuard_->surroundingSeq != *expectedSurroundingSeq) {
        return false;
    }
    if (undoGuard_->lastCommitPostSeq != 0 &&
        undoGuard_->surroundingSeq != undoGuard_->lastCommitPostSeq) {
        return false;
    }
    return undoGuard_->surroundingCapable && undoGuard_->surroundingValid &&
           hazkey::frontend::matchesPostCommitSurrounding(
               window, undoGuard_->surroundingText,
               static_cast<int>(undoGuard_->surroundingCursor),
               static_cast<int>(undoGuard_->surroundingAnchor),
               /*rejectNonBmp=*/true);
}

void HazkeyState::discardRestoredCompositionWithoutUi() {
    cancelPendingRefresh();
    cancelPendingHint();
    isDirectConversionMode_ = false;
    isClauseBoundaryAdjusting_ = false;
    livePreeditIndex_ = -1;
    candidates_.clear();
    pageSize_ = 0;
    cursorIndex_ = -1;
    listVisible_ = false;
    currentListIsSuggest_ = false;
    pinned_ = false;
    preeditText_.clear();
    shownReading_.clear();
    surroundingFreeze_.release();
    clearLastCommitWindow();
    unconfirmedUndoId_ = 0;
    unconfirmedUndoEpoch_ = 0;
    unconfirmedUndoSurroundingSeq_ = 0;
    unconfirmedUndoWindow_.reset();
    server_.newComposingText();
}

void HazkeyState::discardUnappliedUndo(uint64_t undoApplyId) {
    if (undoApplyId == 0 || unconfirmedUndoId_ != undoApplyId ||
        appliedUndoId_.load(std::memory_order_acquire) == undoApplyId) {
        return;
    }
    discardRestoredCompositionWithoutUi();
}

void HazkeyState::reconcileUnappliedUndo() {
    if (unconfirmedUndoId_ == 0) {
        return;
    }
    if (appliedUndoId_.load(std::memory_order_acquire) == unconfirmedUndoId_) {
        unconfirmedUndoId_ = 0;
        unconfirmedUndoEpoch_ = 0;
        unconfirmedUndoSurroundingSeq_ = 0;
        unconfirmedUndoWindow_.reset();
        return;
    }
    if (!unconfirmedUndoWindow_.has_value() ||
        !undoGuardMatches(*unconfirmedUndoWindow_, unconfirmedUndoEpoch_,
                          unconfirmedUndoSurroundingSeq_)) {
        discardRestoredCompositionWithoutUi();
    }
}

bool HazkeyState::handleUndoLastCommit(
    uint64_t* undoApplyIdOut, bool* undoAbortedAfterRpcOut,
    std::optional<uint64_t> acceptedBoundaryEpoch) {
    if (undoApplyIdOut != nullptr) {
        *undoApplyIdOut = 0;
    }
    if (undoAbortedAfterRpcOut != nullptr) {
        *undoAbortedAfterRpcOut = false;
    }
    if (discardIfSecureInput() || !lastCommit_.has_value()) {
        return false;
    }
    const auto window = *lastCommit_;
    uint64_t startEpoch = 0;
    uint64_t startSurroundingSeq = 0;
    if (!undoGuardMatches(window, acceptedBoundaryEpoch, std::nullopt,
                          &startEpoch, &startSurroundingSeq)) {
        bool guardInvalidated = false;
        if (undoGuard_) {
            std::lock_guard<std::mutex> lock(undoGuard_->mutex);
            guardInvalidated = undoGuard_->lastCommitInvalidated ||
                               (acceptedBoundaryEpoch.has_value() &&
                                undoGuard_->boundaryEpoch !=
                                    *acceptedBoundaryEpoch);
        }
        clearLastCommitWindow();
        if (guardInvalidated && undoAbortedAfterRpcOut != nullptr) {
            *undoAbortedAfterRpcOut = true;
        }
        return false;
    }
    const bool liveConvertEnabled =
        cachedAutoConvertMode_ !=
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED;
    const auto res =
        server_.undoLastCommit(window.committedText, liveConvertEnabled);
    if (discardIfSecureInput()) {
        clearLastCommitWindow();
        return false;
    }
    if (!res.has_value() || res->committed_text() != window.committedText ||
        res->delete_code_points() != window.deleteCodePoints) {
        clearLastCommitWindow();
        return false;
    }

    // 適用待ちの間はメインループ側での最終照合に共有ガードを残すため、ワーカー側の窓だけ消費する
    lastCommit_.reset();
    lastCommitPostObserved_ = false;
    // RPC応答待ちの間にカーソル移動 (元位置への復帰を含む)・フォーカス離脱・ケーパビリティ喪失が起きた場合は、
    // 削除も復元表示も行わず、サーバが復元した組成を確定せず破棄する
    if (!undoGuardMatches(window, startEpoch, startSurroundingSeq)) {
        discardRestoredCompositionWithoutUi();
        if (undoAbortedAfterRpcOut != nullptr) {
            *undoAbortedAfterRpcOut = true;
        }
        return false;
    }

    // 削除と復元表示を一括捕捉し、メインループ上の最終照合を通った場合だけ原子的順序で送出する
    std::vector<std::function<void(HazkeyUi&)>> uiBatch;
    struct UiBatchCaptureScope {
        std::vector<std::function<void(HazkeyUi&)>>** slot;
        explicit UiBatchCaptureScope(
            std::vector<std::function<void(HazkeyUi&)>>** target,
            std::vector<std::function<void(HazkeyUi&)>>* batch)
            : slot(target) {
            *slot = batch;
        }
        ~UiBatchCaptureScope() { *slot = nullptr; }
    };
    {
        UiBatchCaptureScope capture(&capturingUiBatch_, &uiBatch);
        const gint deleteOffset = -static_cast<gint>(window.deleteCodePoints);
        const guint deleteCount = static_cast<guint>(window.deleteCodePoints);
        postUi([deleteOffset, deleteCount](HazkeyUi& ui) {
            ui.deleteSurroundingText(deleteOffset, deleteCount);
        });
        surroundingFreeze_.restoreContext(window.preCommitFrozenContext.text,
                                          window.preCommitFrozenContext.anchor);

        hazkey::frontend::ComposingTextWithCursor parts;
        parts.before = res->hiragana_with_cursor().beforecursosr();
        parts.onCursor = res->hiragana_with_cursor().oncursor();
        parts.after = res->hiragana_with_cursor().aftercursor();

        cancelPendingRefresh();
        cancelPendingHint();
        isDirectConversionMode_ = false;
        isClauseBoundaryAdjusting_ = false;
        livePreeditIndex_ = -1;
        candidates_.clear();
        pageSize_ = 0;
        cursorIndex_ = -1;
        listVisible_ = false;
        currentListIsSuggest_ = false;
        clearLookupTable();

        const std::string raw =
            makeValidUtf8(hazkey::frontend::composingTextOf(parts));
        preeditText_ = raw;
        const glong charLen = g_utf8_strlen(raw.c_str(), -1);
        const glong caretChars = g_utf8_strlen(parts.before.c_str(), -1);
        setPreeditUnderline(
            raw, 0, charLen,
            static_cast<guint>(std::clamp<glong>(caretChars, 0, charLen)));

        const bool isNormalMode =
            res->restored_input_mode() ==
            hazkey::commands::CurrentInputModeInfo_InputMode_NORMAL;
        updateInputModeProperty();
        if (liveConvertEnabled && isNormalMode &&
            hazkey::frontend::cursorAtEnd(parts)) {
            const auto suggest = server_.getCandidates(/*isSuggest=*/true);
            if (!discardIfSecureInput() &&
                (!suggest.live_text().empty() ||
                 suggest.candidates_size() > 0)) {
                applyCandidateResponse(suggest, std::nullopt,
                                       /*isSuggest=*/true,
                                       /*focusFirstCandidate=*/false);
            }
        }
        updateAuxiliaryText();
    }

    // サジェストや補助テキスト取得のRPC中に境界または周辺テキスト世代が変わった場合も、UIを一切投稿せず復元組成を破棄する
    if (discardIfSecureInput() ||
        !undoGuardMatches(window, startEpoch, startSurroundingSeq)) {
        discardRestoredCompositionWithoutUi();
        if (undoAbortedAfterRpcOut != nullptr) {
            *undoAbortedAfterRpcOut = true;
        }
        return false;
    }

    const uint64_t undoId = ++nextUndoApplyId_;
    unconfirmedUndoId_ = undoId;
    unconfirmedUndoEpoch_ = startEpoch;
    unconfirmedUndoSurroundingSeq_ = startSurroundingSeq;
    unconfirmedUndoWindow_ = window;

    auto ui = ui_;
    auto state = shared_from_this();
    auto guard = undoGuard_;
    const uint64_t operationEpoch = operationEpoch_;
    hazkey::frontend::postToMainLoop(
        [state, ui, guard, window, startEpoch, startSurroundingSeq, undoId,
         operationEpoch, batch = std::move(uiBatch)]() mutable {
            if (!ui ||
                operationEpoch !=
                    state->contentEpoch_.load(std::memory_order_acquire)) {
                return;
            }
            bool valid = true;
            if (guard) {
                std::lock_guard<std::mutex> lock(guard->mutex);
                valid = !guard->retired && !guard->secureInput &&
                        !guard->lastCommitInvalidated &&
                        guard->boundaryEpoch == startEpoch &&
                        guard->surroundingSeq == startSurroundingSeq &&
                        guard->surroundingCapable && guard->surroundingValid &&
                        hazkey::frontend::matchesPostCommitSurrounding(
                            window, guard->surroundingText,
                            static_cast<int>(guard->surroundingCursor),
                            static_cast<int>(guard->surroundingAnchor),
                            /*rejectNonBmp=*/true);
                if (valid) {
                    guard->activeUndoWindow.reset();
                    guard->lastCommitPostSeq = 0;
                    guard->lastCommitInvalidated = false;
                } else {
                    guard->activeUndoWindow.reset();
                }
            }
            if (!valid) {
                return;
            }
            state->appliedUndoId_.store(undoId, std::memory_order_release);
            for (auto& fn : batch) {
                fn(*ui);
            }
        });
    if (undoApplyIdOut != nullptr) {
        *undoApplyIdOut = undoId;
    }
    return true;
}

void HazkeyState::commitText(const std::string& text) {
    if (discardIfSecureInput()) {
        return;
    }
    postUi([text](HazkeyUi& ui) { ui.commitText(text); });
}

void HazkeyState::hidePreedit() {
    postUi([](HazkeyUi& ui) { ui.hidePreedit(); });
}

void HazkeyState::commitPreedit() {
    // 遅延表示リフレッシュを先に解決する
    // 解決しない場合、最後に同期リフレッシュした古いプレエディットを確定してしまう
    flushPendingRefresh();
    if (!preeditText_.empty()) {
        commitText(preeditText_);
    }
    hidePreedit();
}

void HazkeyState::setPreeditUnderline(const std::string& text, glong startChar,
                                      glong endChar, guint cursorChar,
                                      glong pinnedLen) {
    postUi([text, startChar, endChar, cursorChar, pinnedLen](HazkeyUi& ui) {
        ui.updatePreeditRange(text, startChar, endChar, cursorChar, pinnedLen);
    });
}

void HazkeyState::setPreeditHighlighted(const std::string& text) {
    // FcitxのHazkeyPreedit::setSimplePreeditHighlighted()を再現する
    // 文字列全体をハイライトして選択範囲にし、preeditカーソルは先頭に置く
    postUi([text](HazkeyUi& ui) { ui.updatePreeditHighlighted(text); });
}

void HazkeyState::setAuxiliaryText(const std::string& text) {
    postUi([text](HazkeyUi& ui) { ui.updateAuxiliaryTextPlain(text); });
}

void HazkeyState::setAuxiliaryTextWithCursor(const std::string& auxUp,
                                             glong underlineStart,
                                             glong underlineEnd,
                                             const std::string& auxDown) {
    // 生ひらがなAuxUpは、サーバカーソル下の文字に下線を引く
    // fcitxのonCursorに付けるUnderline TextFormatFlagに対応する
    // (fcitxアダプタのcomposingTextWithCursorToFcitxText()参照)
    //
    // オフセットはUTF-8文字オフセット
    // AuxUpは結合テキストの接頭辞であるため、ずらす必要はない
    postUi([auxUp, underlineStart, underlineEnd, auxDown](HazkeyUi& ui) {
        ui.updateAuxiliaryTextWithCursor(auxUp, underlineStart, underlineEnd,
                                         auxDown);
    });
}

void HazkeyState::updateAuxiliaryText() {
    if (discardIfSecureInput()) {
        return;
    }
    // fcitx5のkeyEvent()末尾を再現する
    // AuxUpは候補リストのフォーカス中に"[n/total]"を表示する
    // それ以外は、組成があればサーバカーソル付きの生ひらがなを表示する
    // (fcitxのsetCandidateCursorAUX / setHiraganaAUX)
    //
    // AuxDownは直接入力モードで"[Direct Input]"、全角の直接入力モードで"[Fullwidth Direct Input]"を表示する
    // 学習データ付きのフォーカス候補では"Deletable"を表示する
    // 組成中は"[Press Tab to Select]"を表示する (fcitxのsetAuxDownText)
    // 直接入力がヒントより優先するのは、fcitxのsetAuxDownText()が先に判定するとおり
    const bool focused =
        listVisible_ && cursorIndex_ >= 0 &&
        cursorIndex_ < static_cast<int>(candidates_.size());

    std::string auxDown;
    const auto inputMode = server_.currentInputMode();
    if (inputMode == hazkey::commands::CurrentInputModeInfo::FULLWIDTH_DIRECT) {
        auxDown = tr("[Fullwidth Direct Input]");
    } else if (inputMode == hazkey::commands::CurrentInputModeInfo::DIRECT) {
        auxDown = tr("[Direct Input]");
    } else if (focused) {
        if (candidates_[static_cast<size_t>(cursorIndex_)].hasLearningEntry) {
            auxDown = tr("Deletable");
        }
    } else if (!preeditText_.empty()) {
        auxDown = tr("[Press Tab to Select]");
    }
    if (discardIfSecureInput()) {
        return;
    }

    // 一時的な切り替えヒントは、Zenzaiまたはライブ変換の切り替えに由来する
    // IBusには他に一時的フィードバックの経路がない (showTransientHint()参照)
    // AuxDownへ重ねることで既存のaux描画経路を再利用する
    // アイドル時の切り替えのように、preeditも直接入力もない場合にもaux枠を表示できる
    // 最新イベントであるため先頭に置く
    if (!transientHintText_.empty()) {
        auxDown = joinAuxiliaryText(transientHintText_, auxDown);
    }

    // 固定中の表記は、補助テキストの表示設定に関わらず先頭に出す
    std::string pinnedText;
    if (focused || !preeditText_.empty()) {
        // この読込はtransportがキャッシュする
        pinnedText = server_.getComposingHiraganaWithCursor().pinnedText;
        if (discardIfSecureInput()) {
            return;
        }
    }
    pinned_ = !pinnedText.empty();
    if (pinned_) {
        auxDown = joinAuxiliaryText(
            "[" + std::string(tr("Pinned")) + ": " + pinnedText + "]", auxDown);
    }

    if (focused) {
        const std::string auxUp = "[" + std::to_string(cursorIndex_ + 1) + "/" +
                                  std::to_string(candidates_.size()) + "]";
        setAuxiliaryTextWithCursor(auxUp, -1, -1, auxDown);
        return;
    }
    if (!preeditText_.empty()) {
        // この読込はtransportがキャッシュする
        // auxTextModeはサーバ側ではなくここで適用する (cachedAuxTextMode_参照)
        // 生ひらがなを隠す設定では、joinAuxiliaryText()が先行空白なしのAuxDown単体になる
        auto parts = server_.getComposingHiraganaWithCursor();
        if (discardIfSecureInput()) {
            return;
        }
        parts.before = makeValidUtf8(parts.before);
        parts.onCursor = makeValidUtf8(parts.onCursor);
        parts.after = makeValidUtf8(parts.after);
        if (!hazkey::frontend::shouldShowAuxText(
                cachedAuxTextMode_, hazkey::frontend::cursorAtEnd(parts))) {
            setAuxiliaryTextWithCursor("", -1, -1, auxDown);
            return;
        }
        const glong beforeChars = g_utf8_strlen(parts.before.c_str(), -1);
        const glong onCursorChars = g_utf8_strlen(parts.onCursor.c_str(), -1);
        setAuxiliaryTextWithCursor(parts.toString(), beforeChars, beforeChars + onCursorChars, auxDown);
        return;
    }
    // 組成中でも直接入力でもない場合は、Fcitxに合わせてAuxUp / AuxDownの両方を消す
    setAuxiliaryText(joinAuxiliaryText("", auxDown));
}

void HazkeyState::registerProperties() {
    // プロパティ (再) 登録の前にサーバプロファイルを読み込む
    // Zenzaiプロパティが保存済み設定を即反映するため
    // 遅延読込は、最初の非リリースキーイベント時まで走らないため、それまでプロパティが古いままになる
    if (!serverProfileLoaded_) {
        loadServerProfile();
    }
    const auto inputMode = server_.currentInputMode();
    shownInputMode_ = inputMode;
    const bool zenzai = cachedZenzaiEnabled_;
    const bool liveConvert =
        cachedAutoConvertMode_ !=
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED;
    postUi([inputMode, zenzai, liveConvert](HazkeyUi& ui) {
        ui.registerProperties(inputMode, zenzai, liveConvert);
    });
}

void HazkeyState::updateInputModeProperty() {
    const auto inputMode = server_.currentInputMode();
    shownInputMode_ = inputMode;
    postUi([inputMode](HazkeyUi& ui) { ui.updateInputModeProperty(inputMode); });
}

void HazkeyState::refreshInputModeProperty() {
    // かな表示中は問い合わせを省き、直接入力の表示中のみ戻りを反映する
    if (shownInputMode_ !=
        hazkey::commands::CurrentInputModeInfo_InputMode_NORMAL) {
        updateInputModeProperty();
    }
}

void HazkeyState::updateZenzaiProperty(bool enabled) {
    cachedZenzaiEnabled_ = enabled;
    postUi([enabled](HazkeyUi& ui) { ui.updateZenzaiProperty(enabled); });
}

void HazkeyState::updateLiveConvertProperty() {
    const bool enabled =
        cachedAutoConvertMode_ !=
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED;
    postUi([enabled](HazkeyUi& ui) { ui.updateLiveConvertProperty(enabled); });
}

void HazkeyState::updateSurroundingText(const std::string& append) {
    if (discardIfSecureInput()) {
        return;
    }
    const auto snapshot = freezeSurroundingText(append);
    server_.setContext(snapshot.text, snapshot.anchor);
}

hazkey::frontend::SurroundingSnapshot HazkeyState::freezeSurroundingText(
    const std::string& append) {
    const bool liveAvailable =
        capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT) &&
        hasSurroundingText_;
    // Kateなどは組成中のpreeditを周囲テキストへ含めて報告し、右文脈へ読みが混入してしまう
    // 組成開始時の周囲テキストを組成が終わるまで使い続ける (固定済みならライブ値は参照されない)
    // 組成開始時に未着の場合は空の内容で固定し、後から届くpreedit混入済みの値を採用しない
    return surroundingFreeze_.resolve(
        liveAvailable ? surroundingText_ : std::string(),
        liveAvailable ? static_cast<int>(surroundingCursor_) : 0,
        liveAvailable ? static_cast<int>(surroundingAnchor_) : 0, append,
        undoMirrorSnapshot());
}

void HazkeyState::markSurroundingTextStale() {
    hasSurroundingText_ = false;
}

void HazkeyState::forgetSurroundingText() {
    surroundingText_.clear();
    surroundingCursor_ = 0;
    surroundingAnchor_ = 0;
    hasSurroundingText_ = false;
    surroundingValidForUndo_ = false;
}

void HazkeyState::focusIn() {
    resetState();
    // フォーカスが移った先では、確定時から持ち越した周辺テキストを使わない
    surroundingFreeze_.release();
    surroundingRequestedSinceFocus_ = false;
    invalidateServerProfile();
    registerProperties();
}

void HazkeyState::focusOut() {
    reset();
}

void HazkeyState::reset() {
    markSurroundingTextStale();
    resetState();
}

void HazkeyState::setSecureInput(bool secure) {
    secureInput_ = secure;
    if (secure) {
        reset();
        forgetSurroundingText();
        surroundingRequestedSinceFocus_ = false;
    }
}

#ifdef HAZKEY_IBUS_TESTING
void HazkeyState::throwOnNextProcessKeyEventForTest() {
    throwNextProcessKeyEventForTest.store(true, std::memory_order_release);
}

void HazkeyState::setFixedCoalesceClockUsecForTest(
    std::optional<uint64_t> nowUsec) {
    if (nowUsec.has_value()) {
        fixedCoalesceClockUsecForTest.store(*nowUsec,
                                            std::memory_order_release);
        fixedCoalesceClockEnabledForTest.store(true,
                                               std::memory_order_release);
    } else {
        fixedCoalesceClockEnabledForTest.store(false,
                                               std::memory_order_release);
    }
}
#endif

bool HazkeyState::discardIfSecureInput() {
    const bool secureRequested =
        secureRequested_.load(std::memory_order_acquire);
    const bool staleOperation =
        operationEpoch_ != contentEpoch_.load(std::memory_order_acquire);
    if (!secureInput_ && !secureRequested && !staleOperation) {
        return false;
    }
    if (secureRequested && !secureInput_) {
        setSecureInput(true);
    } else if (!secureRequested && staleOperation) {
        // 短時間の安全入力切替も含め、切替前の組成は確定せず破棄する
        reset();
    }
    return true;
}

void HazkeyState::enable() {
    resetState();
    surroundingFreeze_.release();
    registerProperties();
    if (!secureInputActive() &&
        capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT)) {
        postUi([](HazkeyUi& ui) { ui.requestSurroundingText(); });
    }
}

void HazkeyState::disable() {
    reset();
}

void HazkeyState::setCapabilities(guint caps) {
    caps_ = caps;
    capsKnown_ = true;
    if (!capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT)) {
        markSurroundingTextStale();
        clearLastCommitWindow();
        reconcileUnappliedUndo();
    }
}

bool HazkeyState::activateProperty(const gchar* propName,
                                   [[maybe_unused]] guint propState) {
    if (discardIfSecureInput()) {
        return false;
    }
    if (g_strcmp0(propName, "InputMode") == 0) {
        // サーバ側の[Shift]単体タップRPC経路を使用する
        // 直接入力モード遷移とキャッシュ無効化はサーバが握り、フロントエンド単独の状態を持たない
        // 先に、shiftPressedAlone_を落とす
        // [Shift]キー押下中なら、その後のリリースは2度目の単体RELEASEではなく、CANCELを送らねばならず、
        // そうしないと合成タップとリリースで2回トグルする
        clearLastCommitWindow();
        shiftPressedAlone_ = false;
        server_.shiftKeyEvent(false);
        server_.shiftKeyEvent(true, true);
        updateInputModeProperty();
        updateAuxiliaryText();
        return true;
    }
    if (g_strcmp0(propName, "Zenzai") == 0) {
        clearLastCommitWindow();
        handleZenzaiToggle();
        return true;
    }
    if (g_strcmp0(propName, "LiveConvert") == 0) {
        // ライブ変換ホットキーと同じ経路:
        // 直前ONモードを記憶して、新モードをサーバへ永続化する
        // 古いプロファイルは先に読み直し (keyEvent同様)、現モード起点でトグルする
        clearLastCommitWindow();
        if (!serverProfileLoaded_ || server_.consumeConfigChanged()) {
            loadServerProfile();
        }
        handleLiveConvertToggle();
        return true;
    }
    return false;
}

void HazkeyState::setCursorLocation(gint x, gint y, gint w, gint h) {
    cursorX_ = x;
    cursorY_ = y;
    cursorW_ = w;
    cursorH_ = h;
}

void HazkeyState::setSurroundingText(const std::string& text, guint cursorIndex,
                                     guint anchorPos) {
    if (secureInputActive()) {
        forgetSurroundingText();
        return;
    }
    surroundingRequestedSinceFocus_ = true;
    const bool rawUtf8Valid = g_utf8_validate(
        text.c_str(), static_cast<gssize>(text.size()), nullptr) != FALSE;
    surroundingText_ = makeValidUtf8(text);
    const glong textLength = g_utf8_strlen(surroundingText_.c_str(), -1);
    const bool rawRangeValid =
        rawUtf8Valid &&
        cursorIndex <= static_cast<guint>(textLength) &&
        anchorPos <= static_cast<guint>(textLength);
    surroundingCursor_ = std::min(cursorIndex, static_cast<guint>(textLength));
    surroundingAnchor_ = std::min(anchorPos, static_cast<guint>(textLength));
    surroundingValidForUndo_ = rawRangeValid;
    // デーモンが転送した値はケーパビリティに依らず写しへ反映する
    if (!capabilityIsAvailable(caps_, capsKnown_, IBUS_CAP_SURROUNDING_TEXT)) {
        markSurroundingTextStale();
        return;
    }
    hasSurroundingText_ = true;
    // 修復や範囲の補正をした値では持ち越しを捨てない
    if (surroundingValidForUndo_) {
        surroundingFreeze_.observeLive(surroundingText_,
                                       static_cast<int>(surroundingCursor_),
                                       static_cast<int>(surroundingAnchor_));
    }
    reconcileUnappliedUndo();
    if (lastCommit_.has_value()) {
        const int liveCursor = static_cast<int>(surroundingCursor_);
        const int liveAnchor = static_cast<int>(surroundingAnchor_);
        if (surroundingValidForUndo_ &&
            hazkey::frontend::matchesPostCommitSurrounding(
                *lastCommit_, surroundingText_, liveCursor, liveAnchor,
                /*rejectNonBmp=*/true)) {
            lastCommitPostObserved_ = true;
        } else {
            const bool matchesPreCommitBase =
                !lastCommitPostObserved_ && surroundingValidForUndo_ &&
                liveCursor == liveAnchor &&
                surroundingText_ == lastCommit_->preCommitFrozenContext.text &&
                liveCursor == lastCommit_->preCommitFrozenContext.anchor;
            const bool isStalePre =
                !lastCommitPostObserved_ && surroundingValidForUndo_ &&
                hazkey::frontend::isStalePreCommitSurrounding(
                    *lastCommit_, surroundingText_, liveCursor, liveAnchor);
            if (!surroundingValidForUndo_ || liveCursor != liveAnchor ||
                lastCommitPostObserved_ ||
                (!isStalePre && !matchesPreCommitBase)) {
                // 確定前通知の再送以外の変化 (カーソル移動・選択・本文変更・不正通知) を観測したら取消窓を失効させる
                clearLastCommitWindow();
            }
        }
    }
}

void HazkeyState::pageUp() {
    flushPendingRefresh();
    prevPage();
    updateAuxiliaryText();
}

void HazkeyState::pageDown() {
    flushPendingRefresh();
    nextPage();
    updateAuxiliaryText();
}

void HazkeyState::cursorUp() {
    flushPendingRefresh();
    backCandidateCursor();
    updateAuxiliaryText();
}

void HazkeyState::cursorDown() {
    flushPendingRefresh();
    advanceCandidateCursor();
    updateAuxiliaryText();
}

void HazkeyState::candidateClickedGlobal(int globalIndex, int generation) {
    if (discardIfSecureInput()) {
        return;
    }
    // クリックはユーザが実際に見た描画に対してメインループ上で解決済み
    // generation不一致はクリック下でリストが変わった意味のため、古い候補へ適用せず捨てる
    if (static_cast<uint64_t>(generation) != lookupGeneration_) {
        return;
    }

    // 未処理の表示リフレッシュが残る前に描画したリストへのクリックは、古い候補を選択して末尾入力を落とす
    // 保留リフレッシュを解決してこの古いクリックは捨て、更新後リストを出して再度クリックしてもらう
    if (refreshCoalescer_.hasPending()) {
        flushPendingRefresh();
        return;
    }
    if (pageSize_ <= 0 || candidates_.empty()) {
        return;
    }
    if (globalIndex < 0 ||
        globalIndex >= static_cast<int>(candidates_.size())) {
        return;
    }
    // クリックは選択のみで、確定は[Enter]か続きの入力で行う
    livePreeditIndex_ = -1;
    cursorIndex_ = globalIndex;
    updateCandidateCursor();
    updateAuxiliaryText();
}

bool HazkeyState::isInputableKey(guint keyval) {
    if (keyval == IBUS_KEY_space) {
        return true;
    }
    if (keyval >= 0x04a1 && keyval <= 0x04df) {
        return true;
    }
    const gunichar ch = ibus_keyval_to_unicode(keyval);
    if (ch == 0 || !g_unichar_validate(ch)) {
        return false;
    }
    if (g_unichar_iscntrl(ch)) {
        return false;
    }
    return true;
}

std::string HazkeyState::utf8FromKeyval(guint keyval) {
    const gunichar ch = ibus_keyval_to_unicode(keyval);
    if (ch == 0 || !g_unichar_validate(ch)) {
        return "";
    }
    char buf[8];
    const int n = g_unichar_to_utf8(ch, buf);
    return std::string(buf, static_cast<size_t>(n));
}

}  // namespace hazkey::ibus
