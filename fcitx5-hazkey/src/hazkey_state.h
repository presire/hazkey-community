#ifndef _FCITX5_HAZKEY_HAZKEY_STATE_H_
#define _FCITX5_HAZKEY_HAZKEY_STATE_H_

#include <fcitx-utils/event.h>
#include <fcitx-utils/key.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/surroundingtext.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include "candidate_refresh_coalescer.h"
#include "commands.pb.h"
#include "config.pb.h"
#include "hazkey_candidate.h"
#include "hazkey_frontend_hooks.h"
#include "hazkey_preedit.h"
#include "surrounding_text_snapshot.h"

namespace fcitx {

class HazkeyEngine;

/**
 * @brief 入力コンテキストごとの変換状態とキー入力を管理する
 *
 * サーバ状態とFcitx 5の入力パネルを同期して、入力・変換・候補選択を処理する
 */
class HazkeyState : public InputContextProperty {
   public:
    /** @brief 入力状態を構築する
     *  @param engine エンジンへの参照
     *  @param ic 対象の入力コンテキスト
     *  @note 引数の所有権は移さない
     */
    HazkeyState(HazkeyEngine* engine, InputContext* ic);

    /** @brief 選択候補の先頭文節を確定して、残りの組成を更新する
     *  @param candidateList 現在表示中の候補リスト
     */
    void candidateCompleteHandler(
        std::shared_ptr<HazkeyCandidateList> candidateList);
    /** @brief 現在のpreeditを入力先へ確定する */
    void commitPreedit();
    /** @brief 入力状態に応じて、キーイベントを処理する
     *  @param keyEvent Fcitx 5から受け取ったイベント
     */
    void keyEvent(KeyEvent& keyEvent);
    /** @brief 組成・候補表示・保留中の表示更新を初期状態へ戻す
     *  @note 組成中に固定した周辺テキストは、確定直後の次の組成へ持ち越す
     */
    void reset();
    /** @brief 安全な入力欄では組成を確定せずに破棄する
     *  @return 今回の安全入力状態で初めて破棄した場合はtrue
     */
    bool discardForSecureInput();
    /** @brief 確定時から持ち越した周辺テキストと、確定取消・固定・全角直接入力切替キーの消費状態を捨てる
     *  @note フォーカス移動やアプリケーションからのリセット要求・秘匿入力切替等、入力境界を跨ぐ時に呼ぶ
     *  @note 消費済みキーの解放待ちも解除し、次の確定取消・全角直接入力切替を受け付ける
     */
    void discardSurroundingCarry() {
        surroundingFreeze_.release();
        keyConsumed_ = false;
        consumedKeyCode_ = 0;
        consumedKeySym_ = FcitxKey_None;
    }

    /** @brief サーバプロファイルのキャッシュを破棄する
     *  @note 次のキーイベントでプロファイルを再取得する
     */
    void invalidateServerProfile() { serverProfileLoaded_ = false; }

    /** @brief アプリケーションから周辺テキストの更新報告が届いたことを記録する
     *  @note 補助基準の取消窓は確定後にこの報告が届くまで成立させない
     *  @note 確定を反映した周辺テキストなら、Zenzai文脈の持ち越しを捨てる
     */
    void noteSurroundingTextUpdated();

   private:
    /** @brief 直接変換で指定する出力文字種 */
    enum class ConversionMode {
        Hiragana,             ///< ひらがな
        KatakanaFullwidth,    ///< 全角カタカナ
        KatakanaHalfwidth,    ///< 半角カタカナ
        RawFullwidth,         ///< 全角英数字
        RawHalfwidth,         ///< 半角英数字
        KanaCycle,            ///< 表示中の表記に続くカナ種 (全角カタカナ → 半角カタカナ → ひらがな)
    };

    /** @brief 候補表示時にpreeditへ反映する内容 */
    enum class showCandidateMode {
        PredictWithLivePreedit,       ///< 予測候補とライブ変換結果を表示
        NonPredictWithFirstPreedit,   ///< 非予測候補と先頭候補の読みを表示
    };

