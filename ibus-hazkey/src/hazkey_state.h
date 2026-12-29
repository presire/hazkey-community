/**
 * @file hazkey_state.h
 * @brief IBusワーカースレッド側の入力状態機械を宣言する
 *
 * 1つのIBus入力コンテキストに対応するHazkeyStateと候補表示用のスナップショット型を定義する
 * IBusEngineやGObjectには触れず共有HazkeyUi経由で描画を依頼する
 */

#ifndef IBUS_HAZKEY_HAZKEY_STATE_H
#define IBUS_HAZKEY_HAZKEY_STATE_H

#include <ibus.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "candidate_refresh_coalescer.h"
#include "commands.pb.h"
#include "config.pb.h"
#include "hazkey_server_connector.h"
#include "hazkey_ui.h"
#include "serial_task_executor.h"
#include "surrounding_text_snapshot.h"

/**
 * @brief IBusフロントエンドの入力状態機械とUI描画を担う名前空間
 */
namespace hazkey::ibus {

/**
 * @brief Shift単体押下相当のモディファイア状態かを判定する
 *
 * [Shift]キー以外のモディファイアを含まないときに真を返す
 * 修飾キー自身のKeyPressはその修飾が適用される前の時点で採取したstateとともに報告される場合があるためSHIFTビット自体は要求しない
 * [Shift]キーリリースでサブ入力モードをトグルするかの判定に使用する
 *
 * @param state IBusモディファイア状態
 * @return Shift単体相当ならtrue
 */
bool isLoneShiftModifierState(guint state);

/**
 * @brief 候補一覧の1件を表す
 *
 * サーバ応答CandidatesResultの1要素に対応する表示用スナップショットである
 */
struct HazkeyCandidate {
    std::string text;               ///< 候補の表記
    std::string displayText;        ///< 候補一覧の行に表示する表記 (固定中は先頭の固定表記を除く)
    std::string subHiragana;        ///< 末尾に残る読み
    bool hasLearningEntry = false;  ///< 学習エントリの有無
    bool isTypoCorrection = false;  ///< 誤字の訂正候補か
};

/**
 * @class HazkeyState
 * @brief 1つのIBus入力コンテキストに対応するワーカースレッド側IMEロジック
 *
 * GLibメインループ上で生成された後はコンストラクタに渡したシリアルワーカー上でのみ全メソッドを実行する
 * 単一スレッドが共有HazkeyServerConnectorと全フィールドを所有するためtransactの順序や再接続の意味論は変わらない
 * IBusEngineや他のIBusオブジェクトに一切触れず値を計算して、共有HazkeyUiへ送りメインループ専用レンダラが描画する
 *
 * 寿命は参照カウントで管理し、ワーカータスクがshared_ptrを捕捉するためタスクがオブジェクトより長生きすることはない
 * executor_は所有せず、プロセス共有ワーカーを借用し、ui_の指す先のオブジェクトが全IBusとGObjectを所有する
 */
class HazkeyState : public std::enable_shared_from_this<HazkeyState> {
 public:
    /**
     * @brief メインループとワーカー間で共有する確定取消の最新状態ガード
     *
     * メインループが周辺テキスト・フォーカス境界・ケーパビリティ・安全入力・廃止状態を即時反映し、
     * ワーカーの確定取消RPC後およびメインループの削除実行直前で同一の基準を再照合する
     */
    struct UndoLiveGuard {
        std::mutex mutex;                ///< 以下の全フィールドを保護するミューテックス
        uint64_t boundaryEpoch = 0;      ///< フォーカス移動・リセット・無効化・安全入力切替・ケーパビリティ喪失のたびに進める世代
        uint64_t surroundingSeq = 0;     ///< 周辺テキストの本文・カーソル・アンカー・妥当性が変化するたびに進める世代
        bool surroundingCapable = true;  ///< クライアントが周辺テキストに対応しているか
        bool surroundingValid = true;    ///< 写しが既知で未破損UTF-8かつ範囲内位置か (初期値はデーモンと同じ空文字列で既知)
        std::string surroundingText;     ///< ibus-daemonが最後に転送した周辺テキストの写し (境界では消さない)
        guint surroundingCursor = 0;     ///< 最新の周辺テキストのカーソル位置 (符号点単位)
        guint surroundingAnchor = 0;     ///< 最新の周辺テキストのアンカー位置 (符号点単位)
        std::optional<hazkey::frontend::LastCommitWindow> activeUndoWindow;  ///< 現在の有効な取消窓 (メインループ側での即時失効判定に使う)
        uint64_t lastCommitPostSeq = 0;  ///< 現在の取消窓に対して確定後一致を初めて観測した周辺テキスト世代 (未観測は0)
        bool lastCommitInvalidated = false;  ///< メインループ側で確定後の不一致・移動を観測して取消窓を失効させたか
        bool retired = false;            ///< ファサードが廃止済みか
        bool secureInput = false;        ///< 安全入力中か
    };

    /** @brief 周辺テキスト待ちゲートの用途区分 */
    enum class SurroundingGateKind {
        None,        ///< 待機なし
        FirstInput,  ///< 新規組成を開く最初の入力の待機
        UndoCommit,  ///< 確定取消時の確定後周辺テキスト通知の待機
    };

    /**
     * @brief キーイベント処理の付加結果を返す構造体
     *
     * ワーカーが実際に判定した周辺テキスト待ちの用途区分と、確定取消の成否および適用照合IDをメインループへ伝える
     */
    struct KeyEventOutcome {
        SurroundingGateKind gateKind = SurroundingGateKind::None;  ///< ワーカーが保留した周辺テキスト待ちの用途
        bool undoSucceeded = false;        ///< 確定取消が成立したか (通常のキー処理と区別する)
        bool undoAbortedAfterRpc = false;  ///< 境界変化やRPC後の位置変化で確定取消を中止したか (古いキーを転送しない)
        bool consumeUntilRelease = false;  ///< 押下1回のみ働くホットキーを処理したか (解放までリピートを消費する)
        uint64_t undoApplyId = 0;          ///< メインループでの削除・復元適用を照合するID (不成立時は0)
        std::optional<hazkey::frontend::LastCommitWindow> gatedUndoWindow;  ///< UndoCommit待機時の照合対象窓 (確定前通知の再送判定に使う)
    };

    /**
     * @brief 共有UIとシリアルワーカーを受けて状態機械を構築する
     *
     * サーバ組成はここでは初期化せずフォーカスインや有効化時のresetStateに委ねる
     * 初回プロファイル取得前にホットキーが効くよう組込み既定値を種として入れる
     *
     * @param ui メインループ側レンダラへの共有端点
     * @param executor 動作するプロセス共有シリアルワーカーで所有しない
     * @param undoGuard メインループと共有する確定取消ガード (省略時はnullptr)
     */
    HazkeyState(std::shared_ptr<HazkeyUi> ui,
                hazkey::frontend::SerialTaskExecutor* executor,
                std::shared_ptr<UndoLiveGuard> undoGuard = nullptr);
    /**
     * @brief 保留中の遅延リフレッシュとヒントを取り消して破棄する
     *
     * ワーカータスクがshared_ptrを保持するため破棄後にタスクが走ることはない
     * IBusとGObjectは所有しないためここでは破棄しない
     */
    ~HazkeyState();
    /** @brief 複写を禁止する */
    HazkeyState(const HazkeyState&) = delete;
    /** @brief 代入を禁止する */
    HazkeyState& operator=(const HazkeyState&) = delete;

