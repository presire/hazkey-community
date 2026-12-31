#ifndef MAINWINDOW_H
#define MAINWINDOW_H

/**
 * @file mainwindow.h
 * @brief hazkey-settingsのメイン設定ウィンドウを宣言する
 *
 * サーバ設定、入力方式、ユーザ辞書、Zenzaiモデル管理を1つのQWidgetに集約する
 * 編集内容は、[Apply]または[OK]ボタンを押下するまでサーバへ送信しない
 *
 * 設定画面は常にprofiles[0]のみを対象とする
 */

#include <QAbstractButton>
#include <QCloseEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QProgressDialog>
#include <QPushButton>
#include <QSet>
#include <QString>
#include <QVector>
#include <QWidget>
#include "serverconnector.h"
#include "userdict_model.h"
#include "zenzai_models.h"
#include "basic_input_style.h"

class LearningHistoryDialog;

/**
 * @enum ZenzaiReloadOutcome
 * @brief モデル再読み込み要求の結果 (アプリケーション終了による中断は成功・失敗と区別する)
 */
enum class ZenzaiReloadOutcome {
    Succeeded,  ///< サーバが成功を返した
    Failed,     ///< 通信失敗・失敗応答・再入
    Aborted     ///< アプリケーション終了中のため中断した (結果は無効)
};

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

/**
 * @class MainWindow
 * @brief hazkey-serverの現在設定を編集するメインウィンドウ
 *
 * currentConfig_を編集用の作業コピーとして保持し、currentProfile_は常にそのprofiles[0]を借用する
 * このUIにはプロファイルの切り替え・追加・削除はない
 *
 * [Apply]ボタンは編集を保存してウィンドウを開いたままにし、[OK]ボタンは保存に成功した場合のみ閉じる
 * [Cancel]ボタンは未保存の作業コピーを破棄して閉じ、[Reset]ボタンはサーバ提供の既定設定をプレビューする
 *
 * 一時ダイアログはQPointerで追跡し、破棄後のポインタを使用しない
 */
class MainWindow : public QWidget {
    Q_OBJECT

   public:
    /**
     * @brief 親ウィジェットを設定してUIとサーバ設定を初期化する
     * @param parent このウィンドウを所有する親ウィジェット、なければnullptr
     */
    MainWindow(QWidget* parent = nullptr);
    /** @brief 進行中のダウンロードを中止し、所有する生成UIを破棄する */
    ~MainWindow();

   protected:
    /**
     * @brief ウィンドウを閉じる際、実行中のサーバRPCを中断してから基底クラスの処理へ委譲する
     *
     * 作業スレッドに応答待ちのRPC (最長120秒) があると、終了処理がタイムアウトまで待たされる
     * そのためServerConnector::cancelPendingTransaction()で応答待ちを直ちに打ち切る
     * RPCが実行中でなければ打ち切りは何もしない
     *
     * @param event 閉じるイベント
     */
    void closeEvent(QCloseEvent* event) override;