    /** @brief 入力先の周辺テキストをサーバへ反映する
     *  @param appendText 確定直前の文字列として末尾へ加える文字
     */
    void updateSurroundingText(std::string appendText = "");

    /** @brief 入力先の周辺テキストを固定して、サーバへは送らずに送信用の内容を返す
     *  @param appendText 確定直前の文字列として末尾へ加える文字
     */
    hazkey::frontend::SurroundingSnapshot freezeSurroundingText(
        const std::string& appendText = "");

    /** @brief サーバプロファイルからホットキーと表示設定を読み込む */
    void loadServerProfile();
    /** @brief ホットキーでライブ変換モードを切り替える
     *  @param event 切替を起こしたキーイベント
     */
    void handleLiveConvertToggle([[maybe_unused]] KeyEvent& event);
    /** @brief サーバのニューラル変換設定を切り替える */
    void handleZenzaiToggle();
    /** @brief サーバ側の保留確定を維持したままUIとローカル状態をリセットする
     *  @note newComposingTextを呼ばず、確定RPCの結果に応じた組成の初期化は呼び出し側に任せる
     */
    void resetUiKeepPendingCommit();
    /** @brief パスワード・機密入力欄かどうかを返す
     *  @return パスワードまたは機密入力のCapabilityFlagを持つ場合はtrue
     */
    bool isSecureInput() const;
    /** @brief 確定取消で非BMP符号点を拒否すべきフロントエンドかを返す
     *  @return フロントエンド名が空か"ibus"・"fcitx4"の場合はtrue
     *  @note 非BMP符号点を含む確定を取消対象から外す
     */
    bool shouldRejectNonBmpForUndo() const;
    /** @brief 全確定後の送出・UIリセット・取消窓記録を共通処理する
     *  @param outText アプリケーションへ送出する確定文字列
     *  @param preLiveText 確定直前のライブ周辺テキスト
     *  @param preLiveCursor 確定直前のカーソル位置 (符号点単位)
     *  @param preLiveAnchor 確定直前のアンカー位置 (符号点単位)
     *  @param preLiveAvailable 確定直前のライブ値が利用できたか
     *  @param preUndoBase 確定直前の確定取消の基準 (組成開始時の文脈と部分確定)
     *  @param fallbackBase 組成開始時に周辺テキストが未着だった組成の補助基準
     *  @note 秘匿入力欄・選択あり・取消基準が無い場合は取消窓を作らない
     *  @note 補助基準の取消窓は、確定後にアプリケーションから周辺テキストの報告が届くまで成立させない
     */
    void finishFullCommit(
        const std::string& outText, const std::string& preLiveText,
        int preLiveCursor, int preLiveAnchor, bool preLiveAvailable,
        const std::optional<hazkey::frontend::SurroundingSnapshot>& preUndoBase,
        const std::optional<hazkey::frontend::SurroundingSnapshot>&
            fallbackBase);
    /** @brief 処理したキーを、解放まで押下・リピートも含めて消費する
     *  @param event 処理したキーの押下イベント
     */
    void consumeKeyUntilRelease(KeyEvent& event);
    /** @brief 候補を先頭の表記として固定する
     *  @param event 固定を起こしたキーイベント
     *  @param candidateIndex 固定する候補の番号 (負の場合は固定できる変換結果が無い)
     *  @note 固定できない候補では、一覧と選択を保って理由を補助表示に出す
     */
    void handlePinCandidate(KeyEvent& event, int candidateIndex);
    /** @brief 最後に固定した表記を解除する
     *  @param event 解除を起こしたキーイベント
     *  @note 候補の選択中と文節境界の調整中は入力中の表示へ戻し、固定が無い場合は表示と選択を保つ
     */
    void handleUnpinCandidate(KeyEvent& event);
    /** @brief 先頭に固定している表記を返す
     *  @return 組成が無い場合や固定が無い場合は空文字列
     */
    std::string pinnedText() const;
    /** @brief 直前全確定の取消窓と、その成立条件の記録を消す */
    void clearLastCommitWindow();
    /** @brief 直前の全確定を取り消し、確定前の組成状態へ復元する
     *  @param event 取消を起こしたキーイベント
     *  @return 取消を実行した場合はtrue (窓なし・サーバ拒否・不一致時はfalse)
     *  @note 成功時はキー押下を消費し、解放とリピートを抑止する
     */
    bool handleUndoLastCommit(KeyEvent& event);
    /** @brief フォーカス候補の学習データを削除して、同じ表示種別で再構築する
     *  @param candidateList フォーカス中の候補リスト
     */
    void handleDeleteCandidateLearningData(
        std::shared_ptr<HazkeyCandidateList> candidateList);

