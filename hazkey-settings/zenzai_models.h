/**
 * @file zenzai_models.h
 * @brief Zenzaiモデルのメタデータとローカル管理APIの宣言
 *
 * Zenzaiモデルの固定カタログ、保存先、SHA256照合、アクティブモデル用シンボリックリンク、
 * 旧形式モデルの移行を扱う
 */

#ifndef ZENZAI_MODELS_H
#define ZENZAI_MODELS_H

#include <QString>
#include <QVector>
#include <QDir>
#include <QFile>
#include <QCryptographicHash>
#include <QSet>

/**
 * @struct ZenzaiModelOption
 * @brief Zenzaiモデル1件分のカタログ情報
 *
 * 値は固定カタログまたはテスト用カタログから与える
 * ファイルの検証結果やダウンロード状態は保持しない
 */
struct ZenzaiModelOption {
    QString key;               ///< モデルキー (管理対象ファイル名にも使用する)
    QString displayName;       ///< UIに表示するモデル名
    QString description;       ///< UIに表示するモデルの説明文
    QString url;               ///< モデルファイルのダウンロードURL
    QString sha256;            ///< モデルファイルに期待するSHA256値
    QString sizeDisplay;       ///< UIに表示するモデルサイズ
    bool recommended;          ///< UIで推奨モデルとして扱うか
    bool isLegacyGen;          ///< 旧世代モデルか
    qint64 expectedBytes = 0;  ///< ダウンロード検証に使用する期待バイト数 (0は未知)
    QString quantLabel;        ///< 量子化バリアントの表示ラベル (例: "Q5_K_M"、該当なしは空)
};

/**
 * @struct ZenzaiModelFamily
 * @brief 同一モデル系列に属するアーティファクト群
 *
 * @details 単一バリアント系列 (zenz) と複数量子化バリアント系列 (jinen-v2) を同じ型で表す
 *
 *          author、sourceUrl、licenseNameが全て空の系列は、UIに帰属表示の行を追加しない
 *
 *          supportsで始まる項目がfalseの場合、その機能の設定項目は設定UIで無効化する
 *          - 条件付け: 条件トークン (U+EE03〜U+EE06) を使用し、jinen-v2系は非対応
 *            ユーザープロファイルはJinen系でも入力でき、サーバ側で左文脈の先頭 (末尾25文字) に折り込まれる
 *            不明な系列は有効側に倒す (既定値true)
 *          - 右文脈: zenz-v3.2以降のzenz系列とNagamochi (RWKV-7) 系列が対応する
 *            不明な系列は無効側に倒す (既定値false)
 *          - アラインメント区切り: 右文脈とは別に判定し、対応系列と既定値は右文脈と同じ
 */
struct ZenzaiModelFamily {
    QString familyKey;                        ///< 系列を識別するキー
    QString displayName;                      ///< UIに表示する系列名
    QString description;                      ///< UIに表示する系列の説明文
    QVector<ZenzaiModelOption> variants;      ///< 系列に属するアーティファクト (表示・選択順)
    QString author;                           ///< 帰属表示の著作者名
    QString sourceUrl;                        ///< 配布元リポジトリの絶対URL
    QString licenseName;                      ///< 帰属表示のライセンス名 (例: "CC-BY-SA-4.0")
    QString licenseUrl;                       ///< ライセンス全文の絶対URL
    bool supportsConditioning = true;         ///< 話題/文体/好みの条件付けに対応するか
    bool supportsRightContext = false;        ///< 右文脈に対応するか
    bool supportsAlignmentSeparator = false;  ///< アラインメント区切り (U+EE08) に対応するか
};

/**
 * @brief 固定のZenzaiモデル系列カタログを返す
 *
 * @details 並び順は次のとおりで、内容はダウンロード状態によって変化しない
 *          - 単一バリアントのzenz系列4件 (2件目がzenz-v3.5-xsmall)
 *          - jinen-v2 small/xsmall系列の2件
 *          - Nagamochi v1 Stage 2系列の1件
 *
 * @return プロセス内で保持する固定カタログへの読み取り専用参照
 */
const QVector<ZenzaiModelFamily>& availableZenzaiModelFamilies();

/**
 * @brief モデルキーからアーティファクトを検索する
 *
 * @param key 検索するモデルキー
 * @return 固定カタログ内の要素へのポインタ、見つからない場合はnullptr
 */
const ZenzaiModelOption* findZenzaiModelByKey(const QString& key);