   private slots:
    /**
     * @brief ダイアログボタン種別に応じて[Apply]、[OK]、[Cancel]ボタンの操作を実行する
     * @param button 押下されたダイアログボタン
     */
    void onButtonClicked(QAbstractButton* button);
    /**
     * @brief 履歴利用の有効状態に従って関連コントロールを切り替える
     * @param enabled 履歴利用を有効にする場合はtrue
     */
    void onUseHistoryToggled(bool enabled);
    /**
     * @brief テンキーを素通りするかに従って[全角/半角]の選択の有効状態を切り替える
     * @param passthrough テンキーを素通りする場合はtrue
     * @note 素通りの間はコンボボックスとそのラベルを無効化し、選択中のインデックスは保持する
     */
    void onKeypadPassthroughToggled(bool passthrough);
    /**
     * @brief カスタムZenzai重みの利用状態に従ってパス入力の有効状態を切り替える
     * @param enabled カスタム重みを利用する場合はtrue
     */
    void onUseZenzaiCustomWeightToggled(bool enabled);
    /** @brief Zenzai重みファイルの選択ダイアログを開く */
    void onBrowseZenzaiWeightPath();
    /** @brief 選択済み入力テーブルを有効一覧へ移動する */
    void onEnableTable();
    /** @brief 選択済み入力テーブルを利用可能一覧へ戻す */
    void onDisableTable();
    /** @brief 有効入力テーブルの選択項目を上へ移動する */
    void onTableMoveUp();
    /** @brief 有効入力テーブルの選択項目を下へ移動する */
    void onTableMoveDown();
    /** @brief 有効入力テーブルの選択に合わせて操作ボタンを更新する */
    void onEnabledTableSelectionChanged();
    /** @brief 利用可能入力テーブルの選択に合わせて操作ボタンを更新する */
    void onAvailableTableSelectionChanged();
    /** @brief 選択済みキーマップを有効一覧へ移動する */
    void onEnableKeymap();
    /** @brief 選択済みキーマップを利用可能一覧へ戻す */
    void onDisableKeymap();
    /** @brief 有効キーマップの選択項目を上へ移動する */
    void onKeymapMoveUp();
    /** @brief 有効キーマップの選択項目を下へ移動する */
    void onKeymapMoveDown();
    /** @brief 有効キーマップの選択に合わせて操作ボタンを更新する */
    void onEnabledKeymapSelectionChanged();
    /** @brief 利用可能キーマップの選択に合わせて操作ボタンを更新する */
    void onAvailableKeymapSelectionChanged();
    /** @brief サブモード開始文字の変更をBasicとAdvancedの状態へ反映する */
    void onSubmodeEntryChanged();
    /** @brief Basic入力方式の選択をAdvanced設定へ同期する */
    void onBasicInputStyleChanged();
    /** @brief Basicの各設定変更をAdvanced設定へ同期する */
    void onBasicSettingChanged();
    /** @brief Basicの入力方式設定を既定の選択 (各項目の先頭) へ戻す */
    void resetInputStyleToDefault();
    /** @brief 特殊変換の全チェックを有効にする */
    void onCheckAllConversion();
    /** @brief 特殊変換の全チェックを無効にする */
    void onUncheckAllConversion();
    /** @brief 現在のプロファイルの学習履歴を確認後に全削除する */
    void onClearLearningData();
    /** @brief 学習履歴を選択削除するダイアログを表示する */
    void onSelectiveLearningHistory();
    /** @brief ユーザ辞書の新規エントリを追加する */
    void onUserDictAdd();
    /** @brief 選択中のユーザ辞書エントリを編集する */
    void onUserDictEdit();
    /** @brief 選択中のユーザ辞書エントリを確認後に削除する */
    void onUserDictDelete();
    /** @brief TSVファイルからユーザ辞書エントリを統合する */
    void onUserDictImport();
    /** @brief 現在のユーザ辞書エントリをTSVへ書き出す */
    void onUserDictExport();
    /** @brief ユーザ辞書の選択状態に合わせて削除ボタンを更新する */
    void onUserDictSelectionChanged();
    /**
     * @brief ユーザ辞書利用の有効状態に従って、辞書UIを切り替える
     * @param enabled ユーザ辞書を利用する場合はtrue
     */
    void onUseUserDictToggled(bool enabled);
    /** @brief Zenzaiモデルの選択、ダウンロード、削除ダイアログを開く */
    void onDownloadZenzaiModel();
    /**
     * @brief 現在のモデルダウンロード進捗を表示する
     * @param bytesReceived 受信済みバイト数
     * @param bytesTotal サーバが通知した総バイト数
     */
    void onDownloadProgress(qint64 bytesReceived, qint64 bytesTotal);
    /** @brief 完了したモデルをSHA256検証して管理先へ保存する */
    void onDownloadFinished();
    /**
     * @brief モデルダウンロードの失敗または取り消し後のUI状態を復旧する
     * @param error 発生したネットワークエラー種別
     */
    void onDownloadError(QNetworkReply::NetworkError error);
    /**
     * @brief 到着した受信断片を一時ファイルへ追記する
     *
     * @details currentDownload_のreadyReadで呼び出され、本文全体はメモリに保持しない
     *          一時ファイルは初回の受信時に保存先ディレクトリ直下へ作成する
     *          完全性は受信時ではなく、確定の直前にディスク上の内容から検証する
     *          書き出しに失敗した場合はdownloadFileError_に理由を記録して応答を中断する
     */
    void onDownloadReadyRead();
    /** @brief サーバ既定設定を取得して保存前のプレビューとして反映する */
    void onResetConfiguration();