    /**
     * @brief IBusキーイベントを振り分けて消費可否を返す
     *
     * release時の[Shift]キー単体タップでサブ入力モードをトグルし、press時の[Shift]キー単体記録を行う
     * サーバプロファイルの遅延読込と各種ホットキーの照合を先に行い組成有無で候補系と素入力系へ振り分ける
     * 処理済みの場合は補助テキストを再計算する
     *
     * @param keyval IBusキーシンボル
     * @param keycode evdevのキー番号
     * @param state IBusモディファイア状態
     * @param allowSurroundingGate 周辺テキスト待ちの保留を許可する場合はtrue
     * @param outcome 非nullならゲート用途区分・確定取消の成否・適用照合IDを書き込む
     * @param acceptedBoundaryEpoch メインループがキーを受け付けた時点の境界世代 (省略時は未指定)
     * @param allowUndo 同期判定で消費済みであり確定取消の実行を許可する場合はtrue (素通し確定キーではfalse)
     * @return 消費した場合はTRUE
     */
    gboolean processKeyEvent(
        guint keyval, guint keycode, guint state,
        bool allowSurroundingGate = false, KeyEventOutcome* outcome = nullptr,
        std::optional<uint64_t> acceptedBoundaryEpoch = std::nullopt,
        bool allowUndo = true);
    /**
     * @brief 周辺テキスト待ちで保留した最初の入力を処理する
     *
     * 周辺テキストが届いた場合は、届いた内容で組成開始時の周辺テキストを固定する
     * 期限切れの場合は空の内容で明示的に固定し、後から届くpreedit混入済みの値を採用しない
     *
     * @param keyval 保留したキーのIBusキーシンボル
     * @param keycode 保留したキーのevdevのキー番号
     * @param state 保留したキーのIBusモディファイア状態
     * @param surroundingArrived 待機中に周辺テキストが届いた場合はtrue
     */
    void resumeGatedInput(guint keyval, guint keycode, guint state,
                          bool surroundingArrived);
    /**
     * @brief 周辺テキスト待ちで保留した確定取消ホットキーを再評価する
     *
     * 確定後の周辺テキスト通知が一致すれば確定取消を実行し、不一致や期限切れなら取消窓を失効してFALSEを返す
     *
     * @param surroundingArrived 待機中に周辺テキストが届いた場合はtrue
     * @param undoApplyIdOut 非nullなら成立した確定取消の適用照合IDを書き込む
     * @param undoAbortedAfterRpcOut 非nullなら境界変化やRPC後の不一致で中止した場合にtrueを書き込む
     * @param acceptedBoundaryEpoch メインループが元の確定取消キーを受け付けた時点の境界世代 (省略時は未指定)
     * @return 確定取消を実行してキーを消費した場合はTRUE
     */
    gboolean resumeGatedUndo(
        bool surroundingArrived, uint64_t* undoApplyIdOut = nullptr,
        bool* undoAbortedAfterRpcOut = nullptr,
        std::optional<uint64_t> acceptedBoundaryEpoch = std::nullopt);
    /**
     * @brief メインループで削除・復元が棄却された確定取消のサーバ組成を確定せず破棄する
     *
     * @param undoApplyId 棄却された確定取消の適用照合ID
     */
    void discardUnappliedUndo(uint64_t undoApplyId);
    /**
     * @brief メインループが直近に適用完了した確定取消の適用照合IDを返す
     *
     * @return 適用済みの確定取消ID (未適用時は0)
     * @note 任意のスレッドから読める
     */
    uint64_t appliedUndoId() const {
        return appliedUndoId_.load(std::memory_order_acquire);
    }
    /** @brief 組成を初期化しプロファイルを再読込してプロパティを再登録する */
    void focusIn();
    /**
     * @brief 組成を確定せずに破棄する (reset()と同じ)
     *
     * 表示中のプレエディットは、IBusかクライアントが元の入力欄へ確定する
     */
    void focusOut();

    /** @brief キャッシュしたサーバプロファイルを破棄し次回に再読込させる */
    void invalidateServerProfile() { serverProfileLoaded_ = false; }
    /** @brief 周囲テキストを未着に戻して状態を初期化する (取消照合に使う写しは残す) */
    void reset();
    /** @brief 安全入力状態を設定し、有効化時は組成を確定せず破棄する */
    void setSecureInput(bool secure);
    /**
     * @brief ワーカー操作を受け付けた時点の世代を記録する
     * @param contentEpoch 入力コンテキスト世代
     * @param focusEpoch フォーカス世代
     */
    void setOperationEpoch(uint64_t contentEpoch, uint64_t focusEpoch) {
        operationEpoch_ = contentEpoch;
        operationFocusEpoch_ = focusEpoch;
    }
    /**
     * @brief フォーカス離脱・無効化を通知し、それより前に受け付けた操作の描画と確定を無効にする
     * @note 任意のスレッドから呼べる
     */
    void advanceFocusEpoch() {
        focusEpoch_.fetch_add(1, std::memory_order_acq_rel);
    }
    /** @brief 現在のフォーカス世代を返す (任意のスレッドから呼べる) */
    uint64_t focusEpoch() const {
        return focusEpoch_.load(std::memory_order_acquire);
    }
    /**
     * @brief 安全入力への切替を、投入済みのワーカー処理より先に通知する
     *
     * setSecureInput()はワーカーのキューの後ろで実行されるため、それより前に積まれたキー処理が確定・学習しないよう、
     * 実行前に参照させる
     *
     * @param secure 安全入力に切り替えるなら、true
     * @param contentEpoch 入力コンテキスト切替ごとに増加する世代
     * @note 任意のスレッドから呼べる
     */
    void requestSecureInput(bool secure, uint64_t contentEpoch) {
        contentEpoch_.store(contentEpoch, std::memory_order_release);
        secureRequested_.store(secure, std::memory_order_release);
    }
#ifdef HAZKEY_IBUS_TESTING
    /** @brief 次のキーイベント処理で一度だけ例外を送出するテスト用フック */
    static void throwOnNextProcessKeyEventForTest();
    /**
     * @brief 候補リフレッシュ間引き用の単調時計をテスト用に固定または解除する
     * @param nowUsec 固定する単調時刻 (マイクロ秒)、実時計へ戻す場合はstd::nullopt
     */
    static void setFixedCoalesceClockUsecForTest(
        std::optional<uint64_t> nowUsec);
#endif
    /**
     * @brief 状態を初期化し、プロパティを登録して周囲テキスト取得を要求する
     */
    void enable();
    /**
     * @brief 組成を確定せずに破棄する (reset()と同じ)
     *
     * 表示中のプレエディットは、IBusかクライアントが元の入力欄へ確定する
     */
    void disable();
    /**
     * @brief IBusケーパビリティを記録し、周囲テキスト可否に反映する
     *
     * IBusEngineのset_capabilitiesに対応する実在の仮想関数経路で呼ばれる
     * 周囲テキスト非対応になった場合は、周囲テキストを未着に戻して確定取消の窓を捨てる
     * 取消照合に使う周囲テキストの写しは残す
     *
     * @param caps IBusが通知したケーパビリティ集合
     */
    void setCapabilities(guint caps);
    /**
     * @brief パネルプロパティ操作を対応するトグル経路へ振り分ける
     *
     * 入力モードはサーバ側Shift単体タップ経路を使い回しZenzaiとライブ変換は各トグルと同じ経路で処理する
     *
     * @param propName 操作対象のプロパティ名
     * @param propState プロパティ状態で使用しない
     * @return 処理したプロパティならtrue
     */
    bool activateProperty(const gchar* propName, guint propState);
    /**
     * @brief カーソル位置を記録する
     *
     * @param x カーソルのX座標
     * @param y カーソルのY座標
     * @param w カーソルの幅
     * @param h カーソルの高さ
     */
    void setCursorLocation(gint x, gint y, gint w, gint h);
    /**
     * @brief 周囲テキストとカーソル位置を記録する
     *
     * メインループ側の呼び出し元は、IBusTextをenqueue前にstd::stringへ複写するためIBusオブジェクトを受け取らない
     * ibus-daemonが転送した値は、周囲テキスト非対応でも取消照合用の写しへ反映し、新着としては扱わない
     * 秘匿入力中は写しを不明として破棄する
     *
     * @param text カーソル周辺のテキスト
     * @param cursorIndex テキスト先頭からの文字単位カーソル位置
     * @param anchorPos テキスト先頭からの文字単位アンカー位置
     */
    void setSurroundingText(const std::string& text, guint cursorIndex,
                            guint anchorPos);
    /** @brief 保留表示を解決して前ページへ移動し補助表示を更新する */
    void pageUp();
    /** @brief 保留表示を解決して次ページへ移動し補助表示を更新する */
    void pageDown();
    /** @brief 保留表示を解決して候補カーソルを戻し補助表示を更新する */
    void cursorUp();
    /** @brief 保留表示を解決して候補カーソルを進め補助表示を更新する */
    void cursorDown();
    /**
     * @brief メインループが写像済みの候補クリックを候補の世代と照合して選択する
     *
     * クリックは候補の選択のみで、確定は[Enter]か続きの入力で行う
     * 世代不一致はクリックの下でリストが変わった意味でありクリックを破棄する
     * 保留表示が残る古い描画へのクリックは、表示を解決して捨て更新後リストへの再クリックを促す
     *
     * @param globalIndex 全体候補インデックス
     * @param generation クリック時に表示していた候補の世代
     */
    void candidateClickedGlobal(int globalIndex, int generation);

