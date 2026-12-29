#include "hazkey_state.h"
#include <fcitx-utils/event.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <fcitx/candidatelist.h>
#include <fcitx/instance.h>
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "candidate_refresh_coalescer.h"
#include "commands.pb.h"
#include "composing_cursor_view.h"
#include "fcitx-utils/keysym.h"
#include "hazkey_candidate.h"
#include "hazkey_engine.h"
#include "hazkey_server_connector.h"
#include "jis_kana_key.h"
#include "keypad_input.h"
#include "live_convert_mode.h"
#include "surrounding_text_snapshot.h"

namespace fcitx {

namespace {

/** @brief [Ctrl] + [H]を[BackSpace]相当のキーとして判定する */
bool isCtrlHBackspace(const Key& key) {
    return key.check(FcitxKey_H, KeyState::Ctrl);
}

/** @brief 入力コンテキストから読み取ったライブの周辺テキスト */
struct LiveSurroundingText {
    bool available = false;  ///< 周辺テキストに対応し、値が有効か
    std::string text;
    int cursor = 0;          ///< 符号点単位のカーソル位置
    int anchor = 0;          ///< 符号点単位のアンカー位置
};

/** @brief 周辺テキストに対応していて値が有効なら、ライブの周辺テキストを読み取る */
LiveSurroundingText readLiveSurroundingText(InputContext* ic) {
    LiveSurroundingText live;
    live.available =
        ic->capabilityFlags().test(CapabilityFlag::SurroundingText) &&
        ic->surroundingText().isValid();
    if (live.available) {
        const auto& surroundingText = ic->surroundingText();
        live.text = surroundingText.text();
        live.cursor = static_cast<int>(surroundingText.cursor());
        live.anchor = static_cast<int>(surroundingText.anchor());
    }
    return live;
}

/** @brief 選択が無いライブ値を確定取消の基準にする (使えなければ基準を持たない) */
std::optional<hazkey::frontend::SurroundingSnapshot> undoBaseFromLive(
    const LiveSurroundingText& live) {
    if (!live.available || live.cursor != live.anchor) {
        return std::nullopt;
    }
    return hazkey::frontend::SurroundingSnapshot{live.text, live.cursor};
}

/** @brief preeditのカーソル位置を符号点単位へ換算する
 *  @param text preeditの表示文字列
 *  @param bytePos カーソルのバイト位置 (負なら末尾)
 *  @param outCp 換算結果の出力先 (負なら末尾)
 *  @return 文字の境界ならtrue、長さ超過・境界でない・不正なUTF-8ならfalse
 */
bool preeditCursorToCodePoints(const std::string& text, int bytePos,
                               int* outCp) {
    if (bytePos < 0) {
        *outCp = -1;
        return true;
    }
    if (bytePos > static_cast<int>(text.size())) {
        return false;
    }
    int codePoints = 0;
    int offset = 0;
    while (offset < bytePos) {
        const unsigned char lead = static_cast<unsigned char>(text[offset]);
        int length = 1;
        if ((lead & 0x80) == 0x00) {
            length = 1;
        } else if ((lead & 0xE0) == 0xC0) {
            length = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
        } else {
            return false;
        }
        offset += length;
        ++codePoints;
    }
    if (offset != bytePos) {
        return false;
    }
    *outCp = codePoints;
    return true;
}

/** @brief 組成開始時に周辺テキストが未着だった組成の、確定時の補助基準を求める
 *  @param ic 入力コンテキスト
 *  @param live 確定時のライブの周辺テキスト
 *  @param freeze 組成中の周辺テキストの固定状態
 *  @return 補助基準、未着の組成でない・求められない・部分確定を反映していない場合はstd::nullopt
 */
std::optional<hazkey::frontend::SurroundingSnapshot> fallbackUndoBaseFromLive(
    InputContext* ic, const LiveSurroundingText& live,
    const hazkey::frontend::CompositionSurroundingFreeze& freeze) {
    if (!freeze.baseUnarrived()) {
        return std::nullopt;
    }
    const auto& clientPreedit = ic->inputPanel().clientPreedit();
    const std::string preeditText = clientPreedit.toString();
    int preeditCursorCp = -1;
    if (!preeditCursorToCodePoints(preeditText, clientPreedit.cursor(),
                                   &preeditCursorCp)) {
        return std::nullopt;
    }
    auto base = hazkey::frontend::fallbackUndoBase(
        live.available,
        ic->capabilityFlags().test(CapabilityFlag::SurroundingText), live.text,
        live.cursor, live.anchor, preeditText, preeditCursorCp);
    if (base.has_value() && !freeze.fallbackBaseCoversPartialCommits(*base)) {
        return std::nullopt;
    }
    return base;
}

/** @brief アプリケーションのショートカットに使用する修飾キー ([Ctrl]・[Alt]・[Super]) を含むか判定する */
bool hasShortcutModifier(const Key& key) {
    return static_cast<bool>(
        key.states() & KeyStates{KeyState::Ctrl, KeyState::Alt, KeyState::Super});
}

}  // namespace

/** @brief 入力状態を構築する */
HazkeyState::HazkeyState(HazkeyEngine* engine, InputContext* ic)
    : engine_(engine), ic_(ic), preedit_(HazkeyPreedit(ic)) {
    // サーバ側の初期化はフォーカス取得時のactivate() → reset()で行う
    // 入力欄は全て1つの接続を共有するため、ここで送ると、別の入力欄で入力中の組成が消える
}

/** @brief キーイベントが文字入力として扱えるか判定する */
bool HazkeyState::isInputableEvent(const KeyEvent& event) {
    auto key = event.key();
    if (key.check(FcitxKey_space) || key.isSimple()) {
        return true;
    }
    // かな配列での[Ctrl] + [C]等を、かなの入力として扱わない
    if (hasShortcutModifier(key)) {
        return false;
    }
    // 0x04a1から0x04ddはかなキーの範囲
    return Key::keySymToUTF8(key.sym()).size() > 1 ||
           (key.sym() >= 0x04a1 && key.sym() <= 0x04df);
}

/** @brief キーイベントから組成へ入力する文字列を求める */
std::optional<HazkeyState::ComposingInput> HazkeyState::composingInputForEvent(
    const KeyEvent& event) {
    // Key::normalize()は[KP_0]～[KP_9]の[Shift]を除くため、修飾キーの判定には正規化前のキーを使う
    const Key& rawKey = event.rawKey();
    if (isUnmodifiedKeypadCharKey(rawKey)) {
        // テンキーの文字は、半角・全角の設定どおりの文字をキーマップを適用せずに入力する
        // IMEの素通りではstd::nulloptを返し、呼び出し側が確定してからアプリケーションへ渡す
        auto mapped = hazkey::frontend::keypadCharForMode(
            static_cast<uint32_t>(rawKey.sym()), keypadInputMode_);
        if (!mapped.has_value()) {
            return std::nullopt;
        }
        return ComposingInput{std::move(*mapped), /*bypassKeymap=*/true};
    }
    if (isInputableEvent(event)) {
        // Key::normalize()は[Shift]を除く場合があるため、キーの種類の判定にも正規化前のキーを使用する
        // Fcitx 5のキー番号はXKBの番号で、evdevの番号より8大きい
        const uint32_t evdevKeycode =
            rawKey.code() > 8 ? static_cast<uint32_t>(rawKey.code() - 8) : 0;
        return ComposingInput{
            Key::keySymToUTF8(event.key().sym()),
            /*bypassKeymap=*/false,
            hazkey::frontend::jisKanaKeyFor(
                static_cast<uint32_t>(rawKey.sym()), evdevKeycode,
                rawKey.states().test(KeyState::Shift))};
    }
    return std::nullopt;
}

/** @brief IMEを素通りさせるテンキーの文字キーか判定する */
bool HazkeyState::isPassthroughKeypadCharEvent(const KeyEvent& event) const {
    // 半角・全角の設定ではkeypadCharForMode()が文字を返し、IMEの素通りではstd::nulloptを返す
    const Key& rawKey = event.rawKey();
    return isUnmodifiedKeypadCharKey(rawKey) &&
           !hazkey::frontend::keypadCharForMode(
                static_cast<uint32_t>(rawKey.sym()), keypadInputMode_)
                .has_value();
}

/** @brief テンキーの文字キーを渡す前に、表示中の組成または候補を確定して状態を初期化する */
void HazkeyState::commitBeforeKeypadPassthrough(bool completeLivePreedit) {
    // 古いpreeditではなく最新の組成を確定できるよう、保留中の更新を反映する
    flushPendingRefresh();
    preedit_.commitPreedit();
    if (completeLivePreedit && livePreeditIndex_ >= 0) {
        engine_->server().completePrefix(livePreeditIndex_);
    }
    reset();
    // このキーは消費しないため、HazkeyEngine::keyEvent()はプレエディットの更新を通知しない
    // 通知しない場合、確定済みのプレエディットがアプリケーションに残り、フォーカス離脱時に再び確定される
    ic_->updatePreedit();
    // 転送したキーで入力先のカーソルや内容が変化し得るため、確定時から持ち越した周辺テキストを捨てる
    surroundingFreeze_.release();
}

/** @brief 保留中の候補更新を反映してからpreeditを確定する */
void HazkeyState::commitPreedit() {
    // フォーカス解除時に古いpreeditを確定しないよう、保留中の表示更新を先に反映する
    flushPendingRefresh();
    preedit_.commitPreedit();
}

/** @brief 入力モードに応じて、キーイベントを振り分ける */
void HazkeyState::keyEvent(KeyEvent& event) {
    secureInputDiscarded_ = false;
    FCITX_DEBUG() << "HazkeyState keyEvent";

    // 確定取消・候補の固定・解除・全角直接入力切替に使ったキーは解放まで押下・リピートを消費し、アプリケーションへ素通ししない
    if (keyConsumed_) {
        const uint32_t code =
            static_cast<uint32_t>(std::max(0, event.rawKey().code()));
        const bool sameKey =
            (consumedKeyCode_ != 0 && code != 0)
                ? (code == consumedKeyCode_)
                : (consumedKeySym_ != FcitxKey_None &&
                   event.key().sym() == consumedKeySym_);
        if (sameKey) {
            if (event.isRelease()) {
                keyConsumed_ = false;
                consumedKeyCode_ = 0;
                consumedKeySym_ = FcitxKey_None;
            }
            event.filterAndAccept();
            return;
        }
    }

    if (!event.isRelease()) {
        pinNotice_.clear();
    }
    if (!event.isRelease() && event.key().sym() != FcitxKey_Shift_L && event.key().sym() != FcitxKey_Shift_R) {
        shiftPressedAlone_ = false;
    }

    if (!event.isRelease()) {
        if (!serverProfileLoaded_ || engine_->server().consumeConfigChanged()) {
            loadServerProfile();
        }
        if (event.key().check(liveConvertHotkey_)) {
            handleLiveConvertToggle(event);
            event.filterAndAccept();
            return;
        }
        if (event.key().check(zenzaiToggleHotkey_)) {
            handleZenzaiToggle();
            event.filterAndAccept();
            return;
        }
        if (fullwidthDirectHotkey_.isValid() &&
            event.key().check(fullwidthDirectHotkey_) && !isSecureInput()) {
            clearLastCommitWindow();
            engine_->server().toggleFullwidthDirect();
            auto candidateList =
                std::dynamic_pointer_cast<HazkeyCandidateList>(
                    ic_->inputPanel().candidateList());
            updateAuxDownForState(candidateList, !preedit_.text().empty());
            consumeKeyUntilRelease(event);
            return;
        }
        const bool hasActiveComposition =
            !preedit_.text().empty() ||
            ic_->inputPanel().candidateList() != nullptr;
        if (undoCommitHotkey_.isValid() &&
            event.key().check(undoCommitHotkey_) && lastCommit_.has_value() &&
            !hasActiveComposition && !isSecureInput()) {
            // 補助基準の窓は、確定後にアプリケーションから周辺テキストの報告が届くまで成立させない
            // 対応アプリケーションでは、窓を保持してキーをアプリケーションへ渡し、報告の後に押し直してもらう
            if (lastCommitNeedsReport_ &&
                surroundingReportSerial_ == lastCommitReportSerial_) {
                if (ic_->capabilityFlags().test(
                        CapabilityFlag::SurroundingText)) {
                    return;
                }
                clearLastCommitWindow();
                return;
            }
            const auto live = readLiveSurroundingText(ic_);
            if (live.available &&
                hazkey::frontend::matchesPostCommitSurrounding(
                    *lastCommit_, live.text, live.cursor, live.anchor,
                    shouldRejectNonBmpForUndo())) {
                handleUndoLastCommit(event);
            } else if (!live.available || live.cursor != live.anchor ||
                       !hazkey::frontend::isStalePreCommitSurrounding(
                           *lastCommit_, live.text, live.cursor, live.anchor)) {
                // 非対応・選択あり・カーソル位置や内容の変化が確実な場合は取消窓を失効させる
                // 確定前のライブ値のままの未着通知だけは窓を維持する
                clearLastCommitWindow();
            }
            return;
        }
    }

    std::string composingText = engine_->server().getComposingText(
        hazkey::commands::GetComposingString_CharType_HIRAGANA,
        preedit_.text());

    if (event.key().sym() == FcitxKey_Shift_L ||
        event.key().sym() == FcitxKey_Shift_R) {
        if (!event.isRelease()) {
            // [Shift]以外の修飾キーが押下されてない場合を単独押下として扱う
            // キー押下イベントでは[Shift]状態が反映前の値となり、押下状態が空の場合もある
            const KeyStates held =
                event.key().states() &
                (KeyStates(KeyState::SimpleMask) | KeyState::Mod5);
            shiftPressedAlone_ =
                (held == KeyState::Shift) || (held == KeyState::NoState);
            engine_->server().shiftKeyEvent(false);
        } else {
            engine_->server().shiftKeyEvent(true, shiftPressedAlone_);
            shiftPressedAlone_ = false;
        }
        if (composingText == "") {
            setAuxDownText(std::nullopt);
            return;
        }
    }

    auto candidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(
        event.inputContext()->inputPanel().candidateList());

    if (candidateList != nullptr && candidateList->focused() &&
        !event.isRelease()) {
        candidateKeyEvent(event, candidateList);
    } else if (composingText != "" && !event.isRelease()) {
        preeditKeyEvent(event, candidateList);
    } else if (!event.isRelease()) {
        noPreeditKeyEvent(event);
    } else {
        updateAuxDownForState(candidateList, composingText != "");
    }

    if (event.isRelease()) {
        return;
    }

    auto newCandidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(
        ic_->inputPanel().candidateList());
    if (newCandidateList != nullptr && newCandidateList->focused()) {
        setCandidateCursorAUX(newCandidateList);
    } else if (composingText != "") {
        setHiraganaAUX();
    }
}

/** @brief preeditがない状態のキーイベントを処理する */
void HazkeyState::noPreeditKeyEvent(KeyEvent& event) {
    FCITX_DEBUG() << "HazkeyState noPredictKeyEvent";

    auto key = event.key();
    // [Alt] + [Space]等は空白を入力せず、defaultの処理でアプリケーションへ渡す
    auto keysym = hasShortcutModifier(key) ? FcitxKey_None : key.sym();

    switch (keysym) {
        case FcitxKey_space:
            if (key.states() == KeyState::Shift) {
                // 持ち越しを捨てた後でも空白を次の組成の左文脈へ残せるよう、確定前に周辺テキストを固定する
                // サーバへの送信は次の組成の開始時に任せる
                freezeSurroundingText();
                ic_->commitString(" ");
                // 確定直後のアプリケーションの周辺テキストは確定を反映していないため、次の組成の左文脈へ確定文字を残す
                surroundingFreeze_.appendCommitted(" ");
                reset();
            } else {
                // Zenzaiの左文脈を最新に保つ
                updateSurroundingText();
                engine_->server().inputChar(" ");
                const std::string committed = engine_->server().getComposingText(
                    hazkey::commands::GetComposingString_CharType::
                        GetComposingString_CharType_HIRAGANA,
                    "");
                ic_->commitString(committed);
                surroundingFreeze_.appendCommitted(committed);
                reset();
            }
            break;
        default:
            // IMEの素通りのテンキーの文字キーは、入力可能なキーとして扱わずにアプリケーションへ渡す
            if (const auto input = composingInputForEvent(event)) {
                clearLastCommitWindow();
                updateSurroundingText();
                engine_->server().inputChar(input->text, input->bypassKeymap,
                                            input->jisKanaKey);
                // 表示専用の更新を間引き、連続入力時の候補再描画をまとめる
                // 状態を変更するinputCharは同期実行し、遅延させない
                scheduleCandidateRefresh(/*isSuggest=*/true);
                setHiraganaAUX();
            } else if (event.key().isModifier()) {
                // [Ctrl]や[Alt]等の純修飾キー単独押下では取消窓と持ち越し文脈を維持する
                return event.filter();
            } else {
                reset();
                // 転送したキーで入力先のカーソルや内容が変わり得るため、確定時から持ち越した周辺テキストを捨てる
                surroundingFreeze_.release();
                return event.filter();
            }
            break;
    }

    return event.filterAndAccept();
}

/** @brief 組成中のキーイベントを処理する */
void HazkeyState::preeditKeyEvent(
    KeyEvent& event,
    std::shared_ptr<HazkeyCandidateList> PredictCandidateList) {
    FCITX_DEBUG() << "HazkeyState preeditKeyEvent";

    auto key = event.key();
    // [Ctrl] + [H]は[BackSpace]として扱い、下のswitchの[BackSpace]の処理をそのまま使う
    auto keysym = isCtrlHBackspace(key) ? FcitxKey_BackSpace : key.sym();

    // 候補を選択していない時の固定ホットキーは、表示中のライブ変換の結果を固定し、固定中なら後ろへ延ばす
    if (key.check(acceptPredictionHotkey_)) {
        flushPendingRefresh();
        handlePinCandidate(event, livePreeditIndex_);
        if (!pinNotice_.empty()) {
            setAuxDownText(ic_->inputPanel().candidateList() != nullptr &&
                                   engine_->config().showTabToSelect.value()
                               ? std::optional<std::string>(
                                     _("[Press Tab to Select]"))
                               : std::nullopt);
        }
        return;
    }

    // 固定の解除キーは、固定キーの直後でカナ種切替より先に判定する
    if (unpinCandidateHotkey_.isValid() &&
        key.check(unpinCandidateHotkey_)) {
        handleUnpinCandidate(event);
        return;
    }

    // カナ種切替キーは、[F6]～[F10]等の固定キーへ割り当てた場合も優先する
    if (kanaCycleHotkey_.isValid() && key.check(kanaCycleHotkey_)) {
        directCharactorConversion(ConversionMode::KanaCycle);
        return event.filterAndAccept();
    }

    switch (keysym) {
        // テンキーで数値を入力した後に、テンキーの[Enter]でも確定できるようにする
        case FcitxKey_Return:
        case FcitxKey_KP_Enter: {
            // 古いpreeditではなく最新の組成を確定できるよう、保留中の更新を反映する
            flushPendingRefresh();
            const std::string committed = preedit_.commitText();
            const auto preLive = readLiveSurroundingText(ic_);
            const auto preUndoBase = surroundingFreeze_.frozen()
                                         ? surroundingFreeze_.undoBaseContext()
                                         : undoBaseFromLive(preLive);
            const auto fallbackBase =
                fallbackUndoBaseFromLive(ic_, preLive, surroundingFreeze_);
            const auto kind = (livePreeditIndex_ >= 0)
                                  ? hazkey::commands::COMMIT_LIVE
                                  : hazkey::commands::COMMIT_RAW;
            const auto result = engine_->server().commitComposition(
                kind, livePreeditIndex_, committed);
            if (result && result->is_full_commit()) {
                finishFullCommit(committed, preLive.text, preLive.cursor,
                                 preLive.anchor, preLive.available, preUndoBase,
                                 fallbackBase);
            } else if (result) {
                ic_->commitString(committed);
                surroundingFreeze_.appendCommitted(committed);
                clearLastCommitWindow();
                isClauseBoundaryAdjusting_ = false;
                showNonPredictCandidateList(false);
            } else {
                // 確定RPCが失敗した場合は再送せず、表示中の全体文字列を送出して初期化する
                ic_->commitString(committed);
                surroundingFreeze_.appendCommitted(committed);
                reset();
            }
            break;
        }
        case FcitxKey_BackSpace:
            engine_->server().deleteLeft();
            refreshAfterComposingEdit();
            break;
        case FcitxKey_Delete:
            engine_->server().deleteRight();
            refreshAfterComposingEdit();
            break;
        case FcitxKey_F6:
        case FcitxKey_F7:
        case FcitxKey_F8:
        case FcitxKey_F9:
        case FcitxKey_F10:
            functionKeyHandler(event);
            break;
        case FcitxKey_Muhenkan:
            // カナ種切替を別のキーへ割り当てた場合や無効にした場合も、組成中はアプリケーションへ渡さずに消費する
            break;
        case FcitxKey_Escape:
            reset();
            break;
        case FcitxKey_space:
            // [Alt] + [Space]等は変換せず、組成を残したままアプリケーションへ渡す
            if (hasShortcutModifier(key)) {
                return event.filter();
            }
            if (!isDirectConversionMode_ &&
                event.key().states() == KeyState::Shift) {
                // Zenzaiの左文脈を最新に保つ
                updateSurroundingText();
                engine_->server().inputChar(" ");
                refreshAfterComposingEdit();
            } else {
                showNonPredictCandidateList();
            }
            break;
        case FcitxKey_Henkan:
            showNonPredictCandidateList();
            break;
        case FcitxKey_Up:
        case FcitxKey_Down:
        case FcitxKey_Tab:
            if (PredictCandidateList == nullptr) {
                showNonPredictCandidateList();
            } else {
                // フォーカスする候補リストへ全入力を反映して、古い候補の確定による入力欠落を防ぐ
                flushPendingRefresh();
                auto freshList =
                    std::dynamic_pointer_cast<HazkeyCandidateList>(
                        ic_->inputPanel().candidateList());
                if (freshList != nullptr) {
                    freshList->focus();
                    updateCandidateCursor(freshList);
                } else {
                    // 予測候補が消えた場合は、キーを捨てず非予測変換へ切り替える
                    showNonPredictCandidateList();
                }
            }
            break;
        case FcitxKey_Left:
            if (key.states() == KeyState::Shift) {
                showNonPredictCandidateList();
                moveSegmentBoundary(false);
            } else {
                moveComposingCursor(-1);
            }
            break;
        case FcitxKey_Right:
            if (key.states() == KeyState::Shift) {
                showNonPredictCandidateList();
                moveSegmentBoundary(true);
            } else {
                moveComposingCursor(1);
            }
            break;
        // 組成中の[Home]と[End]は常に消費して、アプリケーションではなく組成カーソルを移動する
        // 移動量はサーバ側で制限され、IBus版も同じキーを処理する
        case FcitxKey_Home:
        case FcitxKey_KP_Home:
            moveComposingCursor(-1024);
            break;
        case FcitxKey_End:
        case FcitxKey_KP_End:
            moveComposingCursor(1024);
            break;
        default:
            // 修飾キー付きのテンキーは、テンキー入力の設定に依らずアプリケーションへ渡す
            // [Shift]はテンキーの数字から除かれて正規化されるため、修飾キーはrawKeyで判定する
            if (hasRealKeyModifiers(event.rawKey()) &&
                hazkey::frontend::isKeypadCharKeySym(
                    static_cast<uint32_t>(event.rawKey().sym()))) {
                return event.filter();
            }
            if (event.key().states() == KeyState::Ctrl) {
                ctrlShortcutHandler(event);
            } else if (isAltDigitKeyEvent(event)) {
                if (PredictCandidateList != nullptr) {
                    // 古い候補ではなく、最新のリストから[Alt+数字]で選択する
                    flushPendingRefresh();
                    auto freshList =
                        std::dynamic_pointer_cast<HazkeyCandidateList>(
                            ic_->inputPanel().candidateList());
                    if (freshList != nullptr) {
                        const int localIndex =
                            static_cast<int>(keysym - FcitxKey_1);
                        // 最終ページは、候補数がページサイズに満たないため、実在する候補の範囲で選択する
                        // 範囲外を許すと、選択が失敗しても古いカーソル位置の候補を確定してしまう
                        if (HazkeyCandidateList::pageLocalIndexInRange(
                                freshList->pageSize(), freshList->totalSize(),
                                freshList->currentPage(), localIndex)) {
                            freshList->setCursorIndex(localIndex);
                            candidateCompleteHandler(freshList);
                        }
                    }
                }
            } else if (key.states().test(KeyState::Alt)) {
                // 候補選択以外の[Alt] + [記号]等は、組成を残したままアプリケーションへ渡す
                return event.filter();
            } else if (isPassthroughKeypadCharEvent(event)) {
                // 組成を確定してから、テンキーの文字をアプリケーションへ渡す
                commitBeforeKeypadPassthrough(/*completeLivePreedit=*/true);
                return event.filter();
            } else if (const auto input = composingInputForEvent(event)) {
                std::string committedText;
                if (isDirectConversionMode_) {
                    // 直接変換の結果を確定してから続けて入力する
                    // 候補フォーカス中の継続入力と同じく、確定した文字列を固定済みの周辺テキストへ積む
                    flushPendingRefresh();
                    committedText = preedit_.text();
                    preedit_.commitPreedit();
                    const auto carriedFreeze = surroundingFreeze_;
                    reset();
                    surroundingFreeze_ = carriedFreeze;
                }
                // Zenzaiの左文脈を更新する
                updateSurroundingText(committedText);
                engine_->server().inputChar(input->text, input->bypassKeymap,
                                            input->jisKanaKey);
                refreshAfterComposingEdit();
            }
            break;
    }
    return event.filterAndAccept();
}

/** @brief [Alt] + [数字]による候補選択キーか判定する */
bool HazkeyState::isAltDigitKeyEvent(const KeyEvent& event) {
    auto key = event.key();
    if (key.states() == KeyState::Alt && key.sym() >= FcitxKey_1 &&
        key.sym() <= FcitxKey_9) {
        return true;
    }
    return false;
}

/** @brief 候補リストにフォーカスがある状態のキーイベントを処理する */
void HazkeyState::candidateKeyEvent(
    KeyEvent& event, std::shared_ptr<HazkeyCandidateList> candidateList) {
    FCITX_DEBUG() << "HazkeyState candidateKeyEvent";

    auto key = event.key();
    // [Ctrl] + [H]は[BackSpace]として扱い、下のswitchの[BackSpace]の処理をそのまま使う
    auto keysym = isCtrlHBackspace(key) ? FcitxKey_BackSpace : key.sym();

    // [Ctrl] + [D]等の学習データ削除キーを先に判定する
    // [Ctrl]系キーはswitchのdefault節で処理されるため、この判定を先に行う
    if (key.check(deleteLearningHotkey_)) {
        handleDeleteCandidateLearningData(candidateList);
        return event.filterAndAccept();
    }

    if (key.check(acceptPredictionHotkey_)) {
        return handlePinCandidate(event, candidateList->globalCursorIndex());
    }

    // 固定の解除キーは、固定キーの直後でカナ種切替より先に判定する
    if (unpinCandidateHotkey_.isValid() &&
        key.check(unpinCandidateHotkey_)) {
        handleUnpinCandidate(event);
        return;
    }

    // カナ種切替は、学習データ削除キーと候補の固定・解除キーの後に判定する
    if (kanaCycleHotkey_.isValid() && key.check(kanaCycleHotkey_)) {
        directCharactorConversion(ConversionMode::KanaCycle);
        return event.filterAndAccept();
    }

    // メインキーの数字段でかなを入力する設定では、候補の番号として扱わない (テンキーと直接入力は対象外)
    // JISかなの[Shift] + [0] (「を」) は、keysymが[0]と同じ配列があるため、設定に関係なく候補の番号として扱わない
    const KeySym rawSym = event.rawKey().sym();
    const auto composingInput = composingInputForEvent(event);
    const bool shiftZeroTypesWo =
        jisKanaKeymapEnabled_ && composingInput &&
        composingInput->jisKanaKey ==
            hazkey::commands::InputChar::JIS_KANA_KEY_WO;
    const bool digitRowTypesKana =
        (shiftZeroTypesWo || (kanaDigitRowInput_ && rawSym >= FcitxKey_0 &&
                              rawSym <= FcitxKey_9)) &&
        !engine_->server().currentInputModeIsDirect();

    std::vector<std::string> preedit;
    switch (keysym) {
        case FcitxKey_Right:
            if (key.states() == KeyState::Shift) {
                moveSegmentBoundary(true);
            } else {
                candidateList->nextPage();
                updateCandidateCursor(candidateList);
            }
            break;
        case FcitxKey_Left:
            if (key.states() == KeyState::Shift) {
                moveSegmentBoundary(false);
            } else {
                candidateList->prevPage();
                updateCandidateCursor(candidateList);
            }
            break;
        // テンキーの[Enter]も、[Enter]と同じく選択中の候補を確定する
        case FcitxKey_Return:
        case FcitxKey_KP_Enter:
            candidateCompleteHandler(candidateList);
            break;
        case FcitxKey_Escape:
            if (isClauseBoundaryAdjusting_) {
                showNonPredictCandidateList(false);
                break;
            }
            isClauseBoundaryAdjusting_ = false;
            [[fallthrough]];
        case FcitxKey_BackSpace:
            isClauseBoundaryAdjusting_ = false;
            showPreeditCandidateList();
            break;
        case FcitxKey_space:
        case FcitxKey_Tab:
            if (key.states() == KeyState::Shift) {
                backCandidateCursor(candidateList);
            } else if (key.states() == KeyState::Alt_Shift) {
                // 何もしない
            } else if (key.states() & KeyStates{KeyState::Alt, KeyState::Super}) {
                // [Alt] + [Space]等は候補を移動せず、アプリケーションへ渡す ([Ctrl]付きは候補を移動する)
                return event.filter();
            } else {
                advanceCandidateCursor(candidateList);
            }
            break;
        case FcitxKey_Down:
            advanceCandidateCursor(candidateList);
            break;
        case FcitxKey_Up:
            backCandidateCursor(candidateList);
            break;
        case FcitxKey_F6:
        case FcitxKey_F7:
        case FcitxKey_F8:
        case FcitxKey_F9:
        case FcitxKey_F10:
            functionKeyHandler(event);
            break;
        case FcitxKey_Muhenkan:
            // 組成中と同じく消費して、候補の選択中にアプリケーションへ渡さない
            break;
        case FcitxKey_Shift_L:
        case FcitxKey_Shift_R:

        default:
            if (event.key().states() == KeyState::Ctrl) {
                if (!ctrlShortcutHandler(event)) {
                    return event.filter();
                }
            } else if (isAltDigitKeyEvent(event)) {
                const int localIndex = static_cast<int>(keysym - FcitxKey_1);
                if (HazkeyCandidateList::pageLocalIndexInRange(
                        candidateList->pageSize(), candidateList->totalSize(),
                        candidateList->currentPage(), localIndex)) {
                    candidateList->setCursorIndex(localIndex);
                    candidateCompleteHandler(candidateList);
                }
            } else if (const auto localIndex =
                           digitRowTypesKana
                               ? std::nullopt
                               : candidateDigitPageLocalIndex(event.rawKey())) {
                if (HazkeyCandidateList::pageLocalIndexInRange(
                        candidateList->pageSize(), candidateList->totalSize(),
                        candidateList->currentPage(), *localIndex)) {
                    candidateList->setCursorIndex(*localIndex);
                    if (candidateDigitSelectAndCommit_) {
                        candidateCompleteHandler(candidateList);
                    } else {
                        updateCandidateCursor(candidateList);
                    }
                }
            } else if (!digitRowTypesKana &&
                       key.checkKeyList(defaultSelectionKeys)) {
                const int localIndex = key.keyListIndex(defaultSelectionKeys);
                if (HazkeyCandidateList::pageLocalIndexInRange(
                        candidateList->pageSize(), candidateList->totalSize(),
                        candidateList->currentPage(), localIndex)) {
                    candidateList->setCursorIndex(localIndex);
                    candidateCompleteHandler(candidateList);
                }
            } else if (isPassthroughKeypadCharEvent(event)) {
                // テンキーの[0]～[9]は上の候補番号の判定で処理済みのため、ここへ来るのは数字以外のテンキーの文字キー
                // 選択中の候補を確定してから、テンキーの文字をアプリケーションへ渡す
                // 表示中のpreeditはカーソル位置の候補のため、ライブ変換の候補ではなく選択中の候補をサーバへ通知する
                // 保留中の更新で一覧が差し替わると引数のcandidateListは古いため、反映後の一覧を使用する
                flushPendingRefresh();
                notifySelectedCandidateCommit(
                    engine_->server(),
                    std::dynamic_pointer_cast<HazkeyCandidateList>(
                        ic_->inputPanel().candidateList())
                        .get(),
                    preedit_.text(), currentListIsSuggest_);
                commitBeforeKeypadPassthrough(/*completeLivePreedit=*/false);
                return event.filter();
            } else if (composingInput) {
                // 確定文字列と周辺テキストが遅れないよう保留中の更新を反映する
                flushPendingRefresh();
                auto committedText = preedit_.text();
                // 選択中の候補を学習できるようサーバへも確定を通知する (保留した学習はreset()で確定する)
                notifySelectedCandidateCommit(
                    engine_->server(),
                    std::dynamic_pointer_cast<HazkeyCandidateList>(
                        ic_->inputPanel().candidateList())
                        .get(),
                    committedText, currentListIsSuggest_);
                preedit_.commitPreedit();
                // 確定直後のライブの周辺テキストは更新が遅れ、確定したpreeditを含んだままになる
                // reset()が解除する前の固定内容を戻し、確定文字を積み重ねる
                const auto carriedFreeze = surroundingFreeze_;
                reset();
                surroundingFreeze_ = carriedFreeze;
                // 確定後もZenzaiの左文脈を最新に保つ
                updateSurroundingText(committedText);
                engine_->server().inputChar(composingInput->text,
                                            composingInput->bypassKeymap,
                                            composingInput->jisKanaKey);
                if (composingInput->bypassKeymap) {
                    // テンキーの入力は表示専用の更新を間引き、連続入力時の再描画をまとめる
                    scheduleCandidateRefresh(/*isSuggest=*/true);
                } else {
                    showPreeditCandidateList();
                }
            } else {
                return event.filter();
            }
            break;
    }
    return event.filterAndAccept();
}

/** @brief 処理したキーを、解放まで押下・リピートも含めて消費する */
void HazkeyState::consumeKeyUntilRelease(KeyEvent& event) {
    keyConsumed_ = true;
    consumedKeyCode_ =
        static_cast<uint32_t>(std::max(0, event.rawKey().code()));
    consumedKeySym_ = event.key().sym();
    event.filterAndAccept();
}

/** @brief 候補を先頭の表記として固定する */
void HazkeyState::handlePinCandidate(KeyEvent& event, int candidateIndex) {
    using Result = hazkey::commands::AcceptPredictionResult;
    // 押し続けた時に、固定に続けて解除しないようにする
    consumeKeyUntilRelease(event);
    if (candidateIndex < 0) {
        pinNotice_ = _("No conversion result to pin is displayed");
        return;
    }
    switch (engine_->server().acceptPrediction(candidateIndex)) {
        case Result::PINNED:
            isClauseBoundaryAdjusting_ = false;
            showPreeditCandidateList();
            break;
        case Result::NEURAL_CONVERSION_DISABLED:
            pinNotice_ =
                _("Candidates cannot be pinned while neural conversion is disabled");
            break;
        default:
            pinNotice_ = _("This candidate cannot be pinned");
            break;
    }
}

/** @brief 最後に固定した表記を解除する */
void HazkeyState::handleUnpinCandidate(KeyEvent& event) {
    // 押し続けた時に、続けて解除しないようにする
    consumeKeyUntilRelease(event);
    if (pinnedText().empty()) {
        return;
    }
    cancelPendingRefresh();
    engine_->server().unpinCandidate();
    if (isClauseBoundaryAdjusting_) {
        // 区切りの位置にあるカーソルを末尾へ戻す
        engine_->server().moveCursor(1024);
        isClauseBoundaryAdjusting_ = false;
    }
    // 候補の選択を外して、入力中の表示へ戻す (カーソルが途中なら一時停止表示を保つ)
    showPreeditCandidateList();
}

/** @brief 先頭に固定している表記を返す */
std::string HazkeyState::pinnedText() const {
    if (preedit_.text().empty()) {
        return {};
    }
    return engine_->server().getComposingHiraganaWithCursor().pinnedText;
}

/** @brief 選択候補の先頭文節を確定して、残りの組成を更新する */
void HazkeyState::candidateCompleteHandler(
    std::shared_ptr<HazkeyCandidateList> candidateList) {
    const auto preLive = readLiveSurroundingText(ic_);
    const auto preUndoBase = surroundingFreeze_.frozen()
                                 ? surroundingFreeze_.undoBaseContext()
                                 : undoBaseFromLive(preLive);
    const auto fallbackBase =
        fallbackUndoBaseFromLive(ic_, preLive, surroundingFreeze_);
    const auto dispatch = executeCandidateCommit(
        ic_, engine_->server(), *candidateList, preedit_);
    switch (dispatch.action) {
        case CandidateCommitAction::PartialCommitted:
            // 部分確定では残り組成のZenzai左文脈を更新して次文節の候補へ進む
            updateSurroundingText(dispatch.committedText);
            ic_->commitString(dispatch.committedText);
            clearLastCommitWindow();
            isClauseBoundaryAdjusting_ = false;
            showNonPredictCandidateList(false);
            break;
        case CandidateCommitAction::FullCommitted:
            finishFullCommit(dispatch.committedText, preLive.text,
                             preLive.cursor, preLive.anchor, preLive.available,
                             preUndoBase, fallbackBase);
            break;
        case CandidateCommitAction::FallbackCommitted:
            // executeCandidateCommit内で選択候補と残り読みを1回だけ送出済み
            surroundingFreeze_.appendCommitted(dispatch.committedText);
            reset();
            break;
    }
}

/** @brief 入力先の周辺テキストをサーバへ反映する */
void HazkeyState::updateSurroundingText(std::string appendText) {
    // Kate等のテキストエディタでは、組成中のpreeditを周辺テキストへ含めて報告して、右文脈へ読みが混入してしまう
    // 組成開始時の周辺テキストを組成が終わるまで使用し続ける (固定済みならライブ値は参照されない)
    //
    // 組成開始時に未着の場合は空の内容で固定して、後から届くpreedit混入済みの値を採用しない
    // cursor() / anchor()は符号点単位のため、選択範囲の除去とappendの挿入を行い、符号点単位のアンカーを共通の純関数で求める
    const auto snapshot = freezeSurroundingText(appendText);
    engine_->server().setContext(snapshot.text, snapshot.anchor);
}

/** @brief 入力先の周辺テキストを固定して、サーバへは送らずに送信用の内容を返す */
hazkey::frontend::SurroundingSnapshot HazkeyState::freezeSurroundingText(
    const std::string& appendText) {
    const auto live = readLiveSurroundingText(ic_);
    return surroundingFreeze_.resolve(live.text, live.cursor, live.anchor,
                                      appendText, undoBaseFromLive(live),
                                      live.available);
}

/** @brief サーバプロファイルからホットキーと表示設定を読み込む */
void HazkeyState::loadServerProfile() {
    auto configOpt = engine_->server().getServerConfig();
    if (!configOpt.has_value() || configOpt->profiles_size() == 0) {
        return;  // サーバ未準備のため既定値を維持
    }
    const auto& profile = configOpt->profiles(0);
    const std::string& hotkey = profile.auto_convert_hotkey();
    liveConvertHotkey_ = Key(hotkey.empty() ? "Control+Shift+L" : hotkey);
    const std::string& acceptPredictionHotkey =
        profile.accept_prediction_hotkey();
    acceptPredictionHotkey_ =
        Key(acceptPredictionHotkey.empty() ? "F5" : acceptPredictionHotkey);
    const std::string& zenzaiToggleHotkey = profile.zenzai_toggle_hotkey();
    zenzaiToggleHotkey_ =
        Key(zenzaiToggleHotkey.empty() ? "Control+Alt+Z" : zenzaiToggleHotkey);
    // 学習データ削除キーは入力コンテキストごとに読み込み、設定変更後のコンテキストから反映する
    const std::string& deleteHotkey = profile.delete_learning_hotkey();
    deleteLearningHotkey_ =
        Key(deleteHotkey.empty() ? "Control+D" : deleteHotkey);
    // カナ種切替キーは、フィールドが無い場合 (旧サーバ) に既定値を使い、空文字列の場合は無効にする
    kanaCycleHotkey_ = profile.has_kana_cycle_hotkey()
                           ? Key(profile.kana_cycle_hotkey())
                           : Key("Muhenkan");
    // 全角の直接入力の切替キーは、空文字列の場合と、切替に対応しない旧サーバ (フィールドが無い) の場合は無効にする
    fullwidthDirectHotkey_ = Key(profile.fullwidth_direct_hotkey());
    // 確定取消キーは、欠落時は既定値を使い、空文字列の場合は無効にする
    undoCommitHotkey_ = profile.has_undo_commit_hotkey()
                            ? Key(profile.undo_commit_hotkey())
                            : Key("Control+Alt+U");
    // 固定の解除キーも、欠落時は既定値を使い、空文字列の場合は無効にする
    unpinCandidateHotkey_ = profile.has_unpin_candidate_hotkey()
                                ? Key(profile.unpin_candidate_hotkey())
                                : Key("Shift+F5");
    candidateDigitSelectAndCommit_ = true;
    if (profile.has_candidate_digit_key_action()) {
        switch (profile.candidate_digit_key_action()) {
            case hazkey::config::Profile::CANDIDATE_DIGIT_KEY_ACTION_UNSPECIFIED:
            case hazkey::config::Profile::CANDIDATE_DIGIT_SELECT_AND_COMMIT:
                break;
            case hazkey::config::Profile::CANDIDATE_DIGIT_MOVE_CURSOR:
                candidateDigitSelectAndCommit_ = false;
                break;
            default:
                break;
        }
    }
    // フィールドが無い場合 (旧サーバ)・UNSPECIFIED・未知の値はIMEの素通りとして扱う
    keypadInputMode_ = hazkey::frontend::normalizeKeypadInputMode(profile);
    kanaDigitRowInput_ = hazkey::frontend::kanaDigitRowInputEnabled(profile);
    jisKanaKeymapEnabled_ = hazkey::frontend::jisKanaKeymapEnabled(profile);
    cachedAutoConvertMode_ = profile.auto_convert_mode();
    cachedAuxTextMode_ = profile.aux_text_mode();
    using M = hazkey::config::Profile_AutoConvertMode;
    // サーバのモードが無効以外の場合だけ、復帰用の有効モードを更新する
    // 無効時は直前の値を保持して、再度有効にした時に元のモードへ戻す
    // rememberedOnMode_はコネクタ側で共有され、アプリケーション間のフォーカス移動後も維持される
    if (cachedAutoConvertMode_ !=
        M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED) {
        engine_->server().rememberedOnMode() = cachedAutoConvertMode_;
    }
    serverProfileLoaded_ = true;
}

/** @brief ホットキーでライブ変換モードを切り替える */
void HazkeyState::handleLiveConvertToggle([[maybe_unused]] KeyEvent& event) {
    FCITX_DEBUG() << "HazkeyState handleLiveConvertToggle";

    auto prevMode = cachedAutoConvertMode_;
    auto& sharedRemembered = engine_->server().rememberedOnMode();
    auto prevRemembered = sharedRemembered;

    cachedAutoConvertMode_ = computeNextAutoConvertMode(cachedAutoConvertMode_, sharedRemembered);

    auto configOpt = engine_->server().getServerConfig();
    if (!configOpt.has_value() || configOpt->profiles_size() == 0) {
        FCITX_WARN() << "handleLiveConvertToggle: getServerConfig failed";
        cachedAutoConvertMode_ = prevMode;
        sharedRemembered = prevRemembered;
        return;
    }

    auto config = configOpt.value();
    config.mutable_profiles(0)->set_auto_convert_mode(cachedAutoConvertMode_);

    if (!engine_->server().setServerConfig(config)) {
        FCITX_WARN() << "handleLiveConvertToggle: setServerConfig failed";
        cachedAutoConvertMode_ = prevMode;
        sharedRemembered = prevRemembered;
        return;
    }
    clearLastCommitWindow();

    auto composingText = engine_->server().getComposingText(hazkey::commands::GetComposingString_CharType_HIRAGANA, preedit_.text());
    if (composingText.empty()) {
        // 設定保存などでサーバ側の組成が消えた場合、古いpreedit・候補を残さない
        if (!preedit_.text().empty() ||
            ic_->inputPanel().candidateList() != nullptr) {
            resetUiKeepPendingCommit();
        }
    } else {
        showCandidateList(true);
    }

    // showCandidateList()とresetUiKeepPendingCommit()はinputPanel().reset()でoverlayも消すため、通知はその後に出す
#if defined(HAZKEY_HAS_SHOW_CUSTOM_IM_INFO)
    // 一時通知APIは、Fcitx 5.1.11以降で利用できる
    engine_->instance()->showCustomInputMethodInformation(ic_,
        cachedAutoConvertMode_ ==
                hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED
            ? _("Live conversion disabled")
            : _("Live conversion enabled"));
#else
    // Fcitx 5.1.11未満では切り替えは動作するが一時通知は表示できない
#endif

    ic_->updateUserInterface(
        fcitx::UserInterfaceComponent::InputPanel);
}

/** @brief サーバのニューラル変換設定を切り替える */
void HazkeyState::handleZenzaiToggle() {
    FCITX_DEBUG() << "HazkeyState handleZenzaiToggle";

    const bool wasPinned = !pinnedText().empty();
    const auto enabled = engine_->server().toggleZenzai();
    if (!enabled.has_value()) {
        return;
    }
    clearLastCommitWindow();
    if (wasPinned) {
        // 切り替えると固定が外れるため、固定中の表示を作り直す (候補の選択と直接変換の結果は保つ)
        auto candidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(
            ic_->inputPanel().candidateList());
        if (candidateList != nullptr && candidateList->focused()) {
            setCandidateCursorAUX(candidateList);
        } else if (!isDirectConversionMode_) {
            cancelPendingRefresh();
            showPreeditCandidateList();
            setHiraganaAUX();
        }
    }
#if defined(HAZKEY_HAS_SHOW_CUSTOM_IM_INFO)
    engine_->instance()->showCustomInputMethodInformation(ic_, enabled.value() ? _("Neural conversion enabled") : _("Neural conversion disabled"));
#else
    // Fcitx 5.1.11未満では切り替えは動作するが一時通知は表示できない
#endif
}

/** @brief [Ctrl]系ショートカットを処理する */
bool HazkeyState::ctrlShortcutHandler(KeyEvent& event) {
    auto keysym = event.key().sym();
    switch (keysym) {
        case FcitxKey_u:
        case FcitxKey_U:
            directCharactorConversion(ConversionMode::Hiragana);
            break;
        case FcitxKey_i:
        case FcitxKey_I:
            directCharactorConversion(ConversionMode::KatakanaFullwidth);
            break;
        case FcitxKey_o:
        case FcitxKey_O:
            directCharactorConversion(ConversionMode::KatakanaHalfwidth);
            break;
        case FcitxKey_p:
        case FcitxKey_P:
            directCharactorConversion(ConversionMode::RawFullwidth);
            break;
        case FcitxKey_t:
        case FcitxKey_T:
            directCharactorConversion(ConversionMode::RawHalfwidth);
            break;
        default:
            FCITX_DEBUG() << "HazkeyState ctrlShortcutHandler: unhandled shortcut";
            return false;
    }
    return true;
}

/** @brief ファンクションキーによる直接変換を処理する */
void HazkeyState::functionKeyHandler(KeyEvent& event) {
    auto keysym = event.key().sym();
    switch (keysym) {
        case FcitxKey_F6:
            directCharactorConversion(ConversionMode::Hiragana);
            break;
        case FcitxKey_F7:
            directCharactorConversion(ConversionMode::KatakanaFullwidth);
            break;
        case FcitxKey_F8:
            directCharactorConversion(ConversionMode::KatakanaHalfwidth);
            break;
        case FcitxKey_F9:
            directCharactorConversion(ConversionMode::RawFullwidth);
            break;
        case FcitxKey_F10:
            directCharactorConversion(ConversionMode::RawHalfwidth);
            break;
        default:
            FCITX_ERROR() << "functionKeyHandler: unhandled key code";
            return;
    }
}

/** @brief 組成文字列を指定した文字種へ直接変換する */
bool HazkeyState::directCharactorConversion(ConversionMode mode) {
    // 変換元のpreeditが古くならないよう保留中の更新を先に反映する
    flushPendingRefresh();
    std::string converted;
    // TODO: プログラム全体でprotobuf型を使用する
    switch (mode) {
        case ConversionMode::Hiragana:
            converted = engine_->server().getComposingText(
                hazkey::commands::GetComposingString_CharType_HIRAGANA,
                preedit_.text());
            break;
        case ConversionMode::KatakanaFullwidth:
            converted = engine_->server().getComposingText(
                hazkey::commands::GetComposingString_CharType_KATAKANA_FULL,
                preedit_.text());
            break;
        case ConversionMode::KatakanaHalfwidth:
            converted = engine_->server().getComposingText(
                hazkey::commands::GetComposingString_CharType_KATAKANA_HALF,
                preedit_.text());
            break;
        case ConversionMode::RawFullwidth:
            converted = engine_->server().getComposingText(
                hazkey::commands::GetComposingString_CharType_ALPHABET_FULL,
                preedit_.text());
            break;
        case ConversionMode::RawHalfwidth:
            converted = engine_->server().getComposingText(
                hazkey::commands::GetComposingString_CharType_ALPHABET_HALF,
                preedit_.text());
            break;
        case ConversionMode::KanaCycle:
            converted = engine_->server().getComposingText(
                hazkey::commands::GetComposingString_CharType_KANA_CYCLE,
                preedit_.text());
            break;
    }
    // 組成中の変換結果は空にならないため、空は通信失敗またはKANA_CYCLEを知らない旧サーバを表す
    // 表示中の組成と候補を消さずに、キーの消費だけで終える
    if (converted.empty()) {
        return false;
    }
    // 直接変換は組成全体を対象とするため、カーソルを末尾へ戻し、文節境界の調整も終える
    // 戻さないと、[Left]や文節境界の調整で途中にあるカーソルが残り、
    // 続く[BackSpace]が表示上の末尾ではなく途中の文字を削除する
    engine_->server().moveCursor(1024);
    isClauseBoundaryAdjusting_ = false;
    preedit_.setSimplePreeditHighlighted(converted);
    livePreeditIndex_ = -1;
    isDirectConversionMode_ = true;
    auto candidateList = ic_->inputPanel().candidateList();
    if (candidateList) {
        ic_->inputPanel().setCandidateList(nullptr);
        setAuxDownText(std::nullopt);
    }
    return true;
}

/** @brief サーバから候補を取得して入力パネルへ設定する */
bool HazkeyState::showCandidateList(bool isSuggest) {
    currentListIsSuggest_ = isSuggest;
    // キャレット位置で一時停止するのはライブ変換表示のみ
    // 非予測変換ではカーソルを末尾へ移動済み、または、文節境界調整中のため現在位置を維持する
    if (isSuggest && showPausedPreeditIfCursorInside()) {
        return false;
    }
    auto response = engine_->server().getCandidates(isSuggest);
    return showCandidateList(response);
}

/** @brief 変換を一時停止して、生かなとキャレットを表示する */
void HazkeyState::showPausedRawPreedit(
    const hazkey::frontend::ComposingTextWithCursor& parts) {
    ic_->inputPanel().reset();
    isDirectConversionMode_ = false;
    preedit_.setRawPreeditWithCaret(hazkey::frontend::composingTextOf(parts), static_cast<int>(hazkey::frontend::caretByteOffset(parts)));
    shownReading_ = hazkey::frontend::composingTextOf(parts);
    // ライブ変換結果を表示していないため、[Return]では見えていない候補ではなく、生かなを確定する
    livePreeditIndex_ = -1;
    // inputPanel().reset()で消えた直接入力表示を復元する
    // 候補リストがないため[Tab]選択の案内は表示しない
    setAuxDownText(std::nullopt);
}

/** @brief キャレットが末尾以外なら、一時停止表示へ切り替える */
bool HazkeyState::showPausedPreeditIfCursorInside() {
    const auto parts = engine_->server().getComposingHiraganaWithCursor();
    if (hazkey::frontend::cursorAtEnd(parts)) {
        return false;
    }
    showPausedRawPreedit(parts);
    return true;
}

/** @brief 組成カーソルを移動して、位置に応じた表示へ更新する */
void HazkeyState::moveComposingCursor(int offset) {
    if (offset > 0 && hazkey::frontend::cursorAtEnd(
                          engine_->server().getComposingHiraganaWithCursor())) {
        // 組成末尾で[Right]または[End]を押下しても移動先がない
        // 呼び出し元でキーは消費するが、RPCと再描画は行わない
        return;
    }
    // 以下の同期描画で置き換えるため、保留中の更新を取り消す
    cancelPendingRefresh();
    engine_->server().moveCursor(offset);
    // moveCursor()でコネクタのキャッシュが無効になるため、再取得で新しい位置を得る
    // オフセットはサーバ側で制限されるため±1024を指定できる
    const auto parts = engine_->server().getComposingHiraganaWithCursor();
    if (hazkey::frontend::cursorAtEnd(parts)) {
        showPreeditCandidateList();
        return;
    }
    showPausedRawPreedit(parts);
}

/** @brief 組成編集後にライブ変換または一時停止表示を更新する */
void HazkeyState::refreshAfterComposingEdit() {
    const auto parts = engine_->server().getComposingHiraganaWithCursor();
    if (!hazkey::frontend::cursorAtEnd(parts)) {
        cancelPendingRefresh();
        showPausedRawPreedit(parts);
        return;
    }
    if (hazkey::frontend::composingTextOf(parts).empty()) {
        // 全て削除した時は、消した文字の表示や保留を残さないよう直ちに同期でリセットする
        cancelPendingRefresh();
        showPreeditCandidateList();
        return;
    }
    // 表示専用の更新を間引き、連続入力時の候補再描画をまとめる
    scheduleCandidateRefresh(/*isSuggest=*/true);
    if (coalescer_.hasPending()) {
        showProvisionalPreedit(parts);
    }
}

/** @brief 保留中の候補更新を待機せず、入力・削除した内容をプレエディットへ反映する */
void HazkeyState::showProvisionalPreedit(
    const hazkey::frontend::ComposingTextWithCursor& parts) {
    // フォーカス離脱時は、Fcitx本体かクライアントがdeactivate()より前に表示中のプレエディットを確定する
    // 保留中の文字が欠けないよう、プレエディットのみを先に更新する
    const std::string reading = hazkey::frontend::composingTextOf(parts);
    const auto provisional = hazkey::frontend::provisionalPreedit(
        preedit_.text(), shownReading_, reading);
    if (provisional.has_value()) {
        preedit_.setSimplePreedit(*provisional, parts.pinnedText);
        shownReading_ = reading;
    }
    livePreeditIndex_ = -1;
    // 直接変換の表示を終える (終えないと、次の文字入力が表示中の文字列を直接変換の結果として確定する)
    isDirectConversionMode_ = false;
}

/** @brief 応答済み候補を入力パネルへ設定する */
bool HazkeyState::showCandidateList(
    const hazkey::commands::CandidatesResult& response,
    std::optional<std::string> fallbackPreedit) {
    FCITX_DEBUG() << "HazkeyState showCandidateList";

    const auto parts = engine_->server().getComposingHiraganaWithCursor();
    auto candidateResult = std::make_unique<HazkeyCandidateList>(
        response.candidates(), parts.pinnedText);

    candidateResult->setSelectionHandler([this](int globalIndex) {
        // 一覧を作り直すとこのラムダも破棄されるため、通知先は先に控える
        auto* ic = ic_;
        if (isSecureInput()) {
            // 候補の表示中に秘匿入力欄へ変わった場合は、組成を再描画せずに破棄する
            discardForSecureInput();
        } else if (coalescer_.hasPending()) {
            // 更新前の候補クリックで古い候補を選択すると、その確定で後続入力が失われる
            // 更新を反映してクリックを無効にして、新しい候補リストを表示して選び直せるようにする
            flushPendingRefresh();
        } else {
            // クリックは選択のみで、確定は[Enter]か続きの入力で行う
            // ここでは一覧を作り直さない (仮想キーボードは一覧を生ポインタで扱う)
            auto candidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(ic->inputPanel().candidateList());
            if (candidateList != nullptr && candidateList->globalCursorIndex() == globalIndex) {
                updateCandidateCursor(candidateList);
            }
        }
        // この処理は、HazkeyEngine::keyEvent()の外で実行されるため、更新後の表示を明示的に通知する
        // 通知しないと古い表示が残り、次のクリックが誤った候補を指す可能性がある
        ic->updatePreedit();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    });
    candidateResult->setPagingHandler([this]() {
        // ここでは一覧を作り直さない (flushPendingRefresh()・reset()・showCandidateList()等を呼ばない)
        // 仮想キーボードは一覧を生ポインタで扱うため、使用中の一覧が解放される
        auto candidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(ic_->inputPanel().candidateList());
        if (candidateList != nullptr) {
            updateCandidateCursor(candidateList);
            ic_->updatePreedit();
        }
    });

    candidateResult->setSelectionKey(defaultSelectionKeys);

    ic_->inputPanel().reset();
    // 組成を表示し直すため、直接変換の表示を終える
    // 終えないと、[BackSpace]等の後の入力が、表示中の変換結果を直接変換の結果として確定してしまう
    isDirectConversionMode_ = false;
    shownReading_ = hazkey::frontend::composingTextOf(parts);

    if (cachedAutoConvertMode_ != hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED && !response.live_text().empty()) {
        // ライブ変換が有効で結果がある場合は、変換結果を表示する
        // 非予測候補の表示は、この後で選択中の候補の強調表示に置き換わる
        preedit_.setSimplePreedit(
            response.live_text(),
            currentListIsSuggest_ ? parts.pinnedText : std::string());
        // livePreeditIndex_は応答に番号があるかではなく、表示中のlive_textの候補番号を表す
        // [Return]でその候補を確定するため、変換結果を表示する場合だけ設定する
        livePreeditIndex_ = response.live_text_index();
    } else if (fallbackPreedit != std::nullopt) {
        preedit_.setSimplePreedit(*fallbackPreedit);
        livePreeditIndex_ = -1;
    } else {
        // ライブ変換が無効、または、結果がない場合はひらがなのpreeditを表示する
        auto hiragana = engine_->server().getComposingText(
            hazkey::commands::GetComposingString_CharType_HIRAGANA,
            preedit_.text());
        preedit_.setSimplePreedit(hiragana);
        livePreeditIndex_ = -1;
    }

    const bool hasCandidates =
        response.page_size() > 0 && response.candidates_size() > 0;
    if (hasCandidates) {
        ic_->inputPanel().setCandidateList(std::move(candidateResult));
        auto newFcitxCandidateList =
            std::dynamic_pointer_cast<HazkeyCandidateList>(
                ic_->inputPanel().candidateList());
        // 候補がある場合はpage_size()が正のため、選択キー数を上限として制限する
        // サーバ側でも候補数は1〜10に正規化される
        int pageSize = std::min(static_cast<size_t>(response.page_size()), defaultSelectionKeys.size());
        newFcitxCandidateList->setPageSize(pageSize);
    }

    // 候補リストを表示した場合はtrue
    return hasCandidates;
}

/** @brief 非予測変換候補を取得して表示する */
void HazkeyState::showNonPredictCandidateList(bool preserveTarget) {
    // 保留中の予測更新が後から実行されて、非予測候補を上書きしないようにする
    // 間引き器自身が更新を実行中の場合は、その更新を許可する
    if (!executingPendingRefresh_) {
        cancelPendingRefresh();
    }
    if (!preserveTarget) {
        engine_->server().moveCursor(1024);
        isClauseBoundaryAdjusting_ = false;
    }
    if (!showCandidateList(false)) {
        return;
    }

    livePreeditIndex_ = -1;

    // 先頭候補はpreedit全体の変換結果であるため、preedit全体を強調表示する
    auto currentPreedit = preedit_.text();
    preedit_.setSimplePreeditHighlighted(currentPreedit);

    auto newCandidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(ic_->inputPanel().candidateList());
    newCandidateList->focus();
    updateCandidateCursor(newCandidateList);
    setCandidateCursorAUX(std::static_pointer_cast<HazkeyCandidateList>(newCandidateList));
}

/** @brief 応答済みの非予測候補を表示する */
void HazkeyState::showNonPredictCandidateList(
    const hazkey::commands::CandidatesResult& response,
    const std::string& hiragana) {
    if (!executingPendingRefresh_) {
        cancelPendingRefresh();
    }
    currentListIsSuggest_ = false;
    if (!showCandidateList(response, hiragana)) {
        return;
    }

    livePreeditIndex_ = -1;

    preedit_.setSimplePreeditHighlighted(hiragana);

    auto newCandidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(ic_->inputPanel().candidateList());
    newCandidateList->focus();
    updateCandidateCursor(newCandidateList);
    setCandidateCursorAUX(std::static_pointer_cast<HazkeyCandidateList>(newCandidateList));
}

/** @brief 予測候補リストを取得して表示する */
void HazkeyState::showPreeditCandidateList() {
    if (engine_->server().getComposingText(hazkey::commands::GetComposingString_CharType_HIRAGANA, preedit_.text()).size() <= 0) {
        reset();
        return;
    }

    if (showCandidateList(true) && engine_->config().showTabToSelect.value()) {
        setAuxDownText(std::string(_("[Press Tab to Select]")));
    } else {
        setAuxDownText(std::nullopt);
    }
}

/** @brief 表示専用候補更新を間引いて、実行または予約する
 *  @param isSuggest 予測候補の更新ならtrue
 */
// 表示更新の間引きは、同一の読み取りをまとめるクライアント側RPCキャッシュより上位で動作する
// RPCキャッシュは、組成中の同一読み取りを再利用して、状態変更RPCで無効化される
// 間引き器は、候補取得を呼び出す頻度を抑え、短時間に発生した表示更新をまとめる
//
// 間引きは先行エッジ方式で、入力や削除が連続する時の最初の更新は同期実行する
// 前回の更新から静穏期間内に続いた入力や削除の更新を遅延し、最初の保留から30ms後の1度の更新へまとめる
// 遅延更新も通常と同じ候補取得経路を通るため、RPCキャッシュと併用できる
// 入力や削除等の状態変更RPCは、間引き器を通さず同期実行する
//
// キーイベントとタイマコールバックは、Fcitx 5のイベントループ上で実行される
// そのため、ここで管理する状態にロックは不要
void HazkeyState::scheduleCandidateRefresh(bool isSuggest) {
    pendingRefreshIsSuggest_ = isSuggest;
    const uint64_t nowUsec = now(CLOCK_MONOTONIC);

    // 保留更新がなく、前回の更新から静穏期間が過ぎていれば、遅延を加えず直ちに実行する
    // この経路は、キーイベント処理から呼ばれるため、復帰後にエンジンが表示を通知する
    if (coalescer_.shouldRunImmediately(nowUsec,
                                        hazkey::frontend::kCandidateRefreshCoalesceUsec)) {
        // 即時実行で保留枠を消費するため、古いタイマも取り消す
        refreshTimer_.reset();
        coalescer_.onRun(nowUsec);
        runPendingCandidateRefresh();
        return;
    }

    if (coalescer_.shouldSchedule(nowUsec, hazkey::frontend::kCandidateRefreshCoalesceUsec)) {
        // 保留中の後続要求ではタイマを設定し直さない
        // 精度に0を渡すと、sd-eventは250msの遅れを許容し、長押し中に期限を過ぎてもコールバックが呼ばれない
        constexpr uint64_t kTimerAccuracyUsec = 1;
        refreshTimer_ = engine_->instance()->eventLoop().addTimeEvent(
            CLOCK_MONOTONIC, coalescer_.pendingDeadlineUsec(), kTimerAccuracyUsec,
            [this](EventSourceTime*, uint64_t) {
                firePendingCandidateRefresh();
                return true;
            });
    }
}

/** @brief タイマから期限到来した候補更新を実行する */
void HazkeyState::firePendingCandidateRefresh() {
    // libuvのイベントループでは、タイマのコールバックが期限より早く呼ばれる場合がある
    // 後続の要求はタイマを設定し直さないため、期限前でも保留があれば実行する
    if (!coalescer_.hasPending()) {
        return;
    }
    if (isSecureInput()) {
        // 保留中に秘匿入力欄へ変わった場合は、組成を再描画せずに破棄する
        discardForSecureInput();
    } else {
        coalescer_.onRun(now(CLOCK_MONOTONIC));
        runPendingCandidateRefresh();
    }
    // タイマ経由ではキーイベント処理後の自動通知がないため、更新後の表示を明示的に通知する
    ic_->updatePreedit();
    ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
}

/** @brief 最新の予約候補更新を実行する */
void HazkeyState::runPendingCandidateRefresh() {
    executingPendingRefresh_ = true;
    if (pendingRefreshIsSuggest_) {
        showPreeditCandidateList();
    } else {
        showNonPredictCandidateList(/*preserveTarget=*/ true);
    }
    executingPendingRefresh_ = false;
    // 次の静穏期間は変換開始時ではなく、完了時から計測する
    coalescer_.onRunFinished(now(CLOCK_MONOTONIC));
}

/** @brief タイマと間引き器の保留状態を破棄する */
void HazkeyState::cancelPendingRefresh() {
    // タイマを破棄するとイベントループから解除されて、登録済みコールバックは実行されない
    // 間引き状態も消去して、リセット後に保留コールバックが入力パネルを変更しないようにする
    refreshTimer_.reset();
    // リセット後は新しい組成となるため、前の実行時刻を残さず間引きポリシー全体を初期化する
    // 以前の時刻が残ると、新しい組成の最初の更新まで遅延する
    coalescer_.resetPolicy();
}

/** @brief 保留中の候補更新を破棄せず直ちに実行する */
void HazkeyState::flushPendingRefresh() {
    if (!coalescer_.hasPending()) {
        return;
    }
    // 間引き状態を実行へ移す前にタイマを解除して、古いコールバックを防ぐ
    refreshTimer_.reset();
    const uint64_t nowUsec = now(CLOCK_MONOTONIC);
    coalescer_.onRun(nowUsec);
    runPendingCandidateRefresh();
}

/** @brief カーソル候補に合わせて、補助表示とpreeditを更新する */
void HazkeyState::updateCandidateCursor(std::shared_ptr<HazkeyCandidateList> candidateList) {
    setCandidateCursorAUX(candidateList);
    auto text = candidateList->getCandidate(candidateList->cursorIndex()).getPreedit();
    preedit_.setMultiSegmentPreedit(text, 0);
}

/** @brief 候補カーソルを次へ進めて、表示を更新する */
void HazkeyState::advanceCandidateCursor(
    std::shared_ptr<HazkeyCandidateList> candidateList) {
    candidateList->nextCandidate();
    updateCandidateCursor(candidateList);
}

/** @brief 候補カーソルを前へ戻して、表示を更新する */
void HazkeyState::backCandidateCursor(
    std::shared_ptr<HazkeyCandidateList> candidateList) {
    candidateList->prevCandidate();
    updateCandidateCursor(candidateList);
}

/** @brief 変換文節の境界を移動する */
void HazkeyState::moveSegmentBoundary(bool expand) {
    auto result = engine_->server().adjustClauseBoundary(expand ? 1 : -1);
    if (result == std::nullopt) {
        isClauseBoundaryAdjusting_ = false;
        return;
    }
    isClauseBoundaryAdjusting_ = true;
    showNonPredictCandidateList(result->candidates, result->hiragana);
}

/** @brief フォーカス候補の学習データを削除して、同じ表示種別で再構築する
 *  @param candidateList フォーカス中の候補リスト
 */
void HazkeyState::handleDeleteCandidateLearningData(
    std::shared_ptr<HazkeyCandidateList> candidateList) {
    FCITX_DEBUG() << "HazkeyState handleDeleteCandidateLearningData";

    auto result = engine_->server().deleteCandidateLearningData(
        candidateList->globalCursorIndex());
    if (result == std::nullopt || result->deleted_count == 0) {
        return;
    }
    if (currentListIsSuggest_) {
        // 予測候補では削除前と同じlive_textを表示して、再構築した候補リストへフォーカスする
        if (!showCandidateList(result->candidates)) {
            return;
        }
        auto newCandidateList = std::dynamic_pointer_cast<HazkeyCandidateList>(
            ic_->inputPanel().candidateList());
        newCandidateList->focus();
        updateCandidateCursor(newCandidateList);
    } else {
        // 非予測候補は、文節境界調整と同じ経路で再構築する
        showNonPredictCandidateList(result->candidates, result->hiragana);
    }
}

/** @brief 候補位置と学習データ削除可否を、補助表示へ反映する */

void HazkeyState::setCandidateCursorAUX(
    std::shared_ptr<HazkeyCandidateList> candidateList) {
    auto label = "[" + std::to_string(candidateList->globalCursorIndex() + 1) +
                 "/" + std::to_string(candidateList->totalSize()) + "]";
    ic_->inputPanel().setAuxUp(Text(label));
    setAuxDownText(candidateList->getCandidate(candidateList->cursorIndex()).hasLearningEntry()
                       ? std::optional<std::string>(_("削除可"))
                       : std::nullopt);
}

/** @brief AuxDownへ状態に応じた文字列を設定する */
void HazkeyState::setAuxDownText(std::optional<std::string> optText) {
    std::string text;
    const auto add = [&text](const std::string& part) {
        if (!part.empty()) {
            text += (text.empty() ? "" : " ") + part;
        }
    };
    // 押下の末尾と解放のたびに作り直されるため、固定の表示もここで合成する
    if (const std::string pinned = pinnedText(); !pinned.empty()) {
        add("[" + std::string(_("Pinned")) + ": " + pinned + "]");
    }
    add(pinNotice_);
    const auto inputMode = engine_->server().currentInputMode();
    if (inputMode ==
        hazkey::commands::CurrentInputModeInfo::FULLWIDTH_DIRECT) {
        add(_("[Fullwidth Direct Input]"));
    } else if (inputMode == hazkey::commands::CurrentInputModeInfo::DIRECT) {
        add(_("[Direct Input]"));
    } else {
        add(optText.value_or(""));
    }
    auto aux = Text();
    if (!text.empty()) {
        aux.append(text);
    }
    ic_->inputPanel().setAuxDown(aux);
}

/** @brief 候補の選択状態と組成の有無に応じて補助表示を更新する */
void HazkeyState::updateAuxDownForState(
    std::shared_ptr<HazkeyCandidateList> candidateList, bool hasComposition) {
    if (candidateList != nullptr && candidateList->focused()) {
        setCandidateCursorAUX(candidateList);
    } else if (hasComposition && candidateList != nullptr &&
               engine_->config().showTabToSelect.value()) {
        setAuxDownText(std::string(_("[Press Tab to Select]")));
    } else {
        setAuxDownText(std::nullopt);
    }
}

/** @brief 未変換ひらがなをAuxUpへ表示する */
void HazkeyState::setHiraganaAUX() {
    // 共通トランスポートは、中立なカーソル付き組成データを返す
    // カーソルの下線表示は、Fcitxアダプタ側で適用する
    const auto parts = engine_->server().getComposingHiraganaWithCursor();
    if (!hazkey::frontend::shouldShowAuxText(cachedAuxTextMode_, hazkey::frontend::cursorAtEnd(parts))) {
        ic_->inputPanel().setAuxUp(Text());
        return;
    }
    ic_->inputPanel().setAuxUp(composingTextWithCursorToFcitxText(parts));
}

/** @brief パスワード・機密入力欄かどうかを返す */
bool HazkeyState::isSecureInput() const {
    const auto flags = ic_->capabilityFlags();
    return flags.test(CapabilityFlag::Password) ||
           flags.test(CapabilityFlag::Sensitive);
}

/** @brief 確定取消で非BMP符号点を拒否すべきフロントエンドかを返す */
bool HazkeyState::shouldRejectNonBmpForUndo() const {
    const auto frontend = ic_->frontendName();
    return frontend.empty() || frontend == "ibus" || frontend == "fcitx4";
}

/** @brief 全確定後の送出・UIリセット・取消窓記録を共通処理する */
void HazkeyState::finishFullCommit(
    const std::string& outText, const std::string& preLiveText,
    int preLiveCursor, int preLiveAnchor, bool preLiveAvailable,
    const std::optional<hazkey::frontend::SurroundingSnapshot>& preUndoBase,
    const std::optional<hazkey::frontend::SurroundingSnapshot>&
        fallbackBase) {
    // 確定の処理中に届いた報告も確定後の報告として数えるため、確定前の通番を控える
    const auto serialBeforeCommit = surroundingReportSerial_;
    ic_->commitString(outText);
    if (fallbackBase.has_value()) {
        // 補助基準から続く次の組成にも基準を持ち越すため、確定前に文脈を戻す
        surroundingFreeze_.restoreContext(fallbackBase->text,
                                          fallbackBase->anchor);
    }
    surroundingFreeze_.appendCommitted(outText);
    resetUiKeepPendingCommit();
    clearLastCommitWindow();
    if (isSecureInput()) {
        return;
    }
    if (fallbackBase.has_value()) {
        // 組成開始時にライブ値が無くても、確定時の周辺テキストから推定できた基準で窓を作る
        lastCommit_ = hazkey::frontend::makeLastCommitWindow(
            fallbackBase->text, fallbackBase->anchor, fallbackBase->anchor,
            outText, shouldRejectNonBmpForUndo(),
            preLiveAvailable ? preLiveText : std::string(),
            preLiveAvailable ? preLiveCursor : 0,
            preLiveAvailable ? preLiveAnchor : 0);
        if (lastCommit_) {
            lastCommit_->preCommitFrozenContext = *fallbackBase;
            // 推定した基準は確定後の周辺テキスト報告が届いてから信用する
            lastCommitNeedsReport_ = true;
            lastCommitReportSerial_ = serialBeforeCommit;
        }
        return;
    }
    if (preLiveAvailable && preLiveCursor == preLiveAnchor &&
        preUndoBase.has_value()) {
        // 組成開始時に固定し部分確定も積んだ文脈を基準にする (Kate等のpreedit混入や部分確定直後の通知遅延に備える)
        lastCommit_ = hazkey::frontend::makeLastCommitWindow(
            preUndoBase->text, preUndoBase->anchor, preUndoBase->anchor,
            outText, shouldRejectNonBmpForUndo(), preLiveText, preLiveCursor,
            preLiveAnchor);
        if (lastCommit_) {
            lastCommit_->preCommitFrozenContext = *preUndoBase;
        }
    }
}

/** @brief 直前全確定の取消窓と、その成立条件の記録を消す */
void HazkeyState::clearLastCommitWindow() {
    lastCommit_.reset();
    lastCommitNeedsReport_ = false;
    lastCommitReportSerial_ = 0;
}

/** @brief 直前の全確定を取り消し、確定前の組成状態へ復元する */
bool HazkeyState::handleUndoLastCommit(KeyEvent& event) {
    if (!lastCommit_.has_value()) {
        return false;
    }
    const bool liveConvertEnabled =
        cachedAutoConvertMode_ !=
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED;
    auto res = engine_->server().undoLastCommit(lastCommit_->committedText,
                                                liveConvertEnabled);
    if (!res.has_value() ||
        res->committed_text() != lastCommit_->committedText ||
        res->delete_code_points() != lastCommit_->deleteCodePoints) {
        clearLastCommitWindow();
        return false;
    }

    const auto window = *lastCommit_;
    clearLastCommitWindow();
    ic_->deleteSurroundingText(-window.deleteCodePoints,
                               window.deleteCodePoints);
    surroundingFreeze_.restoreContext(window.preCommitFrozenContext.text,
                                      window.preCommitFrozenContext.anchor);

    hazkey::frontend::ComposingTextWithCursor parts;
    parts.before = res->hiragana_with_cursor().beforecursosr();
    parts.onCursor = res->hiragana_with_cursor().oncursor();
    parts.after = res->hiragana_with_cursor().aftercursor();

    isDirectConversionMode_ = false;
    isClauseBoundaryAdjusting_ = false;
    livePreeditIndex_ = -1;
    cancelPendingRefresh();
    ic_->inputPanel().reset();
    preedit_.setRawPreeditWithCaret(
        hazkey::frontend::composingTextOf(parts),
        static_cast<int>(hazkey::frontend::caretByteOffset(parts)));

    const bool isNormalMode =
        res->restored_input_mode() ==
        hazkey::commands::CurrentInputModeInfo::NORMAL;
    if (liveConvertEnabled && isNormalMode &&
        hazkey::frontend::cursorAtEnd(parts)) {
        auto suggest = engine_->server().getCandidates(/*isSuggest=*/true);
        if (!suggest.live_text().empty() || suggest.candidates_size() > 0) {
            currentListIsSuggest_ = true;
            if (showCandidateList(suggest) &&
                engine_->config().showTabToSelect.value()) {
                setAuxDownText(std::string(_("[Press Tab to Select]")));
            } else {
                setAuxDownText(std::nullopt);
            }
        } else {
            setAuxDownText(std::nullopt);
        }
    } else {
        setAuxDownText(std::nullopt);
    }
    setHiraganaAUX();

    consumeKeyUntilRelease(event);
    return true;
}

/** @brief アプリケーションから周辺テキストの更新報告が届いたことを記録する */
void HazkeyState::noteSurroundingTextUpdated() {
    ++surroundingReportSerial_;
    const auto live = readLiveSurroundingText(ic_);
    if (live.available) {
        surroundingFreeze_.observeLive(live.text, live.cursor, live.anchor);
    }
}

/** @brief サーバ側の保留確定を維持したままUIとローカル状態をリセットする */
void HazkeyState::resetUiKeepPendingCommit() {
    isDirectConversionMode_ = false;
    livePreeditIndex_ = -1;
    isClauseBoundaryAdjusting_ = false;
    currentListIsSuggest_ = false;
    pinNotice_.clear();
    shownReading_.clear();

    // reset()はオブジェクト破棄なしに多数のキー処理やactivate()/deactivate()から呼ばれる
    // RAIIだけに頼らず保留中の更新を明示的に取り消す
    cancelPendingRefresh();
    // 確定直後のアプリケーションの周辺テキストは確定を反映しておらず、Kateでは組成中のpreedit混入済みの値のままのことがある
    // 固定内容 (確定文字を含む) を次の組成へ持ち越して、アプリケーションが周辺テキストを報告し直したらライブ値を使用する
    const auto live = readLiveSurroundingText(ic_);
    surroundingFreeze_.finish(live.available, live.text, live.cursor, live.anchor);
    if (live.available) {
        surroundingFreeze_.observeLive(live.text, live.cursor, live.anchor);
    }
    ic_->inputPanel().reset();
}

/** @brief 組成・候補表示・保留中の表示更新を初期状態へ戻す */
void HazkeyState::reset() {
    FCITX_DEBUG() << "HazkeyState reset";

    clearLastCommitWindow();
    resetUiKeepPendingCommit();
    engine_->server().newComposingText();
}

bool HazkeyState::discardForSecureInput() {
    if (secureInputDiscarded_) {
        return false;
    }
    secureInputDiscarded_ = true;
    reset();
    discardSurroundingCarry();
    return true;
}

}  // namespace fcitx