   private:
    /** @brief UIのシグナルと各スロットを1箇所で接続する */
    void connectSignals();
    /**
     * @brief サーバ設定または既存作業コピーをUIへ読み込む
     * @param fetchConfig trueならサーバから作業コピーを再取得する
     * @return 設定の取得とUIへの反映に成功した場合はtrue
     */
    bool loadCurrentConfig(bool fetchConfig = true);
    /**
     * @brief UIの作業コピーをサーバへ保存し、成功時に基準状態を更新する
     * @return サーバへの保存と基準状態の更新に成功した場合はtrue
     */
    bool saveCurrentConfig();
    /** @brief 入力テーブル一覧の操作シグナルと初期ボタン状態を準備する */
    void setupInputTableLists();
    /** @brief プロファイルの入力テーブルを有効・利用可能一覧へ展開する */
    void loadInputTables();
    /** @brief 有効入力テーブル一覧の順序をプロファイルへ書き戻す */
    void saveInputTables();
    /** @brief 入力テーブルの選択と順序に応じて操作ボタンを更新する */
    void updateTableButtonStates();
    /** @brief キーマップ一覧の操作シグナルと初期ボタン状態を準備する */
    void setupKeymapLists();
    /** @brief プロファイルのキーマップを有効・利用可能一覧へ展開する */
    void loadKeymaps();
    /** @brief 有効キーマップ一覧の順序をプロファイルへ書き戻す */
    void saveKeymaps();
    /** @brief キーマップの選択と順序に応じて操作ボタンを更新する */
    void updateKeymapButtonStates();
    /** @brief Basicの選択値からAdvancedのキーマップと入力テーブルを再構成する */
    void syncBasicToAdvanced();
    /** @brief Advanced設定がBasicで表現できる場合に選択値へ逆同期する */
    void syncAdvancedToBasic();
    /** @brief Basic UIで表現できないAdvanced設定の警告を表示する */
    void showBasicModeWarning();
    /** @brief Basic UIの互換性警告を非表示にする */
    void hideBasicModeWarning();
    /**
     * @brief Basic設定タブと関連操作の有効状態を切り替える
     * @param enabled Basic設定タブを操作可能にする場合はtrue
     */
    void setBasicTabEnabled(bool enabled);
    /**
     * @brief かなモードの制限に応じてBasicコンボの有効状態とツールチップを切り替える
     * @param isKana かなモードならtrue (数字・記号・引用符・括弧を無効化し、句読点は説明のみ表示する)
     */
    void updateKanaModeControls(bool isKana);
    /** @brief 有効なキーマップに[JIS Kana]があるかに応じてかな数字段のチェックボックスを切り替える */
    void updateKanaDigitRowInputUi();
    /**
     * @brief Basicタブのコンボから現在の選択インデックスを読み出す
     * @return Basicタブのコンボ選択値
     */
    BasicInputStyleSelection currentBasicSelection() const;
    /**
     * @brief サーバ報告の利用可能キーマップをヘルパーのエントリ列へ変換する
     * @return 利用可能キーマップのエントリ列
     */
    QVector<BasicAvailableEntry> availableKeymapEntries() const;
    /**
     * @brief サーバ報告の利用可能入力テーブルをヘルパーのエントリ列へ変換する
     * @return 利用可能入力テーブルのエントリ列
     */
    QVector<BasicAvailableEntry> availableTableEntries() const;
    /**
     * @brief プロファイルの有効キーマップをヘルパーのエントリ列へ変換する
     * @return 有効キーマップのエントリ列
     */
    QVector<BasicProfileEntry> enabledKeymapEntries() const;
    /**
     * @brief プロファイルの有効入力テーブルをヘルパーのエントリ列へ変換する
     * @return 有効入力テーブルのエントリ列
     */
    QVector<BasicProfileEntry> enabledTableEntries() const;
    /**
     * @brief 組み込みキーマップ名をUI用に翻訳する
     * @param keymapName 翻訳候補のキーマップ名
     * @param isBuiltin 組み込みキーマップならtrue
     * @return 組み込み名は翻訳済み文字列、それ以外は元の名前
     */
    QString translateKeymapName(const QString& keymapName, bool isBuiltin);
    /**
     * @brief 組み込み入力テーブル名をUI用に翻訳する
     * @param tableName 翻訳候補の入力テーブル名
     * @param isBuiltin 組み込み入力テーブルならtrue
     * @return 組み込み名は翻訳済み文字列、それ以外は元の名前
     */
    QString translateTableName(const QString& tableName, bool isBuiltin);
    /**
     * @enum BannerKind
     * @brief 警告表示の種類 (左端の線と背景の色味が変化する)
     */
    enum class BannerKind {
        Warning,  ///< 警告
        Info      ///< 案内
    };
    /**
     * @brief 任意の操作ボタンを含む警告表示用ウィジェットを生成する
     * @param message 表示する警告本文
     * @param kind 警告か案内か
     * @param buttonText 追加操作ボタンの表示文字列、空ならボタンを追加しない
     * @param buttonCallback 追加ボタン押下時の処理、空ならボタンを追加しない
     * @return 呼び出し元がレイアウトへ追加する新しい警告ウィジェット
     * @note 背景と文字色はテーマに従うため、ライト・ダークのどちらでも読める
     */
    QWidget* createWarningWidget(
        const QString& message, BannerKind kind,
        const QString& buttonText = QString(),
        std::function<void()> buttonCallback = nullptr);
    /**
     * @brief ユーザ辞書TSVのパスを返し、設定ディレクトリが無ければ作成する
     * @return XDG設定ディレクトリ配下のユーザ辞書ファイルパス
     */
    static QString userDictFilePath();
    /** @brief ユーザ辞書TSVを読み込み、メモリ上のエントリ一覧を置き換える */
    void loadUserDictFromDisk();
    /**
     * @brief メモリ上のユーザ辞書をアトミックにTSVへ保存する
     * @return ファイルの書き込みと置換に成功した場合はtrue
     */
    bool saveUserDictToDisk();
    /** @brief メモリ上のユーザ辞書を表ウィジェットへ再描画する */
    void refreshUserDictTable();
    /**
     * @brief ユーザ辞書エントリ編集ダイアログで入力を検証して反映する
     * @param entry 編集対象であり、確定時には検証済みの内容へ更新されるエントリ
     * @param title ダイアログタイトル
     * @return 入力が確定され、entryを更新した場合はtrue
     */
    bool editUserDictEntryDialog(UserDictEntry& entry, const QString& title);
    /** @brief ユーザ辞書タブの表とファイル由来の初期状態を準備する */
    void setupUserDict();
    /**
     * @brief currentConfig_のZenzai稼働情報に合わせてAIタブの警告とZenzai操作の有効状態を更新する
     *
     * プロファイル由来のウィジェット値やdirty基準には触れないため、
     * モデル管理ダイアログの確定後にZenzai実行時情報のみを更新する用途にも呼び出し可能
     */
    void updateZenzaiAvailabilityUi();
    /**
     * @brief 有効なニューラル変換モデルの条件付け対応可否に合わせて条件欄の状態を更新する
     *
     * @details AIタブ全体が利用可能な場合に限り、話題・文体・好みの入力欄とラベルを切り替える
     *          カスタム重みはファイル名とGGUFのアーキテクチャ (rwkv7はNagamochi) で判定し、
     *          管理モデルはカタログのsupportsConditioningを使用する (不明なモデルは有効扱い)
     *          ユーザープロファイルは非対応モデル (Jinen系) でも常に有効にし、挙動をツールチップで示す
     *          非対応の場合はサーバ側で左文脈の先頭 (末尾25文字) に折り込まれる
     *          UI状態を読み取るのみでdirtyには触れない
     */
    void updateConditioningUi();
    /**
     * @brief 右文脈とアラインメント区切りのチェックボックス・ラベルの有効状態を更新する
     *        Nagamochiの訂正履歴とユーザ辞書の語の履歴の2項目も、同じ契機で更新する
     *
     * @details AIタブ全体が利用可能な場合に限り、チェック状態は変更せず有効状態と表示のみ切り替える
     *          カスタム重みはファイル名とGGUFのアーキテクチャ (RWKV-7はNagamochi) で推定し、
     *          管理モデルはカタログのsupportsRightContextとsupportsAlignmentSeparatorを使用する
     *
     *          右文脈はモデルが対応し、かつ「文脈変換を使用」がONの時のみ有効
     *          アラインメント区切りはモデルの厳格な対応判定 (判別不能は非対応) のみで有効化し、文脈変換には連動しない
     *          非対応モデルや文脈変換OFFの場合は、理由をツールチップで示す
     *          Nagamochiの2項目は、有効なモデル (カスタム重み使用時はそのファイル) がNagamochiの時のみ表示する
     *          UI状態を読み取るのみでdirtyには触れない
     */
    void updateRightContextUi();
    /**
     * @brief GPUスリープ防止の可否に合わせてチェックボックス・ラベル・間隔の有効状態を更新する
     *
     * @details 警告バナーやAIタブ全体の有効状態とは独立に、毎回currentConfig_の実行時情報から判定する
     *          バックエンドにVulkanのGPUを選択している時のみチェックボックスを有効にし、
     *          さらにONの時のみ間隔を有効にする
     *          無効化しても、チェック状態と間隔の値は保持する
     *          UI状態を読み取るのみでdirtyには触れない
     */
    void updateGpuKeepaliveUi();
    /**
     * @brief ニューラル変換の有効状態に合わせて候補の固定・解除ホットキーの有効状態とツールチップを更新する
     *
     * @details ニューラル変換が有効かつチェックされている時のみ入力欄とラベルを有効にする
     *          無効化してもキーの値は保持する
     *          UI状態を読み取るのみで、保存や未保存変更の判定には影響しない
     */
    void updateCandidatePinHotkeysUi();
    /**
     * @brief ニューラル変換の有効状態に合わせて英字の名前の変換の有効状態とツールチップを更新する
     *
     * @details ニューラル変換が有効かつチェックされている時のみチェックボックスを有効にする
     *          無効化してもチェック状態は保持する
     *          UI状態を読み取るのみで、保存や未保存変更の判定には影響しない
     */
    void updateRomanNameConversionUi();
    /**
     * @brief ニューラル変換が有効かつチェックされているかを返す
     * @return [AI]タブのニューラル変換が操作可能で、チェックされている場合はtrue
     */
    bool isNeuralConversionChecked() const;
    /** @brief ディスク状態とダウンロード状態からモデル管理ダイアログのボタンを復元する */
    void refreshZenzaiDialogButtonStates();
    /** @brief ダイアログ用のダウンロード済みモデル確認結果をディスクから再作成する */
    void refreshZenzaiDownloadedSnapshot();
    /**
     * @brief 存在するモデル管理ダイアログを優先してメッセージボックスの親にする
     * @return 有効なモデル管理ダイアログ、なければこのMainWindow
     */
    QWidget* zenzaiDialogParent() const;
    /**
     * @brief 選択されたモデルのダウンロードを開始する
     *
     * @details 旧形式カスタムモデルの退避を確認し、URL・SHA256・期待バイト数・キーを記録してから
     *          ネットワーク要求を作成する
     *          要求の応答が確立するまでは、zenzaiDownloadPending_でモデル管理ダイアログの操作をロックする
     *
     * @param key ダウンロードするアーティファクトのモデルキー
     */
    void beginZenzaiModelDownload(const QString& key);
    /**
     * @brief 選択されたモデルの削除を確認して実行する
     *
     * @details アクティブなモデルを削除した場合は、サーバへモデル再読み込みを要求する
     *          削除に成功した場合は、ダイアログを閉じずにその場で表示を更新する
     *
     * @param key 削除するアーティファクトのモデルキー
     * @param dialog 表示更新対象のモデル管理ダイアログ、なければnullptr
     */
    void requestZenzaiModelDeletion(const QString& key, QDialog* dialog);
    /**
     * @brief サーバへのモデル再読み込み要求を、GUIスレッドを止めずに実行する
     *
     * @details 再読み込みRPCは最大120秒かかるため、runServerCallAsync() (async_server_call.h) で
     *          作業スレッドに移し、完了まではウィンドウモーダルな待機ダイアログを表示する
     *          呼び出し側は同期的に結果を受け取る
     *          作業スレッドの終了を待機してから戻るため、server_はRPCの実行中に破棄されない
     *          他のサーバ呼び出しの実行中は、再入防止によりFailedを返す
     *
     *          アプリケーション終了中に完了前に戻った場合はAbortedを返す
     *          その場合、呼び出し側はモデル管理ダイアログに触れてはならない
     *
     * @param dialogParent 待機ダイアログの親 (モデル管理ダイアログ等)
     * @return 再読み込みの結果
     */
    ZenzaiReloadOutcome reloadZenzaiModelAsync(QWidget* dialogParent);
    /**
     * @brief 受信一時ファイルを遅延生成する
     * @return ストリームを利用可能ならtrue、生成に失敗したらfalse
     *
     * @details 失敗時はdownloadFileError_に理由を記録する
     *          保存先が自UID所有の実ディレクトリでなければ中止し、group/otherの書き込み権限は外す
     *          その直下に権限0600の一時ファイルを新規作成する
     *          古い一時ファイルやリンクは削除するため、再試行時に古い部分ファイルは残らない
     */
    bool ensureDownloadStream();
    /**
     * @brief 受信断片を一時ファイルへ書き出し、受信バイト数を更新する
     * @param chunk 書き出す断片
     * @return すべて書き出せたらtrue、失敗時はdownloadFileError_に理由を記録してfalse
     */
    bool writeDownloadChunk(const QByteArray& chunk);
    /**
     * @brief 受信ストリームの記述子を閉じる
     *
     * @details ディスク上の一時ファイルは残す (確定または破棄は呼び出し元が行う)
     *          受信バイト数と書き出しエラーの記録は保持する
     */
    void closeDownloadStream();
    /**
     * @brief 受信ストリームを閉じて部分的な一時ファイルを削除する
     *
     * @details 中断・エラー・取り消しの経路で呼び出し、受信バイト数と書き出しエラーの記録も消去する
     */
    void discardPartialDownload();
    /**
     * @brief UI読み込み中のdirty判定を抑止するガードを設定する
     * @param loading 設定読み込みまたは内部同期中ならtrue
     */
    void setConfigLoading(bool loading);
    /** @brief 現在のUI状態を保存済み設定との比較基準として記録する */
    void updateBaseline();
    /** @brief 基準との差分から[Apply]ボタンの有効状態を再計算する */
    void recomputeDirtyState();
    /**
     * @brief UIが表す通常設定と一覧順序を構造的な比較キーへ直列化する
     * @return dirty判定で比較するコンパクトJSON形式の状態キー
     */
    QString uiStateKey() const;
    /**
     * @brief ボタンボックスに属する[Apply]ボタンを取得する
     * @return [Apply]ボタン、ボタンボックスがなければnullptr
     */
    QPushButton* applyButton() const;
    Ui::MainWindow* ui_;                                     ///< AUTOUIC生成のUI (デストラクタで明示的に削除する)
    ServerConnector server_;                                 ///< 設定RPC・学習履歴操作・モデル再読み込み用のコネクター
    hazkey::config::CurrentConfig currentConfig_;            ///< サーバから取得した設定の編集用作業コピー
    hazkey::config::Profile* currentProfile_;                ///< currentConfig_のprofiles[0]を指す非所有ポインタ
    bool isUpdatingFromAdvanced_;                            ///< Advancedからの反映中にBasic側の再入同期を防ぐガード
    bool isLoadingConfig_;                                   ///< 設定読み込み・内部同期中にdirty基準を変更しないガード
    QString baselineKey_;                                    ///< 最後に取得または保存に成功したUI状態の比較キー
    QNetworkAccessManager* networkManager_;                  ///< 通信マネージャー (Qt親子関係で本ウィンドウが所有する)
    QNetworkReply* currentDownload_;                         ///< 実行中のモデル取得のreply (完了・エラー時に解放する)
    QProgressDialog* downloadProgressDialog_;                ///< モデル取得中の進捗ダイアログ (終了時に破棄する)
    QString zenzaiModelPath_;                                ///< Zenzaiモデルのパス (現状は未使用)
    QPointer<QDialog> zenzaiModelDialog_;                    ///< モデル管理ダイアログ (非所有、破棄時は自動でnull)
    QSet<QString> zenzaiDownloadedSnapshot_;                 ///< 現在のモデル管理ダイアログ用のダウンロード済み確認結果
    QPointer<LearningHistoryDialog> learningHistoryDialog_;  ///< 学習履歴ダイアログ (非所有、破棄時は自動でnull)
    QString currentDownloadUrl_;                             ///< 選択したモデルのダウンロードURL
    QString currentDownloadExpectedSha256_;                  ///< 取得完了後に検証する期待SHA256値
    qint64 currentDownloadExpectedBytes_ = 0;                ///< 期待バイト数 (0以下は一致検証を省略し、既定の上限を適用する)
    QString currentDownloadKey_;                             ///< 保存先と選択状態に使用するモデルキー
    bool zenzaiDownloadPending_ = false;                     ///< 応答確立前にモデル管理ダイアログを操作不能にする印
    int downloadDirectoryFd_ = -1;                           ///< 検証済み保存先ディレクトリの記述子 (未使用は-1)
    int downloadTempFd_ = -1;                                ///< 受信一時ファイルの記述子 (未使用は-1)
    QString downloadTempName_;                               ///< 保存先ディレクトリ直下の受信一時ファイル名
    qint64 downloadReceivedBytes_ = 0;                       ///< 一時ファイルへ書き出した受信バイト数
    QString downloadFileError_;                              ///< 保存失敗・サイズ超過の理由 (空なら正常)
    QVector<UserDictEntry> userDictEntries_;                 ///< TSVと表で共有する編集用のユーザ辞書エントリ
};
#endif  // MAINWINDOW_H