    /** @brief [Ctrl]系ショートカットを処理する
     *  @param keyEvent 対象イベント
     *  @return 対応するショートカットを処理した場合はtrue
     */
    bool ctrlShortcutHandler(KeyEvent& keyEvent);
    /** @brief ファンクションキーによる直接変換を処理する
     *  @param keyEvent 対象イベント
     */
    void functionKeyHandler(KeyEvent& keyEvent);
    /** @brief 組成文字列を指定した文字種へ直接変換する
     *  @param mode 出力文字種
     *  @return 変換結果を表示した場合はtrue (失敗時は表示と状態を変更しない)
     */
    bool directCharactorConversion(ConversionMode mode);
    /** @brief preeditがない状態のキーイベントを処理する
     *  @param keyEvent 対象イベント
     */
    void noPreeditKeyEvent(KeyEvent& keyEvent);
    /** @brief 候補リストにフォーカスがある状態のキーイベントを処理する
     *  @param keyEvent 対象イベント
     *  @param candidateList フォーカス中の候補リスト
     */
    void candidateKeyEvent(KeyEvent& keyEvent,
                           std::shared_ptr<HazkeyCandidateList> candidateList);
    /** @brief 組成中のキーイベントを処理する
     *  @param keyEvent 対象イベント
     *  @param PreeditCandidateList 現在の予測候補リスト
     *  @note 存在しない場合はnullptr
     */
    void preeditKeyEvent(KeyEvent& keyEvent, std::shared_ptr<HazkeyCandidateList> PreeditCandidateList);
    /** @brief サーバから候補を取得して入力パネルへ設定する
     *  @param isSuggest 予測候補を取得する場合はtrue
     *  @return 候補リストを表示できた場合はtrue
     */
    bool showCandidateList(bool isSuggest);
    /** @brief 応答済み候補を入力パネルへ設定する
     *  @param response サーバから受け取った候補応答
     *  @param fallbackPreedit 応答の変換結果を使わない場合の表示文字列
     *  @return 候補リストを表示できた場合はtrue
     */
    bool showCandidateList(
        const hazkey::commands::CandidatesResult& response,
        std::optional<std::string> fallbackPreedit = std::nullopt);
    /** @brief 候補データから候補リストを生成する
     *  @param candidates 候補ごとの文字列データ
     *  @param preeditSegments 候補のpreedit文節
     *  @return 生成した候補リスト
     *  @note この宣言に対応する定義は現在の実装に存在しない
     */
    std::unique_ptr<HazkeyCandidateList> createCandidateList(
        std::vector<std::vector<std::string>> candidates,
        std::shared_ptr<std::vector<std::string>> preeditSegments);

    // キャレットが組成末尾以外にある場合はライブ変換表示を一時停止する
    //
    // かなの位置は変換後の文字列へ一意に対応付けられない
    // 推測した位置にキャレットを描画せず、末尾へ戻るまで生かなと実際のキャレットを表示する
    // モード判定とキャレット位置の計算は共通ヘッダでIBus版と共有する