    /**
     * @brief 遅延中の表示リフレッシュを破棄し合流ポリシーを初期化する
     *
     * フォーカス移動や無効化や有効化やリセットとデストラクタから呼び出す
     * 破棄後や新しい組成エポックをまたいで古い表示がUIを書き換えないようにする
     */
    void cancelPendingRefresh();

    /**
     * @brief ページ内相対位置を全体候補位置へ写像する
     *
     * ページは現在の全体カーソル位置から解決する
     * ページ内に実在する候補数で上限を切り最終の部分ページに無い枠への数字キーが後ろのページの候補を選ばないようにする
     * 不正入力や範囲外では、-1を返す
     *
     * @param pageSize 1ページの候補数
     * @param totalSize 候補総数
     * @param cursorPos 現在の全体カーソル位置
     * @param localIndex ページ内相対位置
     * @return 全体候補位置で不正入力や範囲外では、-1
     */
    static int pageLocalToGlobalIndex(int pageSize, int totalSize,
                                      int cursorPos, int localIndex);

    /**
     * @brief パース済みキーボードショートカットを表す
     *
     * キー自体と同時押しが必要なモディファイア集合を持つ
     * hazkey-community-settingsが書いたFcitx5形式のプロファイルホットキー文字列を、入力コンテキストごとにloadServerProfileで1回だけパースする
     */
    struct HotkeySpec {
        guint keyval = 0;     ///< 照合するキーシンボルで0は未設定を表す
        guint modifiers = 0;  ///< 同時押下が必要なIBusモディファイアマスク
    };

    /**
     * @brief Fcitx 5形式ホットキー文字列をパースする
     *
     * 空文字ならfallback文字列を代わりにパースする
     * 非モディファイアキーが無い場合や複数ある場合や未知キー名の場合は未設定を返して閉鎖側に倒す
     *
     * @param keyString パース対象のホットキー文字列
     * @param fallback keyStringが空のときに代わりにパースする文字列
     * @return パース済みホットキー仕様で不正時は未設定
     */
    static HotkeySpec parseHotkey(const std::string& keyString,
                                  const std::string& fallback);
    /**
     * @brief IBusキーイベントをホットキー仕様と照合する
     *
     * 大文字小文字を区別せず比較しMod4をSuperへ畳み込みロックキーを無視する
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @param hotkey 照合対象のホットキー仕様
     * @return 一致した場合はtrue
     */
    static bool hotkeyMatches(guint keyval, guint state,
                              const HotkeySpec& hotkey);

    /**
     * @brief [Alt]と数字1から9の厳密な組み合わせかを判定する
     *
     * FcitxのisAltDigitKeyEventに対応する
     * Altと0の組み合わせは選択にならず余分なモディファイアがあればアプリケーション側のキーになる
     * ロックキーは他のホットキー述語と同様に無視する
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return [Alt]と数字1から9の厳密な組み合わせならtrue
     */
    static bool isAltDigitKey(guint keyval, guint state);

    /**
     * @brief 無修飾の数字キーをページ内候補位置へ写像する
     *
     * NumLock (Mod2) とCapsLockは無視し、[Shift] / [Ctrl] / [Alt] / [Super]系と[AltGr]系 (Mod3 / Mod5) の修飾を含むキーは対象外とする
     * トップ行とテンキーの1〜9は0〜8、0は9へ写像する
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return ページ内候補位置で数字キーでなければnullopt
     * @note 状態機械とフロントエンドの同期的消費判定で共有する
     */
    static std::optional<int> candidateDigitIndex(guint keyval, guint state);

    /**
     * @brief テンキー入力の設定が扱う、修飾なしのテンキーの文字キーかを判定する
     *
     * 対象はKP_0〜KP_9、KP_Decimal、KP_Add、KP_Subtract、KP_Multiply、KP_Divide、KP_Equal、KP_Separator
     * 修飾の規則はcandidateDigitIndex()と同じで、NumLock (Mod2) とCapsLockは無視し、
     * [Shift] / [Ctrl] / [Alt] / [Super]系と[AltGr]系 (Mod3 / Mod5) の修飾を含むキーは対象外とする
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return 修飾なしのテンキーの文字キーならtrue
     * @note 状態機械とフロントエンドの同期的消費判定で共有する
     */
    static bool isUnmodifiedKeypadCharKey(guint keyval, guint state);

    /**
     * @brief 実修飾キーを伴うテンキーの文字キーかを判定する
     *
     * NumLock (Mod2) とCapsLockは無視し、[Shift] / [Ctrl] / [Alt] / [Super] / [Hyper] / [Meta] / [AltGr]系 (Mod3 / Mod5) の
     * いずれかが付いたテンキーの文字キーを検出する
     * 実修飾キー付きのテンキーは全モードでアプリケーションへ素通りさせるために使用する
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return 実修飾キー付きのテンキーの文字キーならtrue
     */
    static bool isModifiedKeypadCharKey(guint keyval, guint state);

    /**
     * @brief [Ctrl]と[U] / [I] / [O] / [P] / [T]のいずれかの厳密な組み合わせかを判定する
     *
     * FcitxのctrlShortcutHandlerの直接変換ショートカットに対応する
     * Fcitxは厳密に[Ctrl]のみを要求するため、[Ctrl]と[Shift]等の組み合わせはショートカットにならずアプリケーション側に残る
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return 直接変換ショートカットならtrue
     */
    static bool isDirectConversionShortcut(guint keyval, guint state);

    /**
     * @brief [Ctrl] + [H]または[Ctrl] + [BackSpace]の厳密な組み合わせかを判定する
     *
     * 組成中と候補の選択中は[BackSpace]と同じに処理する
     * [Ctrl]と[Shift]・[Alt]・[AltGr]等の組み合わせは対象外とする
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return [BackSpace]として扱うキーならtrue
     */
    static bool isCtrlBackSpaceAlias(guint keyval, guint state);

    /**
     * @brief 候補モードにおける[Alt]と[Shift]と[Space]や[Tab]の無操作組み合わせかを判定する
     *
     * [Shift]と[Tab]がIBUS_KEY_ISO_Left_Tabとして報告される場合も含める
     *
     * @param keyval IBusキーシンボル
     * @param state IBusモディファイア状態
     * @return 無操作として消費すべき組み合わせならtrue
     */
    static bool isAltShiftSpaceOrTab(guint keyval, guint state);

    /**
     * @brief IBusケーパビリティが利用可能かを判定する
     *
     * IBusがケーパビリティを報告する前は全ケーパビリティを利用可能扱いして従来挙動を保つ
     *
     * @param caps 記録済みケーパビリティ集合
     * @param capsKnown ケーパビリティ通知を受け取ったか
     * @param capability 判定対象ケーパビリティ
     * @return 利用可能ならtrue
     */
    static bool capabilityIsAvailable(guint caps, bool capsKnown,
                                      guint capability);

