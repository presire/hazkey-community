#include "hazkey_engine.h"
#include <fcitx-utils/macros.h>
#include "hazkey_server_connector.h"
#include "hazkey_state.h"
#include "hazkey_constants.h"

namespace fcitx {

namespace {

/// 表示中のpreeditがあるかをクライアント能力に応じて判定する
bool hasVisiblePreedit(InputContext *inputContext) {
    const auto &inputPanel = inputContext->inputPanel();
    if (inputContext->capabilityFlags().test(CapabilityFlag::Preedit)) {
        return !inputPanel.clientPreedit().toString().empty();
    }
    return !inputPanel.preedit().toString().empty();
}

bool isSecureInput(InputContext *inputContext) {
    const auto flags = inputContext->capabilityFlags();
    return flags.test(CapabilityFlag::Password) ||
           flags.test(CapabilityFlag::Sensitive);
}

/// 能力フラグの変化による有効化・無効化の時に、パネルのアイコンを更新する
///
/// この場合のみFcitx 5が切替を通知しない
/// 別の入力欄のアイコンを上書きしないよう、最後にフォーカスされた入力コンテキストに限る
void refreshPanelIcon(Instance *instance, const InputContextEvent &event) {
    auto *inputContext = event.inputContext();
    if (event.type() == EventType::InputContextSwitchInputMethod &&
        static_cast<const InputContextSwitchInputMethodEvent &>(event)
                .reason() == InputMethodSwitchedReason::CapabilityChanged &&
        instance->lastFocusedInputContext() == inputContext) {
        inputContext->updateUserInterface(UserInterfaceComponent::StatusArea);
    }
}

}  // namespace

/// プロパティを登録し、初期設定を読み込む
HazkeyEngine::HazkeyEngine(Instance *instance)
    : instance_(instance), factory_([this](InputContext &ic) {
          return new HazkeyState(this, &ic);
      }) {
    // server_はメンバ初期化時にデフォルトコンストラクターで接続済み
    // 以前のserver_代入では、接続器をもう1つ生成して、fdを浅く代入して接続をリークしていた
    // 現在は接続器がfdを所有するためコピーできず、該当代入は削除済み
    instance->inputContextManager().registerProperty("hazkeyCommunityState", &factory_);
    // 確定取消の補助基準は、確定後にアプリケーションから周辺テキストの報告が届いたかを確認して成立させる
    // 確定を反映した報告なら、Zenzai文脈の持ち越しも捨てる
    surroundingTextWatcher_ = instance->watchEvent(
        EventType::InputContextSurroundingTextUpdated,
        EventWatcherPhase::Default, [this](Event &event) {
            auto *inputContext =
                static_cast<InputContextEvent &>(event).inputContext();
            // 他の入力メソッドを使う入力コンテキストの更新は数えない
            if (inputContext == nullptr ||
                instance_->inputMethodEngine(inputContext) != this) {
                return;
            }
            if (auto *state = inputContext->propertyFor(&factory_)) {
                state->noteSurroundingTextUpdated();
            }
        });
    reloadConfig();
}

/// キーイベントを状態機械へ渡し、入力パネルを更新する
void HazkeyEngine::keyEvent([[maybe_unused]] const InputMethodEntry &entry,
                            KeyEvent &keyEvent) {
    auto inputContext = keyEvent.inputContext();
    auto state = inputContext->propertyFor(&factory_);
    if (isSecureInput(inputContext)) {
        if (state->discardForSecureInput()) {
            inputContext->updatePreedit();
            inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
        }
        return;
    }

    FCITX_DEBUG() << "HazkeyEngine keyEvent";
    state->keyEvent(keyEvent);
    if (keyEvent.accepted()) {
        inputContext->updatePreedit();
    }
    inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
}

/// 有効化時に状態とプロファイルキャッシュを初期化する
void HazkeyEngine::activate([[maybe_unused]] const InputMethodEntry &entry,
                            InputContextEvent &event) {
    FCITX_DEBUG() << &entry;
    FCITX_DEBUG() << "HazkeyEngine activate";
    auto inputContext = event.inputContext();
    auto state = inputContext->propertyFor(&factory_);
    state->reset();
    state->discardSurroundingCarry();
    state->invalidateServerProfile();
    inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
    refreshPanelIcon(instance_, event);
}

/// 無効化時に必要なpreeditの確定を行い、状態を消去する
void HazkeyEngine::deactivate([[maybe_unused]] const InputMethodEntry &entry,
                              InputContextEvent &event) {
    FCITX_DEBUG() << "HazkeyEngine deactivate";
    auto inputContext = event.inputContext();
    auto state = inputContext->propertyFor(&factory_);
    bool hadVisiblePreedit = hasVisiblePreedit(inputContext);

    if (isSecureInput(inputContext)) {
        state->discardForSecureInput();
    } else {
        // フォーカス解除時のクライアント側preeditの確定は、deactivate()より前に
        // Fcitx 5本体 (ClientUnfocusCommitを持つクライアントではクライアント自身) が行う
        // ここでも確定すると2重確定になるため、KeyboardEngine::deactivate()と同様に確定しない
        // サーバ側の入力パネルに表示したpreeditと、フォーカス解除以外の無効化は従来どおり確定する
        const bool focusOutCommitHandledExternally =
            event.type() == EventType::InputContextFocusOut &&
            inputContext->capabilityFlags().test(CapabilityFlag::Preedit);
        if (hadVisiblePreedit && !focusOutCommitHandledExternally) {
            state->commitPreedit();
        }
        state->reset();
    }

    state->discardSurroundingCarry();

    if (hadVisiblePreedit) {
        inputContext->updatePreedit();
    }

    inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
    refreshPanelIcon(instance_, event);
}

/// リセット要求時に入力状態と表示を整合させる
void HazkeyEngine::reset([[maybe_unused]] const InputMethodEntry &entry,
                         InputContextEvent &event) {
    FCITX_DEBUG() << "HazkeyEngine reset";
    auto inputContext = event.inputContext();
    auto state = inputContext->propertyFor(&factory_);

    // KeyboardEngine::reset()とIBus側のreset() vfuncに合わせて組成を消去して、保留中の集約更新も明示的に取り消してリセット後の古い描画を防ぐ
    // preedit更新は表示中の文字列がある場合に限る
    // activate() / deactivate()と同じく空の更新で他のクライアント入力を消さない
    bool hadVisiblePreedit = hasVisiblePreedit(inputContext);

    state->reset();
    // アプリケーションがカーソル移動等でリセットを要求した時は、確定時から持ち越した周辺テキストを使用しない
    state->discardSurroundingCarry();

    if (hadVisiblePreedit) {
        inputContext->updatePreedit();
    }

    inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
}

/// 新しい生設定を適用して保存する
void HazkeyEngine::setConfig(const RawConfig &config) {
    config_.load(config, true);
    safeSaveAsIni(config_, "conf/hazkey-community.conf");
    reloadConfig();
}

/// 設定を再読込して、バージョン変更を検出した場合はサーバを再起動する
void HazkeyEngine::reloadConfig() {
    readAsIni(config_, "conf/hazkey-community.conf");

    std::string lastVersion = config_.lastVersion.value();

    if (lastVersion != HAZKEY_VERSION) {
        FCITX_DEBUG() << "Update detected. restarting server..";
        server_.startHazkeyServer(true);

        config_.lastVersion.setValue(HAZKEY_VERSION);
        safeSaveAsIni(config_, "conf/hazkey-community.conf");
    }
}

/// Fcitx終了時の学習データ保存を依頼する
///
/// save()はセッション終了時にSIGTERMを受けた後にも呼ばれる
/// ここでサーバを起動すると、新しいサーバはSIGTERMを受け取らずに停止タイムアウトまで残り、ログアウトを妨げるため再接続しない
void HazkeyEngine::save() {
    server_.saveLearningData(/*tryConnect=*/false);
}

FCITX_ADDON_FACTORY(HazkeyEngineFactory);

}  // namespace fcitx