    /** @brief 変換を一時停止し、生かなとキャレットを表示する
     *  @param parts 生かなとキャレット位置
     */
    void showPausedRawPreedit(const hazkey::frontend::ComposingTextWithCursor& parts);
    /** @brief キャレットが末尾以外なら一時停止表示へ切り替える
     *  @return 表示を切り替えた場合はtrue
     */
    bool showPausedPreeditIfCursorInside();
    /** @brief 組成カーソルを移動し、位置に応じた表示へ更新する
     *  @param offset サーバへ渡すカーソル移動量
     */
    void moveComposingCursor(int offset);
    /** @brief 組成編集後にライブ変換または一時停止表示を更新する
     *  @note 候補更新を間引き、保留中は仮のプレエディットを先に反映する
     *  @note 読みが空の場合は、間引かずに同期でリセットする
     */
    void refreshAfterComposingEdit();
    /** @brief 保留中の候補更新を待機せず、入力・削除した内容をプレエディットへ反映する
     *  @param parts 最新の読み (カーソルは末尾)
     *  @note 表示中の文字列と対応が取れない末尾の削除では、プレエディットの表示を維持する
     *  @note 候補リストは変更しない
     */
    void showProvisionalPreedit(const hazkey::frontend::ComposingTextWithCursor& parts);

    /** @brief 非予測変換候補を取得して表示する
     *  @param preserveTarget 現在のカーソル位置を維持する場合はtrue
     */
    void showNonPredictCandidateList(bool preserveTarget = false);
    /** @brief 応答済みの非予測候補を表示する
     *  @param response サーバから受け取った候補応答
     *  @param hiragana 表示するひらがな文字列
     */
    void showNonPredictCandidateList(const hazkey::commands::CandidatesResult& response, const std::string& hiragana);
    /** @brief 予測候補リストを取得して表示する */
    void showPreeditCandidateList();

    /** @brief 表示専用の候補更新を間引いて、実行または予約する
     *  @param isSuggest 予測候補の更新ならtrue
     *  @note 状態変更RPC自体は遅延せず、候補表示更新のみを対象とする
     */
    void scheduleCandidateRefresh(bool isSuggest);
    /** @brief タイマから期限到来した候補更新を実行する */
    void firePendingCandidateRefresh();
    /** @brief 最新の予約候補更新を実行する */
    void runPendingCandidateRefresh();
    /** @brief タイマと間引き器の保留状態を破棄する */
    void cancelPendingRefresh();
    /** @brief 保留中の候補更新を直ちに実行する */
    void flushPendingRefresh();

    /** @brief カーソル候補に合わせて、補助表示とpreeditを更新する
     *  @param candidateList 現在の候補リスト
     */
    void updateCandidateCursor(
        std::shared_ptr<HazkeyCandidateList> candidateList);
    /** @brief 候補カーソルを次へ進めて、表示を更新する
     *  @param candidateList 対象の候補リスト
     */
    void advanceCandidateCursor(
        std::shared_ptr<HazkeyCandidateList> candidateList);
    /** @brief 候補カーソルを前へ戻して、表示を更新する
     *  @param candidateList 対象の候補リスト
     */
    void backCandidateCursor(
        std::shared_ptr<HazkeyCandidateList> candidateList);
    /** @brief 変換文節の境界を移動する
     *  @param expand 境界を右へ広げる場合はtrue
     */
    void moveSegmentBoundary(bool expand);
    /** @brief 候補位置と学習データ削除可否を補助表示へ反映する
     *  @param candidateList 表示中の候補リスト
     */
    void setCandidateCursorAUX(
        std::shared_ptr<HazkeyCandidateList> candidateList);
    /** @brief AuxDownへ状態に応じた文字列を設定する
     *  @param text 表示する文字列
     *  @note nulloptの場合は状態表示のみ
     *  @note 固定中の表記と固定できなかった理由は、他の表示の前に常に加える
     */
    void setAuxDownText(std::optional<std::string>);
    /** @brief 候補の選択状態と組成の有無に応じて補助表示を更新する
     *  @param candidateList 表示中の候補リスト
     *  @param hasComposition 組成がある場合はtrue
     */
    void updateAuxDownForState(
        std::shared_ptr<HazkeyCandidateList> candidateList, bool hasComposition);
    /** @brief 未変換ひらがなをAuxUpへ表示する */
    void setHiraganaAUX();
    /** @brief キーイベントが文字入力として扱えるか判定する
     *  @param keyEvent 判定対象のイベント
     *  @return 入力可能なキーならtrue
     */
    bool isInputableEvent(const KeyEvent& keyEvent);