    /**
     * @brief 未組成で修飾子なしの入力を、周辺テキストの到着まで保留すべきか判定する
     *
     * @param keyval 判定対象のキー値
     * @param rightContext [右文脈を使用]が有効ならtrue
     * @param requestForUndo 確定取消の照合のため周辺テキストを要求中ならtrue
     * @param surroundingCapable クライアントが周辺テキストに対応するならtrue
     * @param frozen 組成中の周辺テキストを既に固定済みならtrue
     * @param hasSurroundingText 周辺テキストを受信済みならtrue
     * @param state IBusモディファイア状態
     * @param keypadInputMode テンキーの入力方法
     *                        素通しの場合、修飾なしのテンキーの文字キーは組成を開始しないため保留しない
     * @return 保留すべき場合はtrue
     * @note テスト用に公開する
     */
    static bool shouldGateFirstInput(
        guint keyval, bool rightContext, bool requestForUndo,
        bool surroundingCapable, bool frozen, bool hasSurroundingText,
        guint state,
        hazkey::config::Profile::KeypadInputMode keypadInputMode);

    /**
     * @brief FcitxのAuxUpとAuxDownの組をIBus単一補助テキスト枠へ結合する
     *
     * 両方が非空のときだけ半角空白1つで区切る
     * 空の生ひらがなAuxUpがAuxDownの前に先行空白を残すことはない
     *
     * @param auxUp 上段補助テキスト
     * @param auxDown 下段補助テキスト
     * @return 結合した補助テキスト
     */
    static std::string joinAuxiliaryText(const std::string& auxUp,
                                         const std::string& auxDown);

    /**
     * @brief 純粋な修飾キーのキーシンボルかを判定する
     *
     * アイドル時の[Ctrl]や[Alt]単独押下で確定取消窓と持ち越し文脈を消さないために使う
     *
     * @param keyval IBusキーシンボル
     * @return 修飾キーならtrue
     */
    static bool isModifierKeyval(guint keyval);

    /**
     * @brief 状態機械と同じ印字可能入力キー述語を返す
     *
     * facadeの同期的消費判定とテスト用に公開する
     *
     * @param keyval IBusキーシンボル
     * @return 印字可能な入力キーならtrue
     */
    static bool isInputableKey(guint keyval);

    /**
     * @brief IBusLookupTableの循環なしカーソル前進を再実装する
     *
     * 候補テーブルをワーカーが直接操作せずメインループ上で構築するようになったため前進処理が使用する
     *
     * @param cursorIndex 現在の全体カーソル位置
     * @param total 候補総数
     * @return 移動後の全体カーソル位置
     */
    static int advanceCursorIndex(int cursorIndex, int total);
    /**
     * @brief IBusLookupTableの循環なしカーソル後退を再実装する
     *
     * 候補テーブルをワーカーが直接操作せずメインループ上で構築するようになったため後退処理が使用する
     *
     * @param cursorIndex 現在の全体カーソル位置
     * @param total 候補総数
     * @return 移動後の全体カーソル位置
     */
    static int backCursorIndex(int cursorIndex, int total);
    /**
     * @brief IBusLookupTableのページ前進開始位置を再実装する
     *
     * 最終ページでは現在ページ先頭に留まる
     *
     * @param cursorIndex 現在の全体カーソル位置
     * @param pageSize 1ページの候補数
     * @param total 候補総数
     * @return 移動後のページ開始位置
     */
    static int nextPageStart(int cursorIndex, int pageSize, int total);
    /**
     * @brief IBusLookupTableのページ後退開始位置を再実装する
     *
     * 先頭ページでは先頭に留まる
     *
     * @param cursorIndex 現在の全体カーソル位置
     * @param pageSize 1ページの候補数
     * @return 移動後のページ開始位置
     */
    static int prevPageStart(int cursorIndex, int pageSize);

    /**
     * @brief ワーカ側組成状態の平易な要約を表す
     *
     * 処理済み操作のたびに送りfacadeがRPCなしでキー消費可否を決められるようにする
     */
    struct IngressSnapshot {
        bool composing = false;         ///< 組成中か
        bool listFocused = false;       ///< 候補にフォーカス中か
        bool profileLoaded = false;     ///< サーバプロファイルを読込済みか
        bool surroundingGate = false;   ///< 右文脈または確定取消の照合で周辺テキストを待つか
        HotkeySpec liveConvert{};       ///< ライブ変換トグルホットキー
        HotkeySpec zenzaiToggle{};      ///< Zenzaiトグルホットキー
        HotkeySpec acceptPrediction{};  ///< 候補の固定ホットキー
        HotkeySpec unpinCandidate{};    ///< 候補の固定の解除ホットキー
        HotkeySpec deleteLearning{};    ///< 学習削除ホットキー
        HotkeySpec kanaCycle{};         ///< カナ種切替ホットキー
        HotkeySpec fullwidthDirect{};   ///< 全角の直接入力の切替ホットキー
        HotkeySpec undoCommit{};        ///< 確定取消ホットキー
        bool hasPendingUndo = false;    ///< 直前全確定の取消窓を保持中か
        hazkey::config::Profile::KeypadInputMode keypadInputMode =
            hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;  ///< テンキーの入力方法
    };
    /**
     * @brief 現在のワーカ側組成状態の要約を返す
     *
     * @return メインループが消費できる状態要約
     */
    IngressSnapshot ingressSnapshot() const;

 private:
    /**
     * @brief 直接文字変換の対象を表す
     *
     * FcitxのHazkeyStateのConversionModeに対応する
     */
    enum class ConversionMode {
        Hiragana,           ///< ひらがなへ変換する
        KatakanaFullwidth,  ///< 全角カタカナへ変換する
        KatakanaHalfwidth,  ///< 半角カタカナへ変換する
        RawFullwidth,       ///< 全角英数へ変換する
        RawHalfwidth,       ///< 半角英数へ変換する
        KanaCycle,          ///< 表示中の表記に続くカナ種 (全角カタカナ → 半角カタカナ → ひらがな) へ変換する
    };

    /**
     * @brief 組成が無い時のキーイベントを処理する
     *
     * 空白はそのまま確定し印字可能キーはサーバへ入力して表示専用リフレッシュを予約する
     *
     * @param keyval IBusキーシンボル
     * @param keycode evdevのキー番号
     * @param state IBusモディファイア状態
     * @return 消費した場合はTRUE
     */
    gboolean noPreeditKeyEvent(guint keyval, guint keycode, guint state);
    /**
     * @brief 組成中のキーイベントを処理する
     *
     * 確定や削除や[F6]〜[F10]キーや無変換キーや候補表示やカーソル移動を振り分け印字可能キーは直接変換中なら確定後にサーバへ入力する
     *
     * @param keyval IBusキーシンボル
     * @param keycode evdevのキー番号
     * @param state IBusモディファイア状態
     * @return 消費した場合はTRUE
     */
    gboolean preeditKeyEvent(guint keyval, guint keycode, guint state);
    /**
     * @brief 候補フォーカス中のキーイベントを処理する
     *
     * 学習削除と候補の固定・解除と[Alt] + 数字選択と[Alt]と[Shift]の無操作を透過より先に検査する
     * 印字可能キーは保留表示を解決してから確定と再入力を行う
     *
     * @param keyval IBusキーシンボル
     * @param keycode evdevのキー番号
     * @param state IBusモディファイア状態
     * @return 消費した場合はTRUE
     */
    gboolean candidateKeyEvent(guint keyval, guint keycode, guint state);
    /**
     * @brief 候補を先頭の表記として固定する
     *
     * 固定できない場合は、一覧と選択を保って理由を一時的に表示する
     *
     * @param candidateIndex 固定する候補の番号 (負の場合は固定できる変換結果が無い)
     */
    void handlePinCandidate(int candidateIndex);
    /**
     * @brief 最後に固定した1段を解除して入力中の表示へ戻る
     *
     * 固定が無い場合は何もせず、候補の選択も保つ
     * 候補を選択しておらずカーソルが途中にある場合は、一時停止表示を保つ
     */
    void handleUnpin();

