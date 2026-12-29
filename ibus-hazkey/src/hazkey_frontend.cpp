/**
 * @file hazkey_frontend.cpp
 * @brief IBus入力コンテキストごとのメインループ側ファサードの実装
 *
 * 公開APIの仕様はヘッダ (hazkey_frontend.h) を参照のこと
 * 同期消費判定とワーカーへの投入、投機状態の整合を実装する
 */
#include "hazkey_frontend.h"
#include <algorithm>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include "hazkey_frontend_hooks.h"
#include "keypad_input.h"

/** @brief IBusフロントエンドの名前空間 */
namespace hazkey::ibus {

namespace {

/**
 * @brief プロセス共通のSerialTaskExecutorを返す
 *
 * IBusプロセスごとに実行器を1つ持ち、全HazkeyStateが単一のHazkeyServerConnector単体を共有するため、
 * 全状態の処理を1スレッドに直列化して搬送を単一スレッド化し、RPCを厳密なFIFOにする
 * 意図的なリーク: 実行器のワーカーが参照するHazkeyStateの破棄はエンジン駆動であり、
 *               プロセス終了時のstatic破棄順序を制御できない
 *               終了時のスレッド1つのリークは無害である
 *
 * @return プロセス共通の実行器への参照
 * @internal 翻訳単位内の実装詳細
 */
hazkey::frontend::SerialTaskExecutor& sharedExecutor() {
    static hazkey::frontend::SerialTaskExecutor* executor =
        new hazkey::frontend::SerialTaskExecutor();
    return *executor;
}

/**
 * @brief アプリ側へ素通しさせる修飾子マスク
 *
 * Control / Mod1 / Super / Hyper / Meta / Mod4 のいずれかが含まれる
 *
 * @internal 翻訳単位内の実装詳細
 */
constexpr guint kModifierPassthroughMask =
    IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK |
    IBUS_META_MASK | IBUS_MOD4_MASK;

/**
 * @brief 組成中にIMEが処理するキーかを判定する
 *
 * HazkeyState::preeditKeyEventを写した判定である
 *
 * @param keyval 判定対象のキー値
 * @return IMEが処理する場合はtrue
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
bool isPreeditHandledKey(guint keyval) {
    switch (keyval) {
        case IBUS_KEY_Return:
        case IBUS_KEY_KP_Enter:
        case IBUS_KEY_ISO_Enter:
        case IBUS_KEY_BackSpace:
        case IBUS_KEY_Delete:
        case IBUS_KEY_F6:
        case IBUS_KEY_F7:
        case IBUS_KEY_F8:
        case IBUS_KEY_F9:
        case IBUS_KEY_F10:
        case IBUS_KEY_Muhenkan:
        case IBUS_KEY_Escape:
        case IBUS_KEY_space:
        case IBUS_KEY_Henkan:
        case IBUS_KEY_Up:
        case IBUS_KEY_Down:
        case IBUS_KEY_Tab:
        case IBUS_KEY_ISO_Left_Tab:
        case IBUS_KEY_Left:
        case IBUS_KEY_Right:
        // 組成中は、[Home] / [End]キーが組成カーソルを移動させるため、ここでも消費する必要がある
        // 組成がなければアイドル分岐へ抜けてアプリケーション側に残る
        case IBUS_KEY_Home:
        case IBUS_KEY_KP_Home:
        case IBUS_KEY_End:
        case IBUS_KEY_KP_End:
            return true;
        default:
            return false;
    }
}

/**
 * @brief 候補表示中にIMEが処理するキーかを判定する
 *
 * 数字・入力可能キーへのフォールバックより前のHazkeyState::candidateKeyEventを写した判定である
 *
 * @param keyval 判定対象のキー値
 * @return IMEが処理する場合はtrue
 * @internal 匿名名前空間内の実装専用ヘルパ
 */
bool isCandidateHandledKey(guint keyval) {
    switch (keyval) {
        case IBUS_KEY_Right:
        case IBUS_KEY_Left:
        case IBUS_KEY_Return:
        case IBUS_KEY_KP_Enter:
        case IBUS_KEY_ISO_Enter:
        case IBUS_KEY_Escape:
        case IBUS_KEY_BackSpace:
        case IBUS_KEY_space:
        case IBUS_KEY_Tab:
        case IBUS_KEY_ISO_Left_Tab:
        case IBUS_KEY_Down:
        case IBUS_KEY_Up:
        case IBUS_KEY_F6:
        case IBUS_KEY_F7:
        case IBUS_KEY_F8:
        case IBUS_KEY_F9:
        case IBUS_KEY_F10:
        // ワーカーのcandidateKeyEvent()は、カナ種切替を別のキーへ割り当てた場合も[無変換]キーを消費する
        case IBUS_KEY_Muhenkan:
            return true;
        default:
            return false;
    }
}

/**
 * @brief 周辺テキスト待ちの期限タイマへ渡すデータ
 *
 * @internal 翻訳単位内の実装詳細
 */
struct SurroundingGateTimeout {
    std::weak_ptr<HazkeyFrontend> frontend;  ///< 破棄済みのファサードには触れない
    uint64_t generation = 0;                 ///< タイマ登録時の待機世代
};

#ifdef HAZKEY_IBUS_TESTING
std::atomic<guint> surroundingGateTimeoutMsForTest{0};  ///< 0以外はテスト用の待機期限 (ミリ秒)
#endif

/**
 * @brief 押下済み確定取消キーと同一のキーかを判定する
 *
 * 双方の物理キーコードが有効なら物理コードのみで照合し、無効な場合のみ大文字小文字を無視したキー値で照合する
 *
 * @param keyval 判定対象のキー値
 * @param keycode 判定対象の物理キーコード
 * @param targetKeyval 記録済みのキー値
 * @param targetKeycode 記録済みの物理キーコード
 * @return 同一のキーならtrue
 * @internal 翻訳単位内の実装詳細
 */
bool isSameUndoKey(guint keyval, guint keycode, guint targetKeyval,
                   guint targetKeycode) {
    if (targetKeycode != 0 && keycode != 0) {
        return keycode == targetKeycode;
    }
    return targetKeyval != 0 &&
           ibus_keyval_to_lower(keyval) == ibus_keyval_to_lower(targetKeyval);
}

void logWorkerFailure(const char* operation, const char* detail) noexcept {
    try {
        hazkey::frontend::logMessage(
            hazkey::frontend::LogLevel::Error,
            std::string("HazkeyFrontend::") + operation +
                " worker task threw: " + detail);
    } catch (...) {
        g_warning("HazkeyFrontend worker failure logger threw");
    }
}

}  // namespace

HazkeyFrontend::HazkeyFrontend(IBusEngine* engine)
    : ui_(std::make_shared<HazkeyUi>(engine)),
      undoGuard_(std::make_shared<HazkeyState::UndoLiveGuard>()),
      state_(std::make_shared<HazkeyState>(ui_, &sharedExecutor(),
                                           undoGuard_)) {
    // 取込用ホットキーへstateと同じ既定値を入れておき、最初のキーイベントから組込ホットキーを認識できるようにする
    liveConvert_ = HazkeyState::parseHotkey("", "Control+Shift+L");
    zenzaiToggle_ = HazkeyState::parseHotkey("", "Control+Alt+Z");
    acceptPrediction_ = HazkeyState::parseHotkey("", "F5");
    unpinCandidate_ = HazkeyState::parseHotkey("", "Shift+F5");
    deleteLearning_ = HazkeyState::parseHotkey("", "Control+D");
    kanaCycle_ = HazkeyState::parseHotkey("", "Muhenkan");
    undoCommit_ = HazkeyState::parseHotkey("", "Control+Alt+U");
}

HazkeyFrontend::~HazkeyFrontend() = default;

bool HazkeyFrontend::isSecureInputContentType(guint purpose, guint hints) {
#if IBUS_CHECK_VERSION(1, 5, 4)
    if (purpose == IBUS_INPUT_PURPOSE_PASSWORD ||
        purpose == IBUS_INPUT_PURPOSE_PIN) {
        return true;
    }
#else
    (void)purpose;
#endif
#if IBUS_CHECK_VERSION(1, 5, 26)
    return (hints & IBUS_INPUT_HINT_PRIVATE) != 0;
#else
    (void)hints;
    return false;
#endif
}

void HazkeyFrontend::retire() {
    if (retired_) {
        return;
    }
    // まず新規受付を止め (全vfuncがretired_を見る)、
    // エンジンと描画器が有効なうちに、投入済みワーカータスクの完了と投稿済みUI命令の実行を上限付きで待機する
    // 排出では投入済みタスクのみを待機し、下の反復では準備済みのソースのみを配送する
    retired_ = true;
    {
        std::lock_guard<std::mutex> lock(undoGuard_->mutex);
        undoGuard_->retired = true;
        undoGuard_->surroundingValid = false;
        undoGuard_->surroundingText.clear();
        undoGuard_->activeUndoWindow.reset();
        undoGuard_->lastCommitPostSeq = 0;
        undoGuard_->lastCommitInvalidated = false;
        ++undoGuard_->surroundingSeq;
        ++undoGuard_->boundaryEpoch;
    }
    forwardedPressKeyvals_.clear();
    clearConsumedUndoKey();
    gatedKind_ = HazkeyState::SurroundingGateKind::None;
    gatedUndoWindow_.reset();
    gate_.clear();
    constexpr auto kRetireDrainTimeout = std::chrono::milliseconds(200);
    sharedExecutor().submit(
        [state = state_] { state->cancelPendingRefresh(); });
    sharedExecutor().drainAndWaitFor(kRetireDrainTimeout);
    for (int i = 0; i < 1000 && g_main_context_pending(nullptr); ++i) {
        g_main_context_iteration(nullptr, FALSE);
    }
    if (ui_) {
        ui_->retire();
    }
}

void HazkeyFrontend::enqueue(
    std::function<void(const std::shared_ptr<HazkeyState>&)> task) {
    auto self = shared_from_this();
    auto state = state_;
    const uint64_t contentEpoch = contentEpoch_.load(std::memory_order_acquire);
    const uint64_t focusEpoch = state_->focusEpoch();
    ++pendingOps_;
    const hazkey::frontend::SerialTaskExecutor::Token token =
        sharedExecutor().submit([self, state, task = std::move(task),
                                 contentEpoch, focusEpoch]() mutable {
            std::optional<HazkeyState::IngressSnapshot> snapshot;
            bool failed = false;
            state->setOperationEpoch(contentEpoch, focusEpoch);
            try {
                task(state);
                snapshot = state->ingressSnapshot();
            } catch (const std::exception& error) {
                failed = true;
                logWorkerFailure("enqueue", error.what());
            } catch (...) {
                failed = true;
                logWorkerFailure("enqueue", "non-standard exception");
            }
            if (failed) {
                try {
                    state->reset();
                    snapshot = state->ingressSnapshot();
                } catch (const std::exception& error) {
                    logWorkerFailure("enqueue recovery", error.what());
                } catch (...) {
                    logWorkerFailure("enqueue recovery", "non-standard exception");
                }
            }
            hazkey::frontend::postToMainLoop(
                [self, snapshot = std::move(snapshot), failed] {
                    // スナップショットはワーカーの実状態であり、FIFO順に届くため世代に関わらず反映する
                    if (snapshot) {
                        self->applyIngress(*snapshot);
                    } else if (failed) {
                        self->clearIngressAfterWorkerFailure();
                    }
                    if (self->pendingOps_ > 0) {
                        --self->pendingOps_;
                    }
                });
        });
    if (token == hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
        // 実行器がタスクを拒否した (停止中): 帳尻を戻し、pendingOps_が0より上で固まらないようにする
        if (pendingOps_ > 0) {
            --pendingOps_;
        }
    }
}

void HazkeyFrontend::activateConsumedUndoKeyIfPending(
    uint64_t undoCandidateSeq) {
    if (undoCandidateSeq != 0 && undoReleasePending_ &&
        pendingUndoSeq_ == undoCandidateSeq) {
        keyConsumed_ = true;
        consumedKeyval_ = undoPendingKeyval_;
        consumedKeycode_ = undoPendingKeycode_;
    }
}

void HazkeyFrontend::clearPendingUndoCandidate(uint64_t undoCandidateSeq) {
    if (undoCandidateSeq != 0 && pendingUndoSeq_ == undoCandidateSeq) {
        pendingUndoSeq_ = 0;
        undoReleasePending_ = false;
        undoPendingKeyval_ = 0;
        undoPendingKeycode_ = 0;
    }
}

void HazkeyFrontend::consumeHotkeyUntilRelease(guint keyval, guint keycode,
                                               guint state) {
    // 固定・解除は組成中か候補の選択中のみ、全角の直接入力の切替は未入力時も対象にする
    if (HazkeyState::hotkeyMatches(keyval, state, fullwidthDirect_) ||
        ((specListFocused_ || specComposing_) &&
         (HazkeyState::hotkeyMatches(keyval, state, acceptPrediction_) ||
          HazkeyState::hotkeyMatches(keyval, state, unpinCandidate_)))) {
        keyConsumed_ = true;
        consumedKeyval_ = keyval;
        consumedKeycode_ = keycode;
    }
}

void HazkeyFrontend::clearConsumedUndoKey() {
    pendingUndoSeq_ = 0;
    undoReleasePending_ = false;
    undoPendingKeyval_ = 0;
    undoPendingKeycode_ = 0;
    keyConsumed_ = false;
    consumedKeyval_ = 0;
    consumedKeycode_ = 0;
}

uint64_t HazkeyFrontend::currentUndoBoundaryEpoch() const {
    std::lock_guard<std::mutex> lock(undoGuard_->mutex);
    return undoGuard_->boundaryEpoch;
}

bool HazkeyFrontend::isStillStalePreCommitForGatedUndo(
    const hazkey::frontend::LastCommitWindow& window, const std::string& text,
    guint cursor, guint anchor, bool rawRangeValid) {
    if (!rawRangeValid) {
        return false;
    }
    const int c = static_cast<int>(cursor);
    const int a = static_cast<int>(anchor);
    if (hazkey::frontend::matchesPostCommitSurrounding(
            window, text, c, a, /*rejectNonBmp=*/true)) {
        return false;
    }
    if (hazkey::frontend::isStalePreCommitSurrounding(window, text, c, a)) {
        return true;
    }
    return c == a && text == window.preCommitFrozenContext.text &&
           c == window.preCommitFrozenContext.anchor;
}

void HazkeyFrontend::advanceUndoGuardBoundary() {
    std::lock_guard<std::mutex> lock(undoGuard_->mutex);
    ++undoGuard_->boundaryEpoch;
    undoGuard_->activeUndoWindow.reset();
    undoGuard_->lastCommitPostSeq = 0;
    undoGuard_->lastCommitInvalidated = false;
}

void HazkeyFrontend::dispatchHeldKeyEvent(guint keyval, guint keycode,
                                          guint state, uint64_t contentEpoch,
                                          uint64_t boundaryEpoch) {
    if (retired_ || secureInput_ ||
        contentEpoch != contentEpoch_.load(std::memory_order_acquire)) {
        return;
    }
    const bool isRelease = (state & IBUS_RELEASE_MASK) != 0;
    if (keyConsumed_ &&
        isSameUndoKey(keyval, keycode, consumedKeyval_,
                      consumedKeycode_)) {
        if (isRelease) {
            clearConsumedUndoKey();
        }
        return;
    }
    const bool isModifier = HazkeyState::isModifierKeyval(keyval);
    const bool firstInputCandidate = isSurroundingGateCandidate(
        keyval, state, specComposing_, specListFocused_, profileLoaded_,
        surroundingGateHint_, keypadInputMode_);
    const bool undoKeyMatch =
        !isRelease && !isModifier &&
        HazkeyState::hotkeyMatches(keyval, state, undoCommit_);
    const bool undoCandidate =
        !isRelease && !isModifier &&
        (!profileLoaded_ || pendingOps_ > 0 ||
         (undoKeyMatch && !specComposing_ && !specListFocused_ &&
          specHasPendingUndo_));
    const bool gateCheck = firstInputCandidate || undoCandidate;
    uint64_t undoCandidateSeq = 0;
    if (undoCandidate) {
        undoCandidateSeq = ++nextUndoSeq_;
        pendingUndoSeq_ = undoCandidateSeq;
        undoReleasePending_ = true;
        undoPendingKeyval_ = keyval;
        undoPendingKeycode_ = keycode;
        // 既にゲート内に並んでいる後続の同一物理キーのリピート・解放も追跡対象へ紐付ける
        if (gate_.tagPendingUndoRepeats(
                undoCandidateSeq, [keyval, keycode](guint heldKeyval,
                                                    guint heldKeycode) {
                    return isSameUndoKey(heldKeyval, heldKeycode, keyval,
                                         keycode);
                })) {
            undoReleasePending_ = false;
        }
    } else if (!isRelease) {
        consumeHotkeyUntilRelease(keyval, keycode, state);
    }
    enqueueKeyOp(keyval, keycode, state, /*consume=*/TRUE, gateCheck,
                 undoCandidateSeq, boundaryEpoch);
}

void HazkeyFrontend::enqueueKeyOp(
    guint keyval, guint keycode, guint state, gboolean consume, bool gateCheck,
    uint64_t undoCandidateSeq, std::optional<uint64_t> acceptedBoundaryEpoch) {
    auto self = shared_from_this();
    auto logic = state_;
    auto ui = ui_;
    uint64_t generation = gate_.generation();
    const uint64_t contentEpoch = contentEpoch_.load(std::memory_order_acquire);
    const uint64_t boundaryEpoch =
        acceptedBoundaryEpoch.value_or(currentUndoBoundaryEpoch());
    const uint64_t focusEpoch = state_->focusEpoch();
    if (gateCheck) {
        generation = gate_.beginCheck();
        gatedKind_ = HazkeyState::SurroundingGateKind::None;
        gatedUndoWindow_.reset();
        gatedKeyval_ = keyval;
        gatedKeycode_ = keycode;
        gatedState_ = state;
        gatedUndoSeq_ = undoCandidateSeq;
        gatedBoundaryEpoch_ = boundaryEpoch;
    }
    ++pendingOps_;
    const hazkey::frontend::SerialTaskExecutor::Token token =
        sharedExecutor().submit(
            [self, logic, ui, keyval, keycode, state, consume, gateCheck,
             generation, contentEpoch, boundaryEpoch, focusEpoch,
             undoCandidateSeq] {
                HazkeyState::KeyEventOutcome outcome;
                gboolean handled = FALSE;
                bool failed = false;
                std::optional<HazkeyState::IngressSnapshot> snapshot;
                logic->setOperationEpoch(contentEpoch, focusEpoch);
                try {
                    const bool contentIsCurrent =
                        contentEpoch == self->contentEpoch_.load(
                                            std::memory_order_acquire);
                    if (contentIsCurrent) {
                        handled = logic->processKeyEvent(
                            keyval, keycode, state, gateCheck, &outcome,
                            boundaryEpoch,
                            /*allowUndo=*/consume != FALSE && gateCheck &&
                                undoCandidateSeq != 0);
                    }
                    snapshot = logic->ingressSnapshot();
                } catch (const std::exception& error) {
                    failed = true;
                    logWorkerFailure("enqueueKeyOp", error.what());
                } catch (...) {
                    failed = true;
                    logWorkerFailure("enqueueKeyOp", "non-standard exception");
                }
                if (failed) {
                    try {
                        logic->reset();
                        snapshot = logic->ingressSnapshot();
                    } catch (const std::exception& error) {
                        logWorkerFailure("enqueueKeyOp recovery", error.what());
                    } catch (...) {
                        logWorkerFailure("enqueueKeyOp recovery",
                                         "non-standard exception");
                    }
                }
                hazkey::frontend::postToMainLoop(
                    [self, logic, ui, snapshot = std::move(snapshot), handled,
                     outcome, consume, keyval, keycode, state, gateCheck,
                     generation, contentEpoch, boundaryEpoch, focusEpoch,
                     undoCandidateSeq, failed] {
                        const bool contentIsCurrent =
                            contentEpoch == self->contentEpoch_.load(
                                                std::memory_order_acquire);
                        const bool boundaryIsCurrent =
                            boundaryEpoch == self->currentUndoBoundaryEpoch();
                        const bool gated =
                            !failed &&
                            outcome.gateKind !=
                                HazkeyState::SurroundingGateKind::None;
                        const bool undoApplied =
                            !failed && !gated && outcome.undoSucceeded &&
                            contentIsCurrent && outcome.undoApplyId != 0 &&
                            logic->appliedUndoId() == outcome.undoApplyId;
                        const bool undoRejectedOnMainLoop =
                            !failed && !gated && outcome.undoSucceeded &&
                            outcome.undoApplyId != 0 && !undoApplied;
                        if (snapshot) {
                            self->applyIngress(*snapshot);
                            if (undoRejectedOnMainLoop) {
                                // メインループ側で削除・復元が棄却されたため組成中へ進めない
                                self->specComposing_ = false;
                                self->specListFocused_ = false;
                                self->specHasPendingUndo_ = false;
                            }
                        } else if (failed) {
                            self->clearIngressAfterWorkerFailure();
                        }
                        if (self->pendingOps_ > 0) {
                            --self->pendingOps_;
                        }
                        const bool hotkeyApplied = !failed && contentIsCurrent &&
                                                   outcome.consumeUntilRelease &&
                                                   undoCandidateSeq != 0;
                        if (undoApplied || hotkeyApplied) {
                            // 確定取消か押下1回のみ働くホットキーを処理した時のみ同一物理キーの待機中リピート・解放を破棄し抑止へ移す
                            self->gate_.discardUndoRepeats(undoCandidateSeq);
                            self->activateConsumedUndoKeyIfPending(
                                undoCandidateSeq);
                            self->clearPendingUndoCandidate(undoCandidateSeq);
                        } else if (undoRejectedOnMainLoop ||
                                   outcome.undoAbortedAfterRpc) {
                            self->gate_.discardUndoRepeats(undoCandidateSeq);
                            if (boundaryIsCurrent) {
                                // 同じ入力欄に留まった中止では押下を転送しないため、対応する解放も抑止して整合を取る
                                self->activateConsumedUndoKeyIfPending(
                                    undoCandidateSeq);
                            }
                            self->clearPendingUndoCandidate(undoCandidateSeq);
                            if (undoRejectedOnMainLoop && !self->retired_) {
                                const uint64_t undoId = outcome.undoApplyId;
                                self->enqueue(
                                    [undoId](
                                        const std::shared_ptr<HazkeyState>& s) {
                                        s->discardUnappliedUndo(undoId);
                                    });
                            }
                        } else if (!gated ||
                                   outcome.gateKind !=
                                       HazkeyState::SurroundingGateKind::
                                           UndoCommit) {
                            // 確定取消以外 (通常入力・FirstInput待機・未処理) ならリピートを破棄せず追跡だけ終える
                            self->clearPendingUndoCandidate(undoCandidateSeq);
                        }
                        // ワーカーが処理しなかった投機的消費はFIFO順で転送し、キーを欠落させず、解放が対応する押下を追い越さないようにする
                        //
                        // 解放は対応する押下も転送済みの場合にのみ転送する:
                        // ワーカーは解放を処理せず、解放フラグを見られないクライアントは幻のキー押下を受け取ってしまう
                        const bool staleUndoBoundary =
                            undoCandidateSeq != 0 && !boundaryIsCurrent;
                        if (!failed && consume && !handled && !gated &&
                            !undoRejectedOnMainLoop &&
                            !outcome.undoAbortedAfterRpc &&
                            !staleUndoBoundary && !self->retired_ &&
                            contentIsCurrent &&
                            focusEpoch == logic->focusEpoch() &&
                            shouldForwardUnhandledKey(
                                (state & IBUS_RELEASE_MASK) != 0, keyval,
                                self->forwardedPressKeyvals_)) {
                            ui->forwardKeyEvent(keyval, keycode, state);
                        }
                        if (gateCheck && failed) {
                            // 部分更新された可能性のあるキーを再生せず、待機だけを打ち切る
                            if (self->gate_.abortIfCurrent(generation)) {
                                self->gatedKind_ =
                                    HazkeyState::SurroundingGateKind::None;
                                self->gatedUndoWindow_.reset();
                            }
                        } else if (gateCheck) {
                            self->onSurroundingGateChecked(
                                generation, outcome.gateKind,
                                outcome.gatedUndoWindow);
                        }
                    });
            });
    if (token == hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
        if (pendingOps_ > 0) {
            --pendingOps_;
        }
        clearPendingUndoCandidate(undoCandidateSeq);
        if (gateCheck) {
            gatedKind_ = HazkeyState::SurroundingGateKind::None;
            gatedUndoWindow_.reset();
            gate_.cancelCheck();
        }
    }
}

void HazkeyFrontend::onSurroundingGateChecked(
    uint64_t generation, HazkeyState::SurroundingGateKind gateKind,
    const std::optional<hazkey::frontend::LastCommitWindow>& gatedUndoWindow) {
    if (retired_) {
        return;
    }
    const bool gated = gateKind != HazkeyState::SurroundingGateKind::None;
    bool ignoreArrivedWhileChecking = false;
    if (gateKind == HazkeyState::SurroundingGateKind::UndoCommit &&
        gatedUndoWindow.has_value()) {
        std::lock_guard<std::mutex> lock(undoGuard_->mutex);
        ignoreArrivedWhileChecking = isStillStalePreCommitForGatedUndo(
            *gatedUndoWindow, undoGuard_->surroundingText,
            undoGuard_->surroundingCursor, undoGuard_->surroundingAnchor,
            undoGuard_->surroundingValid);
    }
    switch (gate_.onChecked(generation, gated, ignoreArrivedWhileChecking)) {
        case SurroundingGateMachine::CheckAction::Ignore:
            return;
        case SurroundingGateMachine::CheckAction::Release:
            gatedKind_ = HazkeyState::SurroundingGateKind::None;
            gatedUndoWindow_.reset();
            gate_.flush();
            return;
        case SurroundingGateMachine::CheckAction::Resolve:
            gatedKind_ = gateKind;
            gatedUndoWindow_ = gatedUndoWindow;
            resolveSurroundingGate(true);
            return;
        case SurroundingGateMachine::CheckAction::Wait:
            gatedKind_ = gateKind;
            gatedUndoWindow_ = gatedUndoWindow;
            break;
    }
    // enable時の取得要求に応答が無い場合があるため、待機の開始時に取り直す
    ui_->requestSurroundingText();
    guint timeoutMs = kSurroundingGateTimeoutMs;
#ifdef HAZKEY_IBUS_TESTING
    const guint overrideMs =
        surroundingGateTimeoutMsForTest.load(std::memory_order_acquire);
    if (overrideMs > 0) {
        timeoutMs = overrideMs;
    }
#endif
    g_timeout_add_full(
        G_PRIORITY_DEFAULT, timeoutMs,
        &HazkeyFrontend::onSurroundingGateTimeout,
        new SurroundingGateTimeout{weak_from_this(), gate_.generation()},
        [](gpointer data) { delete static_cast<SurroundingGateTimeout*>(data); });
}

#ifdef HAZKEY_IBUS_TESTING
void HazkeyFrontend::setSurroundingGateTimeoutMsForTest(guint timeoutMs) {
    surroundingGateTimeoutMsForTest.store(timeoutMs, std::memory_order_release);
}
#endif

gboolean HazkeyFrontend::onSurroundingGateTimeout(gpointer data) {
    const auto* timeout = static_cast<const SurroundingGateTimeout*>(data);
    if (const auto self = timeout->frontend.lock()) {
        if (!self->retired_ && self->gate_.timeoutApplies(timeout->generation)) {
            self->resolveSurroundingGate(false);
        }
    }
    return G_SOURCE_REMOVE;
}

void HazkeyFrontend::resolveSurroundingGate(bool surroundingArrived) {
    const HazkeyState::SurroundingGateKind kind = gatedKind_;
    const guint keyval = gatedKeyval_;
    const guint keycode = gatedKeycode_;
    const guint state = gatedState_;
    const uint64_t undoSeq = gatedUndoSeq_;
    const uint64_t boundaryEpoch = gatedBoundaryEpoch_;
    gatedKind_ = HazkeyState::SurroundingGateKind::None;
    gatedUndoWindow_.reset();
    const uint64_t contentEpoch = contentEpoch_.load(std::memory_order_acquire);
    if (kind == HazkeyState::SurroundingGateKind::UndoCommit) {
        // 確定取消の再評価が完了して成否が確定するまで、後続キーと同一物理キーのリピートを保持する
        const uint64_t resolveGen = gate_.beginResolve();
        const uint64_t focusEpoch = state_->focusEpoch();
        auto self = shared_from_this();
        auto logic = state_;
        auto ui = ui_;
        ++pendingOps_;
        const hazkey::frontend::SerialTaskExecutor::Token token =
            sharedExecutor().submit([self, logic, ui, keyval, keycode, state,
                                     surroundingArrived, contentEpoch,
                                     boundaryEpoch, focusEpoch, undoSeq,
                                     resolveGen] {
                gboolean handled = FALSE;
                uint64_t undoApplyId = 0;
                bool undoAbortedAfterRpc = false;
                bool failed = false;
                std::optional<HazkeyState::IngressSnapshot> snapshot;
                logic->setOperationEpoch(contentEpoch, focusEpoch);
                try {
                    if (contentEpoch ==
                        self->contentEpoch_.load(std::memory_order_acquire)) {
                        handled = logic->resumeGatedUndo(
                            surroundingArrived, &undoApplyId,
                            &undoAbortedAfterRpc, boundaryEpoch);
                    }
                    snapshot = logic->ingressSnapshot();
                } catch (const std::exception& error) {
                    failed = true;
                    logWorkerFailure("resumeGatedUndo", error.what());
                } catch (...) {
                    failed = true;
                    logWorkerFailure("resumeGatedUndo",
                                     "non-standard exception");
                }
                if (failed) {
                    try {
                        logic->reset();
                        snapshot = logic->ingressSnapshot();
                    } catch (const std::exception& error) {
                        logWorkerFailure("resumeGatedUndo recovery",
                                         error.what());
                    } catch (...) {
                        logWorkerFailure("resumeGatedUndo recovery",
                                         "non-standard exception");
                    }
                }
                hazkey::frontend::postToMainLoop(
                    [self, logic, ui, snapshot = std::move(snapshot), handled,
                     undoApplyId, undoAbortedAfterRpc, keyval, keycode, state,
                     contentEpoch, boundaryEpoch, undoSeq, resolveGen, failed] {
                        const bool contentIsCurrent =
                            contentEpoch == self->contentEpoch_.load(
                                                std::memory_order_acquire);
                        const bool boundaryIsCurrent =
                            boundaryEpoch == self->currentUndoBoundaryEpoch();
                        const bool undoApplied =
                            !failed && handled && contentIsCurrent &&
                            undoApplyId != 0 &&
                            logic->appliedUndoId() == undoApplyId;
                        const bool undoRejectedOnMainLoop =
                            !failed && handled && undoApplyId != 0 &&
                            !undoApplied;
                        if (snapshot) {
                            self->applyIngress(*snapshot);
                            if (undoRejectedOnMainLoop) {
                                self->specComposing_ = false;
                                self->specListFocused_ = false;
                                self->specHasPendingUndo_ = false;
                            }
                        } else if (failed) {
                            self->clearIngressAfterWorkerFailure();
                        }
                        if (self->pendingOps_ > 0) {
                            --self->pendingOps_;
                        }
                        if (undoApplied) {
                            self->gate_.discardUndoRepeats(undoSeq);
                            self->activateConsumedUndoKeyIfPending(undoSeq);
                            self->clearPendingUndoCandidate(undoSeq);
                        } else if (undoRejectedOnMainLoop ||
                                   undoAbortedAfterRpc) {
                            self->gate_.discardUndoRepeats(undoSeq);
                            if (boundaryIsCurrent) {
                                self->activateConsumedUndoKeyIfPending(undoSeq);
                            }
                            self->clearPendingUndoCandidate(undoSeq);
                            if (undoRejectedOnMainLoop && !self->retired_) {
                                self->enqueue(
                                    [undoApplyId](
                                        const std::shared_ptr<HazkeyState>& s) {
                                        s->discardUnappliedUndo(undoApplyId);
                                    });
                            }
                        } else {
                            self->clearPendingUndoCandidate(undoSeq);
                            if (!failed && !handled && !self->retired_ &&
                                contentIsCurrent && boundaryIsCurrent &&
                                shouldForwardUnhandledKey(
                                    (state & IBUS_RELEASE_MASK) != 0, keyval,
                                    self->forwardedPressKeyvals_)) {
                                ui->forwardKeyEvent(keyval, keycode, state);
                            }
                        }
                        if (self->gate_.finishResolve(resolveGen)) {
                            self->gate_.flush();
                        }
                    });
            });
        if (token == hazkey::frontend::SerialTaskExecutor::kInvalidToken) {
            if (pendingOps_ > 0) {
                --pendingOps_;
            }
            clearPendingUndoCandidate(undoSeq);
            if (gate_.finishResolve(resolveGen)) {
                gate_.flush();
            }
        }
        return;
    }
    gate_.resolve();
    // 再開する最初の入力は必ず組成を開くため、保持していた後続キーを組成中として扱う
    specComposing_ = true;
    enqueue([this, keyval, keycode, state, surroundingArrived, contentEpoch](
                const std::shared_ptr<HazkeyState>& s) {
        if (contentEpoch != contentEpoch_.load(std::memory_order_acquire)) {
            return;
        }
        s->resumeGatedInput(keyval, keycode, state, surroundingArrived);
    });
    gate_.flush();
}

void HazkeyFrontend::abortSurroundingGate() {
    gatedKind_ = HazkeyState::SurroundingGateKind::None;
    gatedUndoWindow_.reset();
    gate_.abort();
}

uint64_t HazkeyFrontend::SurroundingGateMachine::beginCheck() {
    phase_ = Phase::Checking;
    arrivedWhileChecking_ = false;
    return ++generation_;
}

void HazkeyFrontend::SurroundingGateMachine::cancelCheck() {
    if (phase_ != Phase::Checking) {
        return;
    }
    phase_ = Phase::Idle;
    ++generation_;
    flush();
}

HazkeyFrontend::SurroundingGateMachine::CheckAction
HazkeyFrontend::SurroundingGateMachine::onChecked(
    uint64_t generation, bool gated, bool ignoreArrivedWhileChecking) {
    if (phase_ != Phase::Checking || generation != generation_) {
        return CheckAction::Ignore;
    }
    if (!gated) {
        phase_ = Phase::Idle;
        return CheckAction::Release;
    }
    if (arrivedWhileChecking_ && !ignoreArrivedWhileChecking) {
        return CheckAction::Resolve;
    }
    phase_ = Phase::Waiting;
    return CheckAction::Wait;
}

bool HazkeyFrontend::SurroundingGateMachine::onSurroundingArrived() {
    if (phase_ == Phase::Checking) {
        arrivedWhileChecking_ = true;
        return false;
    }
    return phase_ == Phase::Waiting;
}

bool HazkeyFrontend::SurroundingGateMachine::timeoutApplies(
    uint64_t generation) const {
    return phase_ == Phase::Waiting && generation == generation_;
}

void HazkeyFrontend::SurroundingGateMachine::submitOrHold(
    bool isKey, std::function<void()> run, uint64_t undoRepeatSeq, guint keyval,
    guint keycode, bool isRelease) {
    if (active()) {
        held_.push_back(HeldOp{isKey, undoRepeatSeq, keyval, keycode, isRelease,
                               std::move(run)});
        return;
    }
    run();
}

void HazkeyFrontend::SurroundingGateMachine::resolve() {
    phase_ = Phase::Idle;
    ++generation_;
}

uint64_t HazkeyFrontend::SurroundingGateMachine::beginResolve() {
    phase_ = Phase::Resolving;
    return ++generation_;
}

bool HazkeyFrontend::SurroundingGateMachine::finishResolve(
    uint64_t generation) {
    if (phase_ != Phase::Resolving || generation != generation_) {
        return false;
    }
    phase_ = Phase::Idle;
    ++generation_;
    return true;
}

void HazkeyFrontend::SurroundingGateMachine::discardUndoRepeats(
    uint64_t undoRepeatSeq) {
    if (undoRepeatSeq == 0) {
        return;
    }
    held_.erase(
        std::remove_if(held_.begin(), held_.end(),
                       [undoRepeatSeq](const HeldOp& op) {
                           return op.undoRepeatSeq == undoRepeatSeq;
                       }),
        held_.end());
}

bool HazkeyFrontend::SurroundingGateMachine::tagPendingUndoRepeats(
    uint64_t undoRepeatSeq,
    const std::function<bool(guint, guint)>& matchesKey) {
    if (undoRepeatSeq == 0) {
        return false;
    }
    for (auto& op : held_) {
        if (!op.isKey || !matchesKey(op.keyval, op.keycode)) {
            continue;
        }
        op.undoRepeatSeq = undoRepeatSeq;
        if (op.isRelease) {
            return true;
        }
    }
    return false;
}

void HazkeyFrontend::SurroundingGateMachine::flush() {
    while (!active() && !held_.empty()) {
        HeldOp op = std::move(held_.front());
        held_.pop_front();
        op.run();
    }
}

void HazkeyFrontend::SurroundingGateMachine::abort() {
    if (!active()) {
        return;
    }
    phase_ = Phase::Idle;
    ++generation_;
    std::deque<HeldOp> held;
    held.swap(held_);
    for (auto& op : held) {
        if (!op.isKey) {
            op.run();
        }
    }
}

bool HazkeyFrontend::SurroundingGateMachine::abortIfCurrent(
    uint64_t generation) {
    if (!active() || generation_ != generation) {
        return false;
    }
    abort();
    return true;
}

void HazkeyFrontend::SurroundingGateMachine::clear() {
    phase_ = Phase::Idle;
    ++generation_;
    held_.clear();
}

bool HazkeyFrontend::isSurroundingGateCandidate(guint keyval, guint state,
                                                bool composing, bool listFocused,
                                                bool profileLoaded,
                                                bool gateHint,
                                                hazkey::config::Profile::KeypadInputMode keypadInputMode) {
    // 修飾キー付きのテンキーは全モードでアプリケーションへ渡すため待たない
    if (HazkeyState::isModifiedKeypadCharKey(keyval, state)) {
        return false;
    }
    // 読込済みで素通しのテンキーの文字キーは、組成を開始せずアプリケーションへ渡すため待たない
    // 未読込の間は入力方法が不明なため依頼し、ワーカーのshouldGateFirstInput()が読込後の設定で決める
    if (profileLoaded && HazkeyState::isUnmodifiedKeypadCharKey(keyval, state) &&
        !hazkey::frontend::keypadCharForMode(keyval, keypadInputMode)
             .has_value()) {
        return false;
    }
    return (state & IBUS_RELEASE_MASK) == 0 && keyval != IBUS_KEY_Shift_L &&
           keyval != IBUS_KEY_Shift_R && keyval != IBUS_KEY_space &&
           (state & kModifierPassthroughMask) == 0 &&
           HazkeyState::isInputableKey(keyval) && !composing && !listFocused &&
           (!profileLoaded || gateHint);
}

void HazkeyFrontend::applyIngress(
    const HazkeyState::IngressSnapshot& snapshot) {
    if (retired_) {
        return;
    }
    specComposing_ = snapshot.composing;
    specListFocused_ = snapshot.listFocused;
    profileLoaded_ = snapshot.profileLoaded;
    surroundingGateHint_ = snapshot.surroundingGate;
    liveConvert_ = snapshot.liveConvert;
    zenzaiToggle_ = snapshot.zenzaiToggle;
    acceptPrediction_ = snapshot.acceptPrediction;
    unpinCandidate_ = snapshot.unpinCandidate;
    deleteLearning_ = snapshot.deleteLearning;
    kanaCycle_ = snapshot.kanaCycle;
    fullwidthDirect_ = snapshot.fullwidthDirect;
    undoCommit_ = snapshot.undoCommit;
    specHasPendingUndo_ = snapshot.hasPendingUndo;
    keypadInputMode_ = snapshot.keypadInputMode;
}

void HazkeyFrontend::clearIngressAfterWorkerFailure() {
    specComposing_ = false;
    specListFocused_ = false;
    profileLoaded_ = false;
    surroundingGateHint_ = false;
    liveConvert_ = HazkeyState::parseHotkey("", "Control+Shift+L");
    zenzaiToggle_ = HazkeyState::parseHotkey("", "Control+Alt+Z");
    acceptPrediction_ = HazkeyState::parseHotkey("", "F5");
    unpinCandidate_ = HazkeyState::parseHotkey("", "Shift+F5");
    deleteLearning_ = HazkeyState::parseHotkey("", "Control+D");
    kanaCycle_ = HazkeyState::parseHotkey("", "Muhenkan");
    fullwidthDirect_ = {};
    undoCommit_ = HazkeyState::parseHotkey("", "Control+Alt+U");
    specHasPendingUndo_ = false;
    keypadInputMode_ = hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;
}

gboolean HazkeyFrontend::decideConsumeKey(guint keyval, guint state,
                                          const DecisionInput& in) {
    // 解放イベントとShiftキー自体はIMEで消費しない (ワーカーがShift状態を扱うが、キーは取り込まない)。
    if ((state & IBUS_RELEASE_MASK) != 0) {
        return FALSE;
    }
    if (keyval == IBUS_KEY_Shift_L || keyval == IBUS_KEY_Shift_R) {
        return FALSE;
    }

    // 全体ホットキーは他より先に照合する
    // HazkeyState::processKeyEvent()と全く同じである
    if (HazkeyState::hotkeyMatches(keyval, state, in.liveConvert) ||
        HazkeyState::hotkeyMatches(keyval, state, in.zenzaiToggle) ||
        HazkeyState::hotkeyMatches(keyval, state, in.fullwidthDirect)) {
        return TRUE;
    }

    const bool hasModifierPassthrough =
        (state & kModifierPassthroughMask) != 0;
    // サーバプロファイル読込前は設定済みホットキーが不明なため、修飾子組合せは全て投機的に消費する (ワーカーが処理しなければ後で転送する)
    // ここでFALSEを返すと、設定済みのhazkeyホットキーにアプリが反応してしまう
    if (!in.profileLoaded && hasModifierPassthrough) {
        return TRUE;
    }

    if (in.listFocused) {
        if (HazkeyState::hotkeyMatches(keyval, state, in.acceptPrediction) ||
            HazkeyState::hotkeyMatches(keyval, state, in.unpinCandidate) ||
            HazkeyState::hotkeyMatches(keyval, state, in.deleteLearning) ||
            HazkeyState::hotkeyMatches(keyval, state, in.kanaCycle)) {
            return TRUE;
        }
        if (HazkeyState::isAltDigitKey(keyval, state) ||
            HazkeyState::isAltShiftSpaceOrTab(keyval, state)) {
            return TRUE;
        }
        // ホットキーでないAlt/Super/Meta/Hyper組合せはアプリ側のものである。
        if ((state & (IBUS_MOD1_MASK | IBUS_SUPER_MASK | IBUS_MOD4_MASK |
                      IBUS_META_MASK | IBUS_HYPER_MASK)) != 0) {
            return FALSE;
        }
        // ワーカーのcandidateKeyEventはControl分岐より先にこれらのキーを処理するため、
        // [Ctrl] + [Enter] / [Ctrl] + [BackSpace] / [Ctrl] + [F6]等は処理され、[Ctrl] + [文字]キーは処理されない
        // ここでも同じ順序を保つ
        if (isCandidateHandledKey(keyval)) {
            return TRUE;
        }
        // 厳密な[Ctrl]組合せは直接変換ショートカットと[Ctrl] + [H]だけを消費し、他の[Ctrl]キーは全て転送する
        if ((state & IBUS_CONTROL_MASK) != 0) {
            return HazkeyState::isDirectConversionShortcut(keyval, state) ||
                           HazkeyState::isCtrlBackSpaceAlias(keyval, state)
                       ? TRUE
                       : FALSE;
        }
        if (HazkeyState::candidateDigitIndex(keyval, state).has_value()) {
            return TRUE;
        }
        // 非数字のテンキーの文字キーは全ての設定で消費する
        // ワーカーが候補を確定してから、素通しなら半角の文字を確定し、半角・全角なら新しい組成を始める
        // アプリケーションへ先に渡すと、候補の確定より先に文字が入る
        if (HazkeyState::isUnmodifiedKeypadCharKey(keyval, state)) {
            return TRUE;
        }
        // 修飾キー付きのテンキーは全モードでアプリケーションへ渡す ([Shift]付きも印字可能キーとして取り込まない)
        if (HazkeyState::isModifiedKeypadCharKey(keyval, state)) {
            return FALSE;
        }
        return HazkeyState::isInputableKey(keyval) ? TRUE : FALSE;
    }

    if (in.composing) {
        if (HazkeyState::hotkeyMatches(keyval, state, in.acceptPrediction) ||
            HazkeyState::hotkeyMatches(keyval, state, in.unpinCandidate) ||
            HazkeyState::isAltDigitKey(keyval, state) ||
            HazkeyState::isDirectConversionShortcut(keyval, state) ||
            HazkeyState::isCtrlBackSpaceAlias(keyval, state) ||
            HazkeyState::hotkeyMatches(keyval, state, in.kanaCycle)) {
            return TRUE;
        }
        if (hasModifierPassthrough) {
            return FALSE;
        }
        if (isPreeditHandledKey(keyval)) {
            return TRUE;
        }
        // テンキーの文字キーは全ての設定で消費する
        // 素通しでもワーカーが組成を確定してから半角の文字を確定し、文字が組成より先に入らないようにする
        if (HazkeyState::isUnmodifiedKeypadCharKey(keyval, state)) {
            return TRUE;
        }
        // 修飾キー付きのテンキーは全モードでアプリケーションへ渡す ([Shift]付きも印字可能キーとして取り込まない)
        if (HazkeyState::isModifiedKeypadCharKey(keyval, state)) {
            return FALSE;
        }
        return HazkeyState::isInputableKey(keyval) ? TRUE : FALSE;
    }

    // アイドル時: 取消窓保持中の確定取消ホットキーは投機的に消費し、ワーカーが不一致ならアプリへ転送する
    if (in.hasPendingUndo &&
        HazkeyState::hotkeyMatches(keyval, state, in.undoCommit)) {
        return TRUE;
    }

    // アイドル時: Spaceと印字可能キー (および上で処理済みの修飾子組合せ) だけがIMEのキーであり、それ以外は全てアプリケーション側のものである
    if (hasModifierPassthrough) {
        return FALSE;
    }
    if (keyval == IBUS_KEY_space) {
        return TRUE;
    }
    // 素通しのテンキーの文字キーはアプリケーションへそのまま渡す
    // プロファイル未読込の間も素通し (既定) とみなす
    // processKeyEvent()は未読込の間を全キー消費のバリアで扱い、ワーカーの結果に従って転送するため、この分岐には届かない
    if (HazkeyState::isUnmodifiedKeypadCharKey(keyval, state)) {
        return in.profileLoaded && hazkey::frontend::keypadCharForMode(
                                       keyval, in.keypadInputMode)
                                       .has_value()
                   ? TRUE
                   : FALSE;
    }
    // 修飾キー付きのテンキーは全モードでアプリケーションへ渡す ([Shift]付きも印字可能キーとして取り込まない)
    if (HazkeyState::isModifiedKeypadCharKey(keyval, state)) {
        return FALSE;
    }
    return HazkeyState::isInputableKey(keyval) ? TRUE : FALSE;
}

bool HazkeyFrontend::shouldForwardUnhandledKey(
    bool isRelease, guint keyval,
    std::unordered_set<guint>& pendingPressKeyvals) {
    if (!isRelease) {
        // 押下を記憶し、対応する解放と対にできるようにする。
        pendingPressKeyvals.insert(keyval);
        return true;
    }
    // 解放は、対応する押下も転送済みの場合にのみアプリ側にとって意味を持つ
    //
    // それ以外の解放は全て捨てる:
    // ワーカーは解放を処理しないため、無闇に転送するとIMEが消費したキーに対する幻のキー押下を届けてしまう
    return pendingPressKeyvals.erase(keyval) > 0;
}

gboolean HazkeyFrontend::processKeyEvent(guint keyval, guint keycode,
                                         guint state) {
    if (retired_ || secureInput_) {
        return FALSE;
    }
    const bool isRelease = (state & IBUS_RELEASE_MASK) != 0;
    if (keyConsumed_ &&
        isSameUndoKey(keyval, keycode, consumedKeyval_,
                      consumedKeycode_)) {
        if (isRelease) {
            clearConsumedUndoKey();
        }
        return TRUE;
    }
    // 周辺テキスト待ち (Checking / Waiting / Resolving) の間は、解放と素通しを含む全キーを投機的に消費して保持し、結果確定後に到着順で投入する
    // 未決着の確定取消候補と同一物理キーの解放前リピート・解放には追跡番号を付け、
    // 確定取消が成立したときだけ破棄し、通常入力や不成立では順序どおり実行する
    if (gate_.active()) {
        uint64_t repeatSeq = 0;
        if (pendingUndoSeq_ != 0 && undoReleasePending_ &&
            isSameUndoKey(keyval, keycode, undoPendingKeyval_,
                          undoPendingKeycode_)) {
            repeatSeq = pendingUndoSeq_;
            if (isRelease) {
                undoReleasePending_ = false;
            }
        }
        const uint64_t contentEpoch =
            contentEpoch_.load(std::memory_order_acquire);
        const uint64_t boundaryEpoch = currentUndoBoundaryEpoch();
        gate_.submitOrHold(
            true,
            [this, keyval, keycode, state, contentEpoch, boundaryEpoch] {
                dispatchHeldKeyEvent(keyval, keycode, state, contentEpoch,
                                     boundaryEpoch);
            },
            repeatSeq, keyval, keycode, isRelease);
        return TRUE;
    }
    const bool shiftKey = keyval == IBUS_KEY_Shift_L || keyval == IBUS_KEY_Shift_R;
    const bool isModifier = HazkeyState::isModifierKeyval(keyval);
    const bool firstInputCandidate = isSurroundingGateCandidate(
        keyval, state, specComposing_, specListFocused_, profileLoaded_,
        surroundingGateHint_, keypadInputMode_);

    // 未処理操作の残存中やサーバプロファイル (ひいては設定済みホットキー) 未読込中は、
    // 同期判定がワーカーの処理集合の上位集合である保証がないため (未修飾の独自ホットキーや、待機中キーがこれから焦点を当てる候補等)、
    // その間は全イベント (後から転送される押下が対応する解放を追い越さないよう、解放も含む) を投機的に消費する
    // enqueueKeyOp()がワーカーの未処理分を順序どおりに転送する
    const bool barrier = pendingOps_ > 0 || !profileLoaded_;
    const bool undoKeyMatch =
        !isRelease && !isModifier &&
        HazkeyState::hotkeyMatches(keyval, state, undoCommit_);
    // プロファイル未読込時または未完了操作の残存中 (確定応答での設定変更を含む) は変更後の確定取消ホットキーが不明なため、
    // 修飾キー単体以外の押下を広く候補としてゲート・物理キー追跡とワーカー実判定を必ず対にする
    const bool undoCandidate =
        !isRelease && !isModifier &&
        (!profileLoaded_ || pendingOps_ > 0 ||
         (undoKeyMatch && !specComposing_ && !specListFocused_ &&
          specHasPendingUndo_));
    const bool gateCheck = firstInputCandidate || undoCandidate;
    uint64_t undoCandidateSeq = 0;
    if (undoCandidate) {
        undoCandidateSeq = ++nextUndoSeq_;
        pendingUndoSeq_ = undoCandidateSeq;
        undoReleasePending_ = true;
        undoPendingKeyval_ = keyval;
        undoPendingKeycode_ = keycode;
    }
    if (barrier) {
        enqueueKeyOp(keyval, keycode, state, TRUE, gateCheck, undoCandidateSeq);
        return TRUE;
    }

    if (isRelease || shiftKey) {
        // FALSEを返したキーはフレームワークがアプリへ転送する
        // 押下を記録して、後続の解放がバリア中に消費されてもenqueueKeyOp()が転送して対にする
        // (設定変更を観測した[Shift]押下の直後は、解放がバリアに入る)
        if (isRelease) {
            forwardedPressKeyvals_.erase(keyval);
        } else {
            forwardedPressKeyvals_.insert(keyval);
        }
        enqueueKeyOp(keyval, keycode, state, FALSE);
        return FALSE;
    }

    // 入力可能キーは組成を開くと楽観的にみなす
    // 直後の[Return] / [Esc] / [矢印]キーもIME所有として認識し続ける
    // applyIngress()と転送フォールバックで修正される
    // ただし修飾キー付きのテンキーと素通しのテンキーの文字キー、および確定取消候補の押下は組成を開くと先回りしない
    const bool keypadNoCompose =
        HazkeyState::isModifiedKeypadCharKey(keyval, state) ||
        (HazkeyState::isUnmodifiedKeypadCharKey(keyval, state) &&
         !hazkey::frontend::keypadCharForMode(keyval, keypadInputMode_)
              .has_value());
    // 修飾キー (Ctrl/Alt/Super等) を伴うキーはアイドル時から新規組成を開かない
    if ((state & kModifierPassthroughMask) == 0 && !undoCandidate &&
        HazkeyState::isInputableKey(keyval) && !keypadNoCompose) {
        specComposing_ = true;
    }

    DecisionInput in;
    in.composing = specComposing_;
    in.listFocused = specListFocused_;
    in.profileLoaded = profileLoaded_;
    in.liveConvert = liveConvert_;
    in.zenzaiToggle = zenzaiToggle_;
    in.acceptPrediction = acceptPrediction_;
    in.unpinCandidate = unpinCandidate_;
    in.deleteLearning = deleteLearning_;
    in.kanaCycle = kanaCycle_;
    in.fullwidthDirect = fullwidthDirect_;
    in.undoCommit = undoCommit_;
    in.hasPendingUndo = specHasPendingUndo_;
    in.keypadInputMode = keypadInputMode_;
    const gboolean consume = decideConsumeKey(keyval, state, in);
    if (!consume) {
        // 押下の処理が終わる前に解放が来るとバリアに入るため、フレームワーク転送した押下も記録する
        forwardedPressKeyvals_.insert(keyval);
        clearPendingUndoCandidate(undoCandidateSeq);
    } else {
        consumeHotkeyUntilRelease(keyval, keycode, state);
    }
    enqueueKeyOp(keyval, keycode, state, consume,
                 consume && gateCheck,
                 consume ? undoCandidateSeq : 0);
    return consume;
}

void HazkeyFrontend::focusIn() {
    if (retired_) return;
    advanceUndoGuardBoundary();
    // ワーカーのfocusIn()がプロファイルを破棄するため、その要約が届く前のキーも未読込として扱う
    profileLoaded_ = false;
    gate_.submitOrHold(false, [this] {
        enqueue([](const std::shared_ptr<HazkeyState>& s) { s->focusIn(); });
    });
}

void HazkeyFrontend::focusOut() {
    if (retired_) return;
    state_->advanceFocusEpoch();
    advanceUndoGuardBoundary();
    abortSurroundingGate();
    // secureInput_は保持する: ibus-daemonは同じ値のContentTypeを再送しないため、
    // 同じパスワード欄へ戻ったときに保護が外れないようにする
    specComposing_ = false;
    specListFocused_ = false;
    specHasPendingUndo_ = false;
    forwardedPressKeyvals_.clear();
    clearConsumedUndoKey();
    enqueue([](const std::shared_ptr<HazkeyState>& s) { s->focusOut(); });
}

void HazkeyFrontend::reset() {
    if (retired_) return;
    advanceUndoGuardBoundary();
    abortSurroundingGate();
    specComposing_ = false;
    specListFocused_ = false;
    specHasPendingUndo_ = false;
    forwardedPressKeyvals_.clear();
    clearConsumedUndoKey();
    enqueue([](const std::shared_ptr<HazkeyState>& s) { s->reset(); });
}

void HazkeyFrontend::enable() {
    if (retired_) return;
    advanceUndoGuardBoundary();
    const bool secure = secureInput_;
    gate_.submitOrHold(false, [this, secure] {
        enqueue([secure](const std::shared_ptr<HazkeyState>& s) {
            s->setSecureInput(secure);
            s->enable();
        });
    });
}

void HazkeyFrontend::disable() {
    if (retired_) return;
    state_->advanceFocusEpoch();
    advanceUndoGuardBoundary();
    abortSurroundingGate();
    specComposing_ = false;
    specListFocused_ = false;
    specHasPendingUndo_ = false;
    forwardedPressKeyvals_.clear();
    clearConsumedUndoKey();
    enqueue([](const std::shared_ptr<HazkeyState>& s) { s->disable(); });
}

void HazkeyFrontend::setCapabilities(guint caps) {
    if (retired_) return;
    {
        std::lock_guard<std::mutex> lock(undoGuard_->mutex);
        const bool capable = (caps & IBUS_CAP_SURROUNDING_TEXT) != 0;
        if (!capable) {
            // デーモンは転送を止めるだけでキャッシュを保つため、写しは残して取消窓だけを捨てる
            undoGuard_->activeUndoWindow.reset();
            undoGuard_->lastCommitPostSeq = 0;
            undoGuard_->lastCommitInvalidated = false;
            ++undoGuard_->boundaryEpoch;
        }
        undoGuard_->surroundingCapable = capable;
    }
    gate_.submitOrHold(false, [this, caps] {
        enqueue([caps](const std::shared_ptr<HazkeyState>& s) {
            s->setCapabilities(caps);
        });
    });
}

void HazkeyFrontend::setContentType(guint purpose, guint hints) {
    if (retired_) return;
    const bool secure = isSecureInputContentType(purpose, hints);
    if (secureInput_ == secure) {
        return;
    }
    secureInput_ = secure;
    {
        std::lock_guard<std::mutex> lock(undoGuard_->mutex);
        undoGuard_->secureInput = secure;
        ++undoGuard_->boundaryEpoch;
        if (secure) {
            // 秘匿入力中の値は受け取らないため、写しを不明にする
            undoGuard_->surroundingValid = false;
            undoGuard_->surroundingText.clear();
            undoGuard_->surroundingCursor = 0;
            undoGuard_->surroundingAnchor = 0;
            undoGuard_->activeUndoWindow.reset();
            undoGuard_->lastCommitPostSeq = 0;
            undoGuard_->lastCommitInvalidated = false;
            ++undoGuard_->surroundingSeq;
        }
    }
    const uint64_t contentEpoch =
        contentEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    // ワーカーのキューに積まれた処理と、投稿済みの描画より先に効かせる
    state_->requestSecureInput(secure, contentEpoch);
    if (ui_) {
        ui_->setSecureInput(secure);
    }
    if (secure) {
        abortSurroundingGate();
        specComposing_ = false;
        specListFocused_ = false;
        specHasPendingUndo_ = false;
        forwardedPressKeyvals_.clear();
        clearConsumedUndoKey();
    }
    enqueue([secure](const std::shared_ptr<HazkeyState>& s) {
        s->setSecureInput(secure);
    });
}

bool HazkeyFrontend::activateProperty(const gchar* propName,
                                      guint propState) {
    if (retired_ || propName == nullptr) {
        return false;
    }
    // static領域の名前のみを捕獲するため、ワーカー跨ぎの捕獲でも安全である
    const char* name = nullptr;
    if (g_strcmp0(propName, "InputMode") == 0) {
        name = "InputMode";
    } else if (g_strcmp0(propName, "Zenzai") == 0) {
        name = "Zenzai";
    } else if (g_strcmp0(propName, "LiveConvert") == 0) {
        name = "LiveConvert";
    }
    if (name != nullptr) {
        gate_.submitOrHold(false, [this, name] {
            enqueue([name](const std::shared_ptr<HazkeyState>& s) {
                s->activateProperty(name, 0);
            });
        });
        return true;
    }
    (void)propState;
    return false;
}

void HazkeyFrontend::setCursorLocation(gint x, gint y, gint w, gint h) {
    if (retired_) return;
    gate_.submitOrHold(false, [this, x, y, w, h] {
        enqueue([x, y, w, h](const std::shared_ptr<HazkeyState>& s) {
            s->setCursorLocation(x, y, w, h);
        });
    });
}

void HazkeyFrontend::setSurroundingText(IBusText* text, guint cursorIndex,
                                        guint anchorPos) {
    if (retired_ || secureInput_) return;
    // メインループ上でプレーンな文字列へ複写する
    // IBusTextは保持しない
    const std::string surrounding =
        (text != nullptr && ibus_text_get_text(text) != nullptr)
            ? ibus_text_get_text(text)
            : "";
    bool rawRangeValid = false;
    {
        std::lock_guard<std::mutex> lock(undoGuard_->mutex);
        // デーモンが転送した値はケーパビリティに依らず写しへ反映する
        const bool rawUtf8Valid =
            g_utf8_validate(surrounding.c_str(),
                            static_cast<gssize>(surrounding.size()),
                            nullptr) != FALSE;
        const glong textLen =
            rawUtf8Valid ? g_utf8_strlen(surrounding.c_str(), -1) : 0;
        rawRangeValid = rawUtf8Valid &&
                        cursorIndex <= static_cast<guint>(textLen) &&
                        anchorPos <= static_cast<guint>(textLen);
        const std::string nextText = rawRangeValid ? surrounding : "";
        const guint nextCursor = rawRangeValid ? cursorIndex : 0;
        const guint nextAnchor = rawRangeValid ? anchorPos : 0;
        const bool changed = undoGuard_->surroundingValid != rawRangeValid ||
                             undoGuard_->surroundingText != nextText ||
                             undoGuard_->surroundingCursor != nextCursor ||
                             undoGuard_->surroundingAnchor != nextAnchor;
        undoGuard_->surroundingValid = rawRangeValid;
        undoGuard_->surroundingText = nextText;
        undoGuard_->surroundingCursor = nextCursor;
        undoGuard_->surroundingAnchor = nextAnchor;
        if (changed) {
            ++undoGuard_->surroundingSeq;
        }
        if (undoGuard_->surroundingCapable &&
            undoGuard_->activeUndoWindow.has_value() &&
            !undoGuard_->lastCommitInvalidated) {
            const auto& win = *undoGuard_->activeUndoWindow;
            const int c = static_cast<int>(nextCursor);
            const int a = static_cast<int>(nextAnchor);
            if (rawRangeValid &&
                hazkey::frontend::matchesPostCommitSurrounding(
                    win, nextText, c, a, /*rejectNonBmp=*/true)) {
                if (undoGuard_->lastCommitPostSeq == 0) {
                    undoGuard_->lastCommitPostSeq =
                        undoGuard_->surroundingSeq;
                } else if (undoGuard_->surroundingSeq !=
                           undoGuard_->lastCommitPostSeq) {
                    undoGuard_->lastCommitInvalidated = true;
                }
            } else if (!(undoGuard_->lastCommitPostSeq == 0 &&
                         isStillStalePreCommitForGatedUndo(
                             win, nextText, nextCursor, nextAnchor,
                             rawRangeValid))) {
                // 確定前通知の再送以外の変化 (別位置・選択・本文変更・不正通知) を観測したら即座に失効記録する
                undoGuard_->lastCommitInvalidated = true;
            }
        }
    }
    enqueue([surrounding, cursorIndex, anchorPos](
                const std::shared_ptr<HazkeyState>& s) {
        s->setSurroundingText(surrounding, cursorIndex, anchorPos);
    });
    // 確定取消の待機中に確定前通知の再送が届いただけなら、元の期限まで待機を継続する
    const bool keepWaitingForUndo =
        gate_.phase() == SurroundingGateMachine::Phase::Waiting &&
        gatedKind_ == HazkeyState::SurroundingGateKind::UndoCommit &&
        gatedUndoWindow_.has_value() &&
        isStillStalePreCommitForGatedUndo(*gatedUndoWindow_, surrounding,
                                          cursorIndex, anchorPos,
                                          rawRangeValid);
    // 周辺テキストの通知は保持せず、待機の解決に使う
    // 判定中に届いた場合は、ワーカーが保留を返した時点で到着済みとして解決する
    if (!keepWaitingForUndo && gate_.onSurroundingArrived()) {
        resolveSurroundingGate(true);
    }
}

void HazkeyFrontend::pageUp() {
    if (retired_) return;
    gate_.submitOrHold(false, [this] {
        enqueue([](const std::shared_ptr<HazkeyState>& s) { s->pageUp(); });
    });
}

void HazkeyFrontend::pageDown() {
    if (retired_) return;
    gate_.submitOrHold(false, [this] {
        enqueue([](const std::shared_ptr<HazkeyState>& s) { s->pageDown(); });
    });
}

void HazkeyFrontend::cursorUp() {
    if (retired_) return;
    gate_.submitOrHold(false, [this] {
        enqueue([](const std::shared_ptr<HazkeyState>& s) { s->cursorUp(); });
    });
}

void HazkeyFrontend::cursorDown() {
    if (retired_) return;
    gate_.submitOrHold(false, [this] {
        enqueue([](const std::shared_ptr<HazkeyState>& s) { s->cursorDown(); });
    });
}

void HazkeyFrontend::candidateClicked(guint index, guint button, guint state) {    (void)button;
    (void)state;
    if (retired_) return;
    // ページ内番号は、ユーザーが見た描画そのもののスナップショットに対して解決する
    // そのスナップショットが在るメインループ上で行う
    const HazkeyUi::LookupSnapshot snapshot = ui_->lookupSnapshot();
    if (!snapshot.visible || snapshot.pageSize <= 0) {
        return;
    }
    const int global = HazkeyState::pageLocalToGlobalIndex(
        snapshot.pageSize, snapshot.total,
        snapshot.cursorPos >= 0 ? snapshot.cursorPos : 0,
        static_cast<int>(index));
    if (global < 0) {
        return;
    }
    const int generation = snapshot.generation;
    gate_.submitOrHold(false, [this, global, generation] {
        enqueue([global, generation](const std::shared_ptr<HazkeyState>& s) {
            s->candidateClickedGlobal(global, generation);
        });
    });
}

void shutdownSharedExecutor() { sharedExecutor().shutdown(); }

}  // namespace hazkey::ibus