/**
 * @brief 系列キーまたはバリアントキーからモデル系列を検索する
 *
 * @param key 系列キーまたはバリアントキー
 * @return 固定カタログ内の系列へのポインタ、見つからない場合はnullptr
 */
const ZenzaiModelFamily* findZenzaiFamilyByKey(const QString& key);

/**
 * @brief 指定モデルがNagamochi (RWKV-7) かを返す
 *
 * @details カタログの系列は系列キー、それ以外はGGUFの[general.architecture]が"rwkv7"かで判定する
 *          パスとして読めない値は管理ディレクトリのモデルキーとして扱うため、
 *          カタログから外したモデルが有効な場合も判定できる
 *          空文字列 (有効なモデルが未確定) はfalse
 *
 * @param modelKeyOrPath モデルキーまたはモデルファイルのパス
 * @return Nagamochiの場合はtrue
 */
bool zenzaiModelIsNagamochi(const QString& modelKeyOrPath);

/**
 * @brief 指定モデルが話題/文体/好みの条件付けに対応するかを返す
 *
 * @details カタログの系列はそのsupportsConditioningを返す
 *          未登録のモデル (カスタム重み等) は次の順に判定する
 *          - GGUFの[general.architecture]が"rwkv7"ならtrue
 *          - ファイル名に"jinen"を含むならfalse
 *          - それ以外はtrue (不明な場合は有効側に倒す)
 *
 *          falseでもユーザープロファイルは使用でき、サーバ側で左文脈の先頭 (末尾25文字) に折り込まれる
 *
 * @param modelKey モデルキーまたはモデルファイル名
 * @return 条件トークンによる条件付けに対応する場合はtrue
 */
bool zenzaiModelSupportsConditioning(const QString& modelKey);

/**
 * @brief 指定モデルがZenzaiの右文脈に対応するかを返す
 *
 * @details カタログの系列はそのsupportsRightContextを返す
 *          未登録のモデル (カスタム重み等) は次の順に判定する
 *          - GGUFの[general.architecture]が"rwkv7" (Nagamochi) ならtrue
 *          - ファイル名に"jinen"を含むならfalse
 *          - ファイル名の"zenz-v<major>.<minor>"が3.2以上ならtrue、未満ならfalse (minor省略時は0)
 *          - 世代を判別できない場合はtrue (対応側に倒す)
 *
 *          空文字列 (有効なモデルが未確定) もtrue
 *
 * @param modelKeyOrPath モデルキー、モデルファイル名、またはモデルファイルのパス
 * @return 右文脈に対応する場合はtrue
 */
bool zenzaiModelSupportsRightContext(const QString& modelKeyOrPath);

/**
 * @brief 指定モデルがZenzaiのアラインメント区切りに対応するかを返す
 *
 * @details カタログの系列はそのsupportsAlignmentSeparatorを返す
 *          未登録のモデルはzenzaiModelSupportsRightContext()と同じ順に判定するが、
 *          世代を判別できない場合と空文字列 (有効なモデルが未確定) はfalse (右文脈とは逆)
 *
 * @param modelKeyOrPath モデルキー、モデルファイル名、またはモデルファイルのパス
 * @return アラインメント区切りに対応する場合はtrue
 */
bool zenzaiModelSupportsAlignmentSeparator(const QString& modelKeyOrPath);

/**
 * @brief GGUFファイルのメタデータからアーキテクチャ名を読み取る
 *
 * @details 先頭1[MiB]のみを読み、GGUF v2/v3の"general.architecture"の値 (例: "llama"、"rwkv7") を返す
 *          ファイル名から世代を判別できないカスタム重みの判定に使用する
 *          結果は (実体パス、サイズ、更新時刻) をキーにキャッシュする
 *
 * @param filePath 読み取るGGUFファイルのパス
 * @return アーキテクチャ名、読めない場合や形式が不正な場合は空文字列
 */
QString ggufArchitecture(const QString& filePath);

/**
 * @brief パスまたはファイル名がJinen系モデルを指すかを返す
 *
 * @details ファイル名に"jinen"を含むかを大文字小文字を区別せず判定する (カタログ外のカスタム重み用)
 *
 * @param path モデルファイルのパスまたはファイル名
 * @return Jinen系と推定される場合はtrue
 */
bool isJinenModelPath(const QString& path);