    /**
     * @brief サーバプロファイルを入力コンテキストごとに1回だけ遅延読込する
     *
     * FcitxのloadServerProfileに対応する
     * サーバ未準備時は組込み既定値を維持する
     * 非無効モードのときだけ記憶中の有効モードを更新する
     */
    void loadServerProfile();
    /**
     * @brief ホットキーでライブ変換をトグルする
     *
     * FcitxのhandleLiveConvertToggleに対応する
     * 同期取得と変更と保存で処理し失敗時は直前状態へ戻す
     * 組成があれば候補表示を作り直す
     */
    void handleLiveConvertToggle();
    /**
     * @brief ホットキーでZenzaiをトグルする
     *
     * 新しい状態はサーバが永続化する
     * 永続プロパティ更新に加えて新状態を一時的ヒントで表示する
     */
    void handleZenzaiToggle();
    /**
     * @brief 一時的なトグル通知を補助テキスト枠へ表示する
     *
     * IBusには全パネルが描画するFcitx 5式ポップアップが無いためibus-rimeと同じ方式で短時間だけ表示する
     * ワーカースレッド専用である
     *
     * @param text 表示するヒント文言
     */
    void showTransientHint(const std::string& text);
    /** @brief 表示中の一時的ヒント文言を消して補助表示を作り直す */
    void clearTransientHint();
    /**
     * @brief 保留中のヒント自動消去を取り消しヒント文言も捨てる
     *
     * リセットやフォーカス移動で古いヒントが次の補助テキスト更新時に蘇らないようにする
     */
    void cancelPendingHint();
    /**
     * @brief フォーカス中候補の学習メモリエントリを削除して同表示モードで作り直す
     *
     * @param globalIndex 削除対象の全体候補位置
     */
    void handleDeleteCandidateLearningData(int globalIndex);

    /**
     * @brief [F6]〜[F10]の組成変換を振り分けて直接変換モードに入る
     *
     * @param keyval IBusキーシンボル
     */
    void functionKeyHandler(guint keyval);
    /**
     * @brief 組成を指定文字種へ変換して候補表示を閉じる
     *
     * 保留表示を解決してから変換し直接変換突入後の確定に備えて強調preeditで表示する
     *
     * @param mode 変換対象の文字種
     * @return 変換結果を表示した場合はtrue (失敗時は表示と状態を変更しない)
     */
    bool directCharactorConversion(ConversionMode mode);
    /**
     * @brief [Ctrl]と[U] / [I] / [O] / [P] / [T]の直接変換を処理する
     *
     * FcitxのctrlShortcutHandlerに対応する
     * 対象キーなら直接変換モードに入り、それ以外の[Ctrl]キーは呼び出し元が転送できるよう偽を返す
     *
     * @param keyval IBusキーシンボル
     * @return 直接変換として消費した場合はtrue
     */
    bool ctrlShortcutHandler(guint keyval);
    /**
     * @brief リスト表示中にページ内[Alt]数字候補を選択する
     *
     * flushFirstは、Fcitxの素入力時分岐に対応し選択前に遅延合流表示を解決する
     * フォーカス済み分岐は振り分け時リストから選ぶため解決しない
     *
     * @param keyval IBusキーシンボル
     * @param flushFirst 選択前に保留表示を解決するならtrue
     */
    void selectPageLocalAltDigit(guint keyval, bool flushFirst);

    /**
     * @brief [Shift]と左右で文節境界を移動する
     *
     * 素入力モードと候補モードの両方で使う
     *
     * @param expand 境界を広げるならtrue
     */
    void moveSegmentBoundary(bool expand);

    /**
     * @brief 補助テキストをFcitx相当から畳んで再計算する
     *
     * AuxUpは候補フォーカス中は件数表示それ以外は下線付き生ひらがなである
     * AuxDownは直接入力表示と削除可否表示と[Tab]選択促しである
     */
    void updateAuxiliaryText();
    /**
     * @brief 結合済み補助テキストを送る
     *
     * @param text 表示する補助テキスト
     */
    void setAuxiliaryText(const std::string& text);
    /**
     * @brief 下線付きAuxUpとAuxDown接尾辞を結合した補助テキストを送る
     *
     * AuxUpのonCursor文字に任意の下線範囲を付け、Fcitxの下線指定のIBus相当として描画する
     *
     * @param auxUp 上段補助テキスト
     * @param underlineStart 下線開始の文字単位位置
     * @param underlineEnd 下線終了の文字単位位置
     * @param auxDown 下段補助テキスト接尾辞
     */
    void setAuxiliaryTextWithCursor(const std::string& auxUp,
                                    glong underlineStart, glong underlineEnd,
                                     const std::string& auxDown);
    /**
     * @brief 入力モードとZenzaiとライブ変換のプロパティを再登録する
     *
     * 登録前にサーバプロファイルを読み込み保存済み設定を即反映する
     */
    void registerProperties();
    /** @brief 現在の直接入力状態を入力モードプロパティへ送る */
    void updateInputModeProperty();

    /**
     * @brief 直接入力を表示中の場合のみ、入力モードの表示をサーバの状態へ合わせる
     *
     * 全体の確定と組成の初期化でサーバがかなへ戻った後に呼ぶ。
     */
    void refreshInputModeProperty();
    /**
     * @brief Zenzai有効状態を記録してプロパティへ送る
     *
     * @param enabled Zenzaiが有効ならtrue
     */
    void updateZenzaiProperty(bool enabled);
    /**
     * @brief 記録済み自動変換モードからライブ変換トグルプロパティを送る
     *
     * 無効以外では点検付きで送る
     */
    void updateLiveConvertProperty();

    /**
     * @brief 候補表示要求を予測と非予測で振り分ける
     *
     * ライブ変換表示だけが一時停止の対象であり、非予測変換は対象外である
     *
     * @param isSuggest 予測表示ならtrue
     * @param focusFirstCandidate 先頭候補へ即時フォーカスするならtrue
     * @return 候補表示を出した場合はtrue
     */
    bool showCandidateList(bool isSuggest, bool focusFirstCandidate = false);
    /**
     * @brief サーバ候補応答を状態とpreeditと候補テーブルへ反映する
     *
     * 有効モードでlive_textがある場合だけその表示を使えなければ、代替文言か生ひらがなを使用する
     * 通常下線preeditのカーソルは組成末尾 (Unicode符号点数) に置き、文節境界調整中の非予測表示だけ先頭に置く
     * focusFirstCandidateが真で候補があるときは、未フォーカスの通常下線表示を経由せず、
     * 先頭候補を選択強調したpreeditとフォーカス済み候補テーブルを1回ずつだけ送る
     *
     * @param response サーバ候補応答
     * @param fallback live_textが無い時に使用する代替表示で無ければ生ひらがなを使う
     * @param isSuggest 予測表示ならtrue
     * @param focusFirstCandidate 先頭候補へ即時フォーカスするならtrue
     * @return 候補表示を出した場合はtrue
     */
    bool applyCandidateResponse(
        const hazkey::commands::CandidatesResult& response,
        const std::optional<std::string>& fallback, bool isSuggest,
        bool focusFirstCandidate = false);
    /**
     * @brief 組成が残る場合だけ予測候補表示を作る
     *
     * 組成が空になった場合は状態を初期化する
     *
     * @param focusFirstCandidate 先頭候補へ即時フォーカスするならtrue
     */
    void showPreeditCandidateList(bool focusFirstCandidate = false);