    /**
     * @struct ComposingInput
     * @brief 組成へ入力する文字列と、サーバでのキーマップの適用方法
     */
    struct ComposingInput {
        std::string text;           ///< 組成へ入力する文字列
        bool bypassKeymap = false;  ///< サーバのキーマップを適用せずに入力するか (テンキーの半角・全角入力)
        hazkey::commands::InputChar::JisKanaKey jisKanaKey =
            hazkey::commands::InputChar::JIS_KANA_KEY_UNSPECIFIED;  ///< 文字だけでは決まらない、JISかな配列のキーの種類
    };

    /** @brief キーイベントから組成へ入力する文字列を求める
     *  @param keyEvent 判定対象のイベント
     *  @return テンキーの入力方法が半角・全角なら、修飾キーなしのテンキーの文字キーを設定どおりの文字で返す (キーマップは適用しない)
     *          isInputableEvent()がtrueのキーは、キーの文字を返す (キーマップを適用する)
     *          それ以外のキーと、テンキーの入力方法がIMEの素通りのときのテンキーの文字キーはstd::nullopt
     */
    std::optional<ComposingInput> composingInputForEvent(const KeyEvent& keyEvent);

    /** @brief テンキーの文字キーを素通りさせる設定で、アプリケーションへ渡すテンキーの文字キーか判定する
     *  @param keyEvent 判定対象のイベント
     *  @return テンキーの入力方法がIMEの素通りで、修飾キーなしのテンキーの文字キーならtrue
     */
    bool isPassthroughKeypadCharEvent(const KeyEvent& keyEvent) const;

    /** @brief テンキーの文字キーをアプリケーションへ渡す前に、表示中の組成または候補を確定して状態を初期化する
     *  @param completeLivePreedit 表示中のライブ変換の候補をサーバへ確定 (学習) する場合はtrue (組成中のみ)
     *  @note 確定した文字列の後にテンキーの文字がアプリケーションへ届くよう、呼び出し側はこの後にevent.filter()を返す
     *        転送したキーで入力先の内容が変わるため、確定時から持ち越す周辺テキストは捨てる
     */
    void commitBeforeKeypadPassthrough(bool completeLivePreedit);

    /** @brief [Alt] + [数字]による候補選択キーか判定する
     *  @param keyEvent 判定対象のイベント
     *  @return [Alt] + [1]から[Alt] + [9]ならtrue
     */
    bool isAltDigitKeyEvent(const KeyEvent& keyEvent);

    // 入力・候補状態
    bool isClauseBoundaryAdjusting_ = false;  ///< 文節境界を調整中か
    bool isDirectConversionMode_ = false;     ///< 直接変換後の入力状態か
    hazkey::frontend::CompositionSurroundingFreeze
        surroundingFreeze_;                   ///< 組成開始時に固定した周辺テキスト (preedit混入の防止)
    bool shiftPressedAlone_ = false;          ///< [Shift]単独押下を追跡中か
    int livePreeditIndex_ = -1;               ///< 表示中ライブ変換候補の番号
    std::string shownReading_;                ///< 表示中のプレエディットに対応する読み (仮のプレエディットの作成に使用する)
    bool currentListIsSuggest_ = false;       ///< 表示中リストが予測候補か
    bool secureInputDiscarded_ = false;       ///< 現在の安全入力状態で組成を破棄済みか