/**
 * @brief 固定のZenzaiモデルカタログを返す
 *
 * availableZenzaiModelFamilies()の全バリアントを順に並べた一覧で、ダウンロード状態によって変化しない
 *
 * @return プロセス内で保持する固定カタログへの読み取り専用参照
 */
const QVector<ZenzaiModelOption>& availableZenzaiModels();

/**
 * @brief 管理ディレクトリ内の旧世代カタログモデルかをメタデータのみで判定する
 *
 * @details 「最新ではありません」の案内表示にのみ使用し、機能の有効化には関与しない
 *          GUIスレッドを止めないため、ファイルの内容は読まない (SHA256を計算しない)
 *
 *          trueの条件 (シンボリックリンクは解決して判定する)
 *          - 実体がZenzaiModelManager::getModelsDir()直下の通常ファイル<key>.ggufである
 *          - <key>が旧世代エントリと一致する
 *          - サイズが正のexpectedBytesと等しい (0以下 (未知) のエントリは対象外)
 *
 *          任意の場所のカスタム重みは常にfalse (未検証のカスタム扱い)
 *          同名かつ同サイズに差し替えたファイルも該当するが、影響は案内の文言のみ
 *
 * @param path 判定するモデルファイルのパス
 * @param catalog 照合に使用するカタログ
 * @return 条件を全て満たす場合はtrue
 */
bool isManagedLegacyGenerationModel(const QString& path,
                                    const QVector<ZenzaiModelOption>& catalog);

/**
 * @class ZenzaiModelManager
 * @brief Zenzaiモデルの保存・選択・移行を管理するユーティリティ
 *
 * 全メソッドは静的で、設定ファイル等の状態を内部に保持しない
 */
class ZenzaiModelManager {
public:
    /**
     * @brief Zenzai関連ファイルの基本ディレクトリを返す
     *
     * @details XDG_DATA_HOMEが絶対パスの場合はその値、それ以外はホームディレクトリの".local/share"を基点に、
     *          末尾へ"/hazkey-community/zenzai"を付加する
     *
     * @return Zenzaiの基本ディレクトリパス
     */
    static QString getZenzaiDir();

    /**
     * @brief 管理対象モデルの保存ディレクトリを返す
     *
     * @return getZenzaiDir()の下の"models"ディレクトリのパス
     */
    static QString getModelsDir();

    /**
     * @brief アクティブモデルを指すシンボリックリンクのパスを返す
     *
     * @details 旧形式の通常ファイルも同じパスを使用する
     *
     * @return getZenzaiDir()の下の"zenzai.gguf"のパス
     */
    static QString getSymlinkPath();

    /**
     * @brief モデルキーに対応する管理対象ファイルのパスを返す
     *
     * @param key 拡張子を除いたファイル名となるモデルキー
     * @return getModelsDir()の下の<key>.ggufのパス
     */
    static QString getModelPath(const QString& key);
    
    /**
     * @brief ファイル内容のSHA256を計算する
     *
     * @details 呼び出しの都度ファイル全体を読み込むため、大きいファイルでは時間がかかる
     *
     * @param filePath 計算対象ファイルのパス
     * @return 16進文字列 (QByteArray::toHex()の表記)、通常ファイルでない場合と開けないか読み取りに失敗した場合は空文字列
     */
    static QString calculateSHA256(const QString& filePath);

    /**
     * @brief 管理対象モデルが存在し、サイズがカタログ値と一致するかを返す
     *
     * @details 検査対象はgetModelPath(model.key)の通常ファイルで、expectedBytesが0以下 (未知) の場合は存在のみで判定する
     *          内容は検証せず、有効化の直前にverifyModelFileIntegrity()で検証する
     *
     * @param model 検査対象モデルのメタデータ
     * @return ダウンロード済みとみなせる場合はtrue
     */
    static bool isModelDownloaded(const ZenzaiModelOption& model);

    /**
     * @brief 指定カタログのうちダウンロード済みのモデルキーを返す
     *
     * @details 同じキーは一度のみ、isModelDownloaded()で検査する
     *          呼び出し側はダイアログの表示中はこの結果のみを参照し、ディスクを再検査しない
     *
     * @param catalog 走査するモデルカタログ
     * @return ダウンロード済みモデルキーの集合
     */
    static QSet<QString> downloadedModelKeys(const QVector<ZenzaiModelOption>& catalog);
    