    // ライブ変換の一時停止 (組成カーソルが末尾に無い場合)
    //
    // かなオフセットは変換後テキストへ写像できない (かな <-> 漢字は多対多) ため、推測位置にキャレットを描く代わりにライブ変換表示を止める:
    // カーソルが末尾へ戻るまで生かなを本物のキャレット付きで表示する
    // モード判定とキャレット計算は、"hazkey-frontend-common/composing_cursor_view.h"経由でfcitx5-hazkeyと共有し、両フロントエンドの乖離を防ぐ
    //
    // "fcitx5-hazkey/src/hazkey_state.h"内の同名ブロックと厳密に対応する

    /**
     * @brief 一時停止中の表示を描く
     *
     * 生かなと本物キャレットを表示し候補テーブルを出さない
     * livePreeditIndexを-1にして確定が画面どおりになるようにする
     * preeditカーソルは通常表示の末尾ではなくサーバ側の組成カーソル位置に置く
     *
     * @param parts サーバ側カーソル付き生ひらがな
     */
    void showPausedRawPreedit(
        const hazkey::frontend::ComposingTextWithCursor& parts);
    /**
     * @brief カーソルが末尾に無い時に一時停止表示を描く
     *
     * 描いたら真を返し呼び出し元が変換を実行しないようにする
     *
     * @return 一時停止表示を描いた場合はtrue
     */
    bool showPausedPreeditIfCursorInside();
    /**
     * @brief 組成カーソルを移動して再描画する
     *
     * 末尾到達で同期再変換ちょうど1回によりライブ変換へ復帰する
     * 既に末尾にいる前進移動はRPC無しで消費する
     *
     * @param offset 移動量で負は前向き正は後向き
     */
    void moveComposingCursor(int offset);
    /**
     * @brief 組成変更後の編集に続けて再描画する
     *
     * 末尾では通常の合流ライブ変換表示を予約する
     * 一時停止中は誰も見ない変換を計算せず一時停止表示だけ描き直す
     * 読みが空の場合は同期で描き直して初期化する
     */
    void refreshAfterComposingEdit();
    /**
     * @brief 保留中の候補更新を待機せず、入力と削除をプレエディットへ反映する
     *
     * 末尾の削除で表示中の文字列の末尾と対応が取れない場合は、表示を維持する
     * 候補テーブルは変更しない
     *
     * @param parts 最新の読み (カーソルは末尾)
     */
    void showProvisionalPreedit(
        const hazkey::frontend::ComposingTextWithCursor& parts);

    /**
     * @brief 入力と削除に続く表示専用リフレッシュの合流入口
     *
     * fcitx5-hazkey-communityのscheduleCandidateRefreshに対応する
     * バースト先頭要求は即時実行し速い連続要求は、最新優先の30[ms]後縁間引きで1回の遅延実行へ畳む
     * 純粋な方針は、Fcitx 5と共有しタイマ適合層だけが異なる
     * 各呼び出しに先立つ状態変更 (inputChar・deleteLeft・deleteRight) のRPCは同期で順序付きのままであり、遅延するのは候補表示の送出のみである
     *
     * @param isSuggest 予測表示ならtrue
     */
    void scheduleCandidateRefresh(bool isSuggest);
    /** @brief 遅延期限に達した保留表示リフレッシュを実行する */
    void firePendingCandidateRefresh();
    /**
     * @brief 最新に要求された表示種別を実行する
     *
     * 立ち上がり縁経路と遅延経路で共有する
     *
     * @param focusFirstCandidate 予測表示を先頭候補へ即時フォーカスするならtrue
     */
    void runPendingCandidateRefresh(bool focusFirstCandidate = false);
    /**
     * @brief 保留中の合流表示を捨てず即時実行する
     *
     * preeditを消費しようとする呼び出し元が古い最終同期値ではなく最新サーバ状態に基づいて動くようにする
     *
     * @param focusFirstCandidate 予測表示を先頭候補へ即時フォーカスするならtrue
     */
    void flushPendingRefresh(bool focusFirstCandidate = false);