    // プロファイル・ホットキー状態
    fcitx::Key liveConvertHotkey_{"Control+Shift+L"};  ///< [Ctrl] + [Shift] + [L]ライブ変換切替ホットキー
    fcitx::Key zenzaiToggleHotkey_{"Control+Alt+Z"};   ///< [Ctrl] + [Alt] + [Z]ニューラル変換切替ホットキー
    fcitx::Key acceptPredictionHotkey_{"F5"};          ///< [F5]候補の固定ホットキー
    fcitx::Key unpinCandidateHotkey_{"Shift+F5"};      ///< [Shift] + [F5]候補の固定の解除ホットキー (無効なキーは無効化を表す)
    fcitx::Key deleteLearningHotkey_{"Control+D"};     ///< [Ctrl] + [D]学習データ削除ホットキー
    fcitx::Key kanaCycleHotkey_{"Muhenkan"};           ///< [無変換]カナ種切替ホットキー (無効なキーは無効化を表す)
    fcitx::Key fullwidthDirectHotkey_;                 ///< 全角の直接入力の切替ホットキー (無効なキーは無効化を表す)
    fcitx::Key undoCommitHotkey_{"Control+Alt+U"};     ///< [Ctrl] + [Alt] + [U]確定取消ホットキー (無効なキーは無効化を表す)
    std::optional<hazkey::frontend::LastCommitWindow> lastCommit_;  ///< 直前全確定の取消窓 (1件のみ保持)
    bool lastCommitNeedsReport_ = false;  ///< 取消窓が確定後の周辺テキスト報告を待つか
    std::uint64_t surroundingReportSerial_ = 0;  ///< 周辺テキストの更新報告の通番
    std::uint64_t lastCommitReportSerial_ = 0;   ///< 取消窓を作った時点の更新報告の通番
    bool keyConsumed_ = false;                         ///< 処理済みの確定取消・固定・全角直接入力切替キーの解放・リピート抑止フラグ
    uint32_t consumedKeyCode_ = 0;                     ///< 処理済みキーの物理キーコード
    KeySym consumedKeySym_ = FcitxKey_None;            ///< 処理済みキーのKeySym
    std::string pinNotice_;                            ///< 固定できなかった理由 (次のキー押下まで補助表示に出す)
    bool candidateDigitSelectAndCommit_ = true;        ///< 候補選択中の数字キーで確定するか (falseはカーソル移動のみ)
    bool kanaDigitRowInput_ = false;                   ///< 候補選択中もメインキーの数字段でかなを入力するか
    bool jisKanaKeymapEnabled_ = false;                ///< 組み込みの「JIS Kana」が有効か
    hazkey::config::Profile::KeypadInputMode keypadInputMode_ =
        hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;  ///< テンキーの文字キーの入力方法 (IMEの素通り・半角・全角)
    hazkey::config::Profile_AutoConvertMode cachedAutoConvertMode_ =
        hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS;  ///< キャッシュした自動変換モード
    hazkey::config::Profile_AuxTextMode cachedAuxTextMode_ =
        hazkey::config::Profile_AuxTextMode_AUX_TEXT_SHOW_WHEN_CURSOR_NOT_AT_END; ///< キャッシュした補助テキスト表示モード
    bool serverProfileLoaded_ = false;                 ///< サーバプロファイル取得済みか

    // 更新スケジューリング、間引き器とタイマは隣接させる
    hazkey::frontend::CandidateRefreshCoalescer coalescer_;  ///< 候補更新の間引き状態
    std::unique_ptr<EventSourceTime> refreshTimer_;          ///< 保留更新のイベントタイマ
    bool pendingRefreshIsSuggest_ = true;                    ///< 保留更新が予測候補か
    bool executingPendingRefresh_ = false;                   ///< 保留更新を実行中か

    // フレームワーク参照とpreeditアダプタ、宣言順は初期化順と一致させる
    HazkeyEngine* engine_;       ///< 非所有のエンジン参照
    InputContext* ic_;           ///< 非所有の入力コンテキスト参照
    HazkeyPreedit preedit_;      ///< preedit表示のアダプタ
};

}  // namespace fcitx

#endif  // _FCITX5_HAZKEY_HAZKEY_STATE_H_