    /**
     * @brief 指定した管理対象モデルをアクティブにする
     *
     * @details 管理対象ファイルが存在しない場合は失敗する
     *          既存のシンボリックリンクは (リンク切れも含めて) 置き換えるが、同じパスの通常ファイルは置き換えない
     *          GUIスレッドで巨大ファイルを読まないため、SHA256は検査しない
     *          ユーザー操作の場合は、先に作業スレッドでverifyModelFileIntegrity()の成功を確認してから呼び出すこと
     *
     * @param key アクティブにするモデルのキー
     * @return リンクの作成まで成功した場合はtrue
     */
    static bool activateModel(const QString& key);

    /**
     * @brief 管理対象モデルファイルのサイズとSHA256をカタログ値と照合する (スレッドセーフ)
     *
     * @details 末尾がシンボリックリンクのモデルと通常ファイル以外は拒否し、確認と読み取りは同じ記述子で行う
     *          判定はvalidateStreamedModelDownload()を使用する (SHA256は大文字小文字を区別しない)
     *          GUIスレッドでは巨大ファイルの読み込みで固まるため、作業スレッドで呼び出すこと
     *
     *          検証後からリンク作成・サーバの読み込みまでの差し替え (TOCTOU) は防がない
     *          同一UIDの攻撃者はモデルを直接書き換えられるため、多層防御の位置付けである
     *
     * @param model 検証対象のカタログ情報 (expectedBytesが0以下の場合は未知サイズ用の上限まで読む)
     * @param errorMessage 失敗理由 (英語の詳細) の任意の出力先
     * @return ファイルが存在し、サイズとSHA256が一致する場合のみtrue
     */
    static bool verifyModelFileIntegrity(const ZenzaiModelOption& model,
                                         QString* errorMessage = nullptr);

    /**
     * @brief アクティブモデル用リンクを解除する
     *
     * @details シンボリックリンクはリンク先の有無にかかわらず削除する
     *          通常ファイルはカスタムモデル保護のため削除しない
     *
     * @return リンクを削除できた場合、または対象が存在しない場合はtrue
     */
    static bool deactivateModel();

    /**
     * @brief 指定した管理対象モデルを削除する
     *
     * @details 管理対象ファイルが存在しない場合は失敗する
     *          指定モデルがアクティブなら、ファイルの削除に成功した後でリンクを解除する
     *          (削除に失敗した場合は有効化状態を保つ)
     *          SHA256は検査しない
     *
     * @param key 削除するモデルのキー
     * @return モデルファイルの削除に成功した場合はtrue
     */
    static bool deleteModel(const QString& key);
    
    /** @brief availableZenzaiModels()をカタログとして旧形式のモデルファイルを移行する (通常運用向け) */
    static void migrateLegacyModel();

    /**
     * @brief 旧形式のモデルファイルを指定カタログに基づいて移行する
     *
     * @details 対象はアクティブモデル用パスにある通常ファイルのみ
     *          サイズがいずれかのexpectedBytesと一致する場合 (0以下 (未知) の項目がある場合も含む) にのみSHA256を計算する
     *          SHA256がカタログ内のモデルと一致した場合に、models/へ移動してリンクを作成する
     *          移動先が既にある場合は、移動先のサイズとSHA256も一致する時のみ旧ファイルを削除してリンクを作成する
     *          不一致の移動先とカタログにないファイルは変更しない
     *
     * @param catalog 移行判定に使用するモデルカタログ (テスト等で注入する)
     */
    static void migrateLegacyModel(const QVector<ZenzaiModelOption>& catalog);
    
    /**
     * @brief 現在アクティブなモデルのキーを取得する
     *
     * @details アクティブモデル用パスがシンボリックリンクの場合のみ、リンク先ファイル名から".gguf"を除いて返す
     *          リンク切れは有効なモデル無しとして扱い、管理ディレクトリ内を指すものは削除する
     *          カタログへの登録有無とSHA256は検査しない
     *
     * @return アクティブモデルのキー、有効なリンクがない場合は空文字列
     */
    static QString getActiveModelKey();

    /**
     * @brief モデル情報をUI表示用ラベルに整形する
     *
     * @details displayNameに推奨表示 (recommendedの場合) とダウンロード済み表示を加え、
     *          sizeDisplayを" : "で連結する
     *          翻訳はMainWindowコンテキストを使用する
     *
     * @param model ラベルに使用するモデル情報
     * @param downloaded ダウンロード済み表示を付加するかどうか
     * @return UI表示用に整形したラベル
     */
    static QString formatModelLabel(const ZenzaiModelOption& model, bool downloaded);
};

#endif // ZENZAI_MODELS_H