    /**
     * @brief 非予測候補表示を作り先頭へフォーカスする
     *
     * 保留の遅延予測表示が後から上書きしないよう取り消す
     * サーバ側カーソルを末尾へ寄せてから取得する
     * 未フォーカスの通常下線表示を経由せず、先頭候補の選択強調を1回だけ送る
     */
    void showNonPredictCandidateList();
    /**
     * @brief 受け取った応答で非予測候補表示を作り先頭へフォーカスする
     *
     * 保留の遅延予測表示が後から上書きしないよう取り消す
     * 未フォーカスの通常下線表示を経由せず、先頭候補の選択強調を1回だけ送る
     *
     * @param response サーバ候補応答
     * @param hiragana live_textが無い時に使用する生ひらがな表示
     */
    void showNonPredictCandidateList(
        const hazkey::commands::CandidatesResult& response,
        const std::string& hiragana);
    /**
     * @brief 未フォーカス表示へフォーカスし無ければ非予測変換へ切り替える
     *
     * 遅延表示を先頭候補への即時フォーカス付きで先に解決して全打鍵を反映させる
     */
    void focusCandidates();
    /**
     * @brief 指定全体位置の候補を確定する
     *
     * 末尾読みが残る候補では非予測表示へ続け残らない候補では状態を初期化する
     *
     * @param globalIndex 確定対象の全体候補位置
     */
    void completeCandidate(int globalIndex);
    /**
     * @brief 現在フォーカス候補をpreeditへ反映して候補テーブルを送り直す
     */
    void updateCandidateCursor();
    /**
     * @brief 候補カーソルを進めて末尾の次は先頭へ回す
     *
     * 未フォーカス表示では先頭へフォーカスする
     */
    void advanceCandidateCursor();
    /**
     * @brief 候補カーソルを戻して先頭の前は末尾へ回す
     *
     * 未フォーカス表示では先頭へフォーカスする
     */
    void backCandidateCursor();
    /** @brief 次ページ開始位置へ移動する */
    void nextPage();
    /** @brief 前ページ開始位置へ移動する */
    void prevPage();
    /**
     * @brief 現在の候補スナップショットを世代付きでメインループへ送る
     *
     * テーブルは素朴なスナップショットからメインループ上でのみ構築するため、ワーカーはIBusLookupTableを所有しない
     */
    void pushLookupTable();
    /**
     * @brief 世代を進めて候補テーブル非表示をメインループへ送る
     */
    void clearLookupTable();
    /**
     * @brief 保留表示を取り消して全表示状態と組成を初期化する
     *
     * 取消窓を破棄してサーバへ新規組成を送る
     */
    void resetState();
    /**
     * @brief サーバ側の保留確定と取消窓を維持したままUIとローカル状態を初期化する
     *
     * 全確定後にnewComposingTextを送らず組成表示だけを閉じるために使う
     */
    void resetUiKeepPendingCommit();
    /**
     * @brief 確定取消の照合に使える有効な周囲テキストの写しを保持中か判定する
     *
     * 写しはibus-daemonがエンジンへ最後に転送した値で、境界以降に新しく届いたかは問わない
     *
     * @return 周囲テキスト対応かつ未破損UTF-8・範囲内カーソルの写しを保持していればtrue
     */
    bool surroundingAvailableForUndo() const;
    /**
     * @brief 周囲テキストの写しを確定取消の基準として返す
     *
     * @return 写しが取消照合に有効で選択が無ければ本文とカーソル位置、そうでなければstd::nullopt
     */
    std::optional<hazkey::frontend::SurroundingSnapshot> undoMirrorSnapshot() const;
    /**
     * @brief 全確定後の送出・UIリセット・取消窓記録を共通処理する
     *
     * @param outText アプリへ送出する確定文字列
     * @param preLiveText 確定直前のライブ周囲テキスト
     * @param preLiveCursor 確定直前のライブカーソル位置 (符号点単位)
     * @param preLiveAnchor 確定直前のライブアンカー位置 (符号点単位)
     * @param preLiveAvailable 確定直前のライブ周囲テキストが取消照合に有効ならtrue
     * @param preUndoBase 確定前の取消基準 (組成開始時の固定基準または写し) で、無ければ取消窓を作らない
     */
    void finishFullCommit(
        const std::string& outText, const std::string& preLiveText,
        int preLiveCursor, int preLiveAnchor, bool preLiveAvailable,
        const std::optional<hazkey::frontend::SurroundingSnapshot>& preUndoBase);
    /**
     * @brief 直前の全確定を取り消し、確定前の組成と入力モードを復元する
     *
     * @param undoApplyIdOut 非nullならメインループ適用照合用のIDを書き込む
     * @param undoAbortedAfterRpcOut 非nullなら境界変化やRPC後の不一致で中止した場合にtrueを書き込む
     * @param acceptedBoundaryEpoch メインループがキーを受け付けた時点の境界世代 (省略時は未指定)
     * @return 取消が成立してメインループ適用を予約した場合はtrue
     */
    bool handleUndoLastCommit(
        uint64_t* undoApplyIdOut = nullptr,
        bool* undoAbortedAfterRpcOut = nullptr,
        std::optional<uint64_t> acceptedBoundaryEpoch = std::nullopt);
    /** @brief 確定取消窓を破棄し、共有ガード側の追跡窓も同期して消去する */
    void clearLastCommitWindow();
    /** @brief 共有UndoLiveGuardの境界世代が受付時の世代と一致するか判定する */
    bool undoGuardBoundaryMatches(uint64_t expectedEpoch) const;
    /**
     * @brief 共有UndoLiveGuardの現在値が確定取消の実行条件を満たすか照合する
     *
     * @param window 照合対象の確定窓
     * @param expectedEpoch 要求する境界世代 (std::nulloptなら世代は検証せずoutEpochへ書き出す)
     * @param expectedSurroundingSeq 要求する周辺テキスト変化世代 (std::nulloptなら検証せずoutSurroundingSeqへ書き出す)
     * @param outEpoch 非nullなら観測した境界世代を書き込む
     * @param outSurroundingSeq 非nullなら観測した周辺テキスト変化世代を書き込む
     * @return 削除・復元を実行してよい状態ならtrue
     */
    bool undoGuardMatches(
        const hazkey::frontend::LastCommitWindow& window,
        std::optional<uint64_t> expectedEpoch,
        std::optional<uint64_t> expectedSurroundingSeq = std::nullopt,
        uint64_t* outEpoch = nullptr,
        uint64_t* outSurroundingSeq = nullptr) const;
    /**
     * @brief 未適用の確定取消がメインループ側で無効化されていないか確認し、無効なら確定せず破棄する
     */
    void reconcileUnappliedUndo();
    /**
     * @brief UI投稿を伴わずにローカル組成状態とサーバ組成を確定せず破棄する
     */
    void discardRestoredCompositionWithoutUi();
    /**
     * @brief 保留表示を解決して現在のpreeditを確定する
     */
    void commitPreedit();
    /**
     * @brief 指定テキストを確定としてメインループへ送る
     *
     * @param text 確定するテキスト
     */
    void commitText(const std::string& text);
    /**
     * @brief 素通しのテンキーの文字キーで、半角の文字を確定して組成を終える
     *
     * 呼び出し側が組成または選択中の候補を確定した後に呼ぶ
     * 確定した文字列と半角の文字を周辺テキストの固定内容へ積んでから、状態をリセットする
     *
     * @param keyval テンキーの文字キーのキーシンボル
     * @param committed 直前に確定した組成の文字列 (無ければ空)
     */
    void commitKeypadHalfwidthChar(guint keyval, const std::string& committed);
    /**
     * @brief 候補の選択中に次の入力を受けた時に、表示中の文字列をアプリへ確定する
     *
     * 保留リフレッシュを解決してから確定する
     * 通常変換の候補の表示と一致する時は、先にCOMMIT_CANDIDATEを1回送り、サーバに学習させる
     * resetState()は呼び出し側が続けて呼ぶ
     *
     * @return 確定した表示中の文字列 (秘匿入力欄のため中止した場合はnullopt)
     */
    std::optional<std::string> commitPreeditBeforeInput();
    /** @brief preedit非表示をメインループへ送る */
    void hidePreedit();
    /**
     * @brief 下線付きpreeditをメインループへ送る
     *
     * @param text 表示するpreedit文字列
     * @param startChar 下線開始の文字単位位置
     * @param endChar 下線終了の文字単位位置
     * @param cursorChar カーソルの文字単位位置
     * @param pinnedLen 先頭に固定している表記の文字数 (固定が無い場合は0)
     */
    void setPreeditUnderline(const std::string& text, glong startChar,
                             glong endChar, guint cursorChar,
                             glong pinnedLen = 0);
    /**
     * @brief 文字列全体を強調したpreeditを送る
     *
     * 直接文字変換用でありFcitxの強調表示に対応する
     *
     * @param text 表示するpreedit文字列
     */
    void setPreeditHighlighted(const std::string& text);
    /**
     * @brief 周囲テキスト追記付きでサーバ文脈を更新する
     *
     * 周囲テキスト非対応時は空文脈を送る
     *
     * @param append 追記する確定文字列で空なら現状のまま送る
     */
    void updateSurroundingText(const std::string& append = "");
    /**
     * @brief 周囲テキストを固定して、サーバへは送らずに送信用の内容を返す
     *
     * @param append 追記する確定文字列
     */
    hazkey::frontend::SurroundingSnapshot freezeSurroundingText(
        const std::string& append = "");
    /**
     * @brief 周囲テキストを境界以降に未着の状態へ戻す
     *
     * ibus-daemonは同じ値を再転送しないため、取消照合に使う写しは消さずに残す
     */
    void markSurroundingTextStale();
    /** @brief 周囲テキストの写しを不明として破棄する (秘匿入力用) */
    void forgetSurroundingText();
    /**
     * @brief UI変更をメインループ側レンダラへ送る
     *
     * 操作の受け付け後にフォーカスが離れた場合は、切り替え先の入力欄へ出力しないよう実行しない
     * クロージャは共有端点を値捕捉しthisを捕捉しないため滞留したクロージャが破棄済み状態に触れることはない
     *
     * @param fn メインループ上で実行するUI操作
     */
    void postUi(std::function<void(HazkeyUi&)> fn);
    /** @brief 安全入力中、切替通知済み、または切替前の操作ならtrue */
    bool secureInputActive() const {
        return secureInput_ || secureRequested_.load(std::memory_order_acquire) ||
               operationEpoch_ != contentEpoch_.load(std::memory_order_acquire);
    }
    bool discardIfSecureInput();
    /**
     * @brief IBusキーシンボルをUTF-8文字列へ変換する
     *
     * @param keyval IBusキーシンボル
     * @return 対応するUTF-8文字列で変換不能時は空文字列
     */
    static std::string utf8FromKeyval(guint keyval);
    /**
     * @brief 直接変換対象からサーバ用文字種を求める
     *
     * @param mode 直接変換対象
     * @return サーバ組成取得用の文字種
     */
    static hazkey::commands::GetComposingString::CharType charTypeFor(
        ConversionMode mode);

    // --- 協調オブジェクト ---
    std::shared_ptr<HazkeyUi> ui_;                              ///< メインループ側レンダラへの共有端点
    hazkey::frontend::SerialTaskExecutor* executor_ = nullptr;  ///< 動作する共有シリアルワーカーで所有しない
    HazkeyServerConnector& server_;                             ///< 共有サーバコネクタへの参照
    std::shared_ptr<UndoLiveGuard> undoGuard_;                  ///< メインループと共有する確定取消ガード (省略時はnullptr)
    std::vector<std::function<void(HazkeyUi&)>>* capturingUiBatch_ = nullptr;  ///< 確定取消のUI操作を一括捕捉する先 (通常はnullptr)

    // --- 候補リスト状態 ---
    std::vector<HazkeyCandidate> candidates_;                   ///< 候補一覧のスナップショット
    int pageSize_ = 0;                                          ///< 1ページの候補数
    int cursorIndex_ = -1;                                      ///< 全体カーソル位置で未フォーカス時は負
    bool listVisible_ = false;                                  ///< 候補テーブルを表示中か
    bool currentListIsSuggest_ = false;                         ///< 表示中リストが予測変換か

    // --- 候補リフレッシュ合流 ---
    hazkey::frontend::CandidateRefreshCoalescer refreshCoalescer_;                                                   ///< 表示間引き方針で単一ワーカー上でのみ触る
    hazkey::frontend::SerialTaskExecutor::Token refreshToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken; ///< 予約済み遅延表示タスクのトークン
    bool pendingRefreshIsSuggest_ = true;                                                                            ///< 保留表示の種別で真は予測表示
    bool executingPendingRefresh_ = false;                                                                           ///< 保留表示の実行中だけ真
    uint64_t lookupGeneration_ = 0;                                                                                  ///< 候補の内容の世代でクリック照合に使用する
    bool pinned_ = false;  ///< 先頭の表記を固定中か (補助表示の更新時の値)
    std::string transientHintText_;                                                                                  ///< 一時的トグルヒント文言で空は無し
    hazkey::frontend::SerialTaskExecutor::Token hintToken_ = hazkey::frontend::SerialTaskExecutor::kInvalidToken;    ///< ヒント自動消去タスクのトークン

    // --- 組成 ---
    std::string preeditText_;                   ///< 表示中のpreedit文字列
    std::string shownReading_;                  ///< 表示中のプレエディットに対応する読み (仮のプレエディットの作成に使用する)
    int livePreeditIndex_ = -1;                 ///< 表示中live_textの候補位置で非表示時は負
    bool isDirectConversionMode_ = false;       ///< 直接文字変換の表示中か

    // --- モディファイア・文節境界 ---
    bool shiftPressedAlone_ = false;            ///< Shift単体押下を記録中か
    bool isClauseBoundaryAdjusting_ = false;    ///< 文節境界調整の表示中か

    // --- 周囲テキスト・ケーパビリティ・カーソル ---
    std::string surroundingText_;               ///< ibus-daemonが最後に転送した周囲テキストの写し (初期値はデーモンと同じ空文字列)
    guint surroundingCursor_ = 0;               ///< 周囲テキスト先頭からの文字単位カーソル位置
    guint surroundingAnchor_ = 0;               ///< 周囲テキスト先頭からの文字単位アンカー位置
    bool hasSurroundingText_ = false;           ///< 境界 (reset・フォーカス移動等) 以降に周囲テキストが新しく届いたか
    bool surroundingRequestedSinceFocus_ = false;  ///< フォーカス取得後に周辺テキストを要求済みか
    bool surroundingValidForUndo_ = true;       ///< 写しが既知で未破損UTF-8かつ範囲内位置のため取消照合に使えるか
    std::optional<hazkey::frontend::LastCommitWindow> lastCommit_;  ///< 直前全確定の取消窓 (1件のみ保持)
    bool lastCommitPostObserved_ = false;       ///< 現在の取消窓に対して確定後の周辺テキスト一致を1回以上観測したか
    uint64_t nextUndoApplyId_ = 0;              ///< メインループ適用照合用IDの採番カウンタ
    uint64_t unconfirmedUndoId_ = 0;            ///< メインループでの適用確認待ちにある確定取消ID (0はなし)
    uint64_t unconfirmedUndoEpoch_ = 0;         ///< 適用確認待ちの確定取消が開始時に観測した境界世代
    uint64_t unconfirmedUndoSurroundingSeq_ = 0;  ///< 適用確認待ちの確定取消が開始時に観測した周辺テキスト変化世代
    std::optional<hazkey::frontend::LastCommitWindow> unconfirmedUndoWindow_;  ///< 適用確認待ちの確定窓
    std::atomic<uint64_t> appliedUndoId_{0};    ///< メインループが実際に削除・復元を適用した最新の確定取消ID
    bool secureInput_ = false;                  ///< 安全入力中は周囲テキストと確定を抑止する
    std::atomic<bool> secureRequested_{false};  ///< メインループが通知した安全入力 (requestSecureInput())
    std::atomic<uint64_t> contentEpoch_{0};     ///< 入力コンテキスト切替世代 (任意スレッドから更新)
    uint64_t operationEpoch_ = 0;               ///< 現在のワーカー操作が開始した入力コンテキスト世代
    std::atomic<uint64_t> focusEpoch_{0};       ///< フォーカス離脱・無効化ごとに進む世代 (任意スレッドから更新)
    uint64_t operationFocusEpoch_ = 0;          ///< 現在のワーカー操作を受け付けた時点のフォーカス世代
    hazkey::frontend::CompositionSurroundingFreeze
        surroundingFreeze_;                     ///< 組成開始時に固定した周囲テキスト (preedit混入の防止)
    guint caps_ = 0;                            ///< 通知済みIBusケーパビリティ集合
    bool capsKnown_ = false;                    ///< ケーパビリティ通知を受け取ったか
    gint cursorX_ = 0;                          ///< カーソルのX座標
    gint cursorY_ = 0;                          ///< カーソルのY座標
    gint cursorW_ = 0;                          ///< カーソルの幅
    gint cursorH_ = 0;                          ///< カーソルの高さ

    // --- ホットキー・プロファイル ---
    HotkeySpec liveConvertHotkey_{};            ///< ライブ変換トグルホットキー
    HotkeySpec zenzaiToggleHotkey_{};           ///< Zenzaiトグルホットキー
    HotkeySpec acceptPredictionHotkey_{};       ///< 候補の固定ホットキー
    HotkeySpec unpinCandidateHotkey_{};         ///< 候補の固定の解除ホットキー (無効時は照合しない)
    HotkeySpec deleteLearningHotkey_{};         ///< 学習削除ホットキー
    HotkeySpec kanaCycleHotkey_{};              ///< カナ種切替ホットキー (無効時は照合しない)
    HotkeySpec fullwidthDirectHotkey_{};        ///< 全角の直接入力の切替ホットキー (無効時は照合しない)
    HotkeySpec undoCommitHotkey_{};             ///< 確定取消ホットキー (無効時は照合しない)
    bool candidateDigitKeyMovesCursor_ = false; ///< 候補選択中の数字キーはカーソル移動のみか (falseは選択して確定)
    bool kanaDigitRowInput_ = false;            ///< 候補選択中もメインキーの数字段でかなを入力するか
    bool jisKanaKeymapEnabled_ = false;         ///< 組み込みの「JIS Kana」が有効か
    hazkey::commands::CurrentInputModeInfo::InputMode shownInputMode_ =
        hazkey::commands::CurrentInputModeInfo_InputMode_NORMAL;  ///< 入力モードの表示へ最後に反映した値
    hazkey::config::Profile::KeypadInputMode keypadInputMode_ = hazkey::config::Profile::KEYPAD_INPUT_PASSTHROUGH;  ///< テンキーの入力方法 (素通し・半角・全角)
    bool serverProfileLoaded_ = false;          ///< サーバプロファイルを読込済みか

    // --- キャッシュ ---
    bool cachedZenzaiEnabled_ = false;          ///< 記録済みZenzai有効状態
    bool cachedRightContext_ = false;           ///< 記録済みZenzai右文脈の有効状態
    ///< 記録済み自動変換モード
    hazkey::config::Profile_AutoConvertMode cachedAutoConvertMode_ = hazkey::config::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS;
    ///< 記録済み生ひらがな補助表示モード
    hazkey::config::Profile_AuxTextMode cachedAuxTextMode_ = hazkey::config::Profile_AuxTextMode_AUX_TEXT_SHOW_WHEN_CURSOR_NOT_AT_END;
};

}  // namespace hazkey::ibus

#endif  // IBUS_HAZKEY_HAZKEY_STATE_H
