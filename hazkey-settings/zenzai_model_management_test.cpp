/**
 * @file zenzai_model_management_test.cpp
 * @brief Zenzaiモデル管理APIのQt Test
 *
 * 一時ディレクトリを [XDG_DATA_HOME] として使い、パス生成、SHA256計算、
 * シンボリックリンク操作、旧形式モデルの移行、削除、ラベル整形を実ファイルで確認する
 */

#include <QtTest/QtTest>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QTemporaryDir>
#include "zenzai_models.h"
#include <sys/stat.h>

namespace {

/** @brief データのSHA256を小文字16進で返す */
QString hexSha256(const QByteArray& data) {
    return QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

/** @brief 管理ディレクトリへモデル本体を書き込む */
void writeModel(const QString& key, const QByteArray& body) {
    QDir().mkpath(ZenzaiModelManager::getModelsDir());
    QFile file(ZenzaiModelManager::getModelPath(key));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(body);
}

/** @brief 有効化リンクの位置へ通常ファイルとして旧形式モデルを書き込む */
void writeLegacy(const QByteArray& body) {
    QDir().mkpath(ZenzaiModelManager::getZenzaiDir());
    QFile file(ZenzaiModelManager::getSymlinkPath());
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(body);
}

/** @brief 旧形式ファイルの中身を読む */
QByteArray readLegacy() {
    QFile file(ZenzaiModelManager::getSymlinkPath());
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    return file.readAll();
}

/** @brief キーとSHA256だけを持つカタログ項目を作る */
ZenzaiModelOption catalogEntry(const QString& key, const QByteArray& legacyBody) {
    ZenzaiModelOption model;
    model.key = key;
    model.sha256 = hexSha256(legacyBody);
    return model;
}

/** @brief リトルエンディアンの整数をバイト列へ追加する */
void appendLittleEndian(QByteArray& out, quint64 value, int byteCount) {
    for (int i = 0; i < byteCount; ++i) {
        out.append(static_cast<char>((value >> (8 * i)) & 0xFF));
    }
}

/** @brief general.architecture だけを持つ最小構成のGGUFヘッダを組み立てる */
QByteArray makeGgufHeader(const QByteArray& architecture, quint32 version = 3) {
    QByteArray out("GGUF", 4);
    appendLittleEndian(out, version, 4);
    appendLittleEndian(out, 0, 8);
    appendLittleEndian(out, 1, 8);
    const QByteArray key("general.architecture");
    appendLittleEndian(out, static_cast<quint64>(key.size()), 8);
    out.append(key);
    appendLittleEndian(out, 8, 4);
    appendLittleEndian(out, static_cast<quint64>(architecture.size()), 8);
    out.append(architecture);
    return out;
}

}  // namespace

/**
 * @class ZenzaiModelManagementTest
 * @brief Zenzaiモデル管理のファイルシステム動作を検証するテストクラス
 *
 * @details 環境変数[XDG_DATA_HOME]を一時ディレクトリへ差し替え、各テストの開始時にその内容を削除して再作成する
 *          既定カタログに依存しない移行のケースは小さな注入カタログを渡す
 */
class ZenzaiModelManagementTest : public QObject {
    Q_OBJECT

   private slots:
    /** @brief 環境変数を保存し、一時ディレクトリを[XDG_DATA_HOME]にする */
    void initTestCase();
    /** @brief 環境変数[XDG_DATA_HOME]を元の状態へ戻す */
    void cleanupTestCase();
    /** @brief 一時ディレクトリの内容を空にしてから各テストを始める */
    void init();

    /** @brief [XDG_DATA_HOME]から導出される4種類のパスを検証する */
    void testPaths();
    /** @brief 固定データのSHA256が期待する16進文字列になることを検証する */
    void testSHA256();
    /** @brief 推奨・ダウンロード済みフラグを含むラベル整形結果を検証する */
    void testLabelFormatting();
    /** @brief 旧形式ファイルの移行条件ごとの入力を用意する */
    void migrateLegacyModel_data();
    /** @brief カタログとのSHA照合と既存モデルの状態に応じて旧形式ファイルを移行するか保持するかを検証する */
    void migrateLegacyModel();
    /** @brief 有効化リンクの操作ごとの入力を用意する */
    void activation_data();
    /** @brief 有効化・解除・削除によるリンクと有効キーの遷移を検証する */
    void activation();
    /** @brief 管理対象外を指す切れたリンクは削除しないことを検証する */
    void testDanglingExternalLinkPreserved();
    /** @brief 非アクティブモデルの削除が有効化リンクを残すことを検証する */
    void deleteNonActiveModelKeepsLink();
    /** @brief カタログ検査結果がディスク変更まで不変であることを検証する */
    void testDownloadedModelKeysSnapshot();
    /** @brief deleteModelがSHA256キャッシュを無効化することを検証する */
    void testDeleteModelInvalidatesCache();
    /** @brief 旧世代判定が管理ディレクトリ内のカタログ名ファイルだけを対象にし、内容を一切読まないことを検証する */
    void testManagedLegacyGenerationDetectionNeverReadsContent();
    /** @brief 条件付け・右文脈・アラインメント区切りの対応判定入力を用意する */
    void testModelCapabilitySupport_data();
    /** @brief 条件付け・右文脈・アラインメント区切りの判定表と系列フラグを検証する */
    void testModelCapabilitySupport();
    /** @brief Nagamochi系列のフラグ・URL・SHA256・サイズとカタログの件数を固定値で検証する */
    void testNagamochiCatalog();
    /** @brief Nagamochiの判定を、カタログ・カスタム重み・カタログから外したモデルで検証する */
    void testNagamochiDetection();
    /** @brief zenz-v3.5-xsmallの並び順・URL・SHA256・サイズ・帰属を固定値で検証する */
    void testZenzV35Catalog();
    /** @brief GGUFヘッダのgeneral.architectureを合成ファイルで検証する */
    void testGgufArchitecture();
    /** @brief 作業スレッド用の整合性検証が、一致するファイルだけを受理しキャッシュに触れないことを検証する */
    void testVerifyModelFileIntegrity();

   private:
    /** @brief 全テストでファイルを作成する一時ディレクトリ */
    QTemporaryDir tempDir;
    /** @brief [initTestCase]前の[XDG_DATA_HOME]の値 (空は未設定) */
    QString originalXdgDataHome;
};

void ZenzaiModelManagementTest::initTestCase() {
    originalXdgDataHome = qEnvironmentVariable("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", tempDir.path().toUtf8());
}

void ZenzaiModelManagementTest::cleanupTestCase() {
    if (originalXdgDataHome.isEmpty()) {
        qunsetenv("XDG_DATA_HOME");
    } else {
        qputenv("XDG_DATA_HOME", originalXdgDataHome.toUtf8());
    }
}

void ZenzaiModelManagementTest::init() {
    QDir(tempDir.path()).removeRecursively();
    QDir().mkpath(tempDir.path());
}

void ZenzaiModelManagementTest::testPaths() {
    const QString zenzaiDir = ZenzaiModelManager::getZenzaiDir();
    QCOMPARE(zenzaiDir, tempDir.path() + "/hazkey-community/zenzai");
    QCOMPARE(ZenzaiModelManager::getModelsDir(), zenzaiDir + "/models");
    QCOMPARE(ZenzaiModelManager::getSymlinkPath(), zenzaiDir + "/zenzai.gguf");
    QCOMPARE(ZenzaiModelManager::getModelPath("test-key"),
             zenzaiDir + "/models/test-key.gguf");
}

void ZenzaiModelManagementTest::testSHA256() {
    const QString testFile = tempDir.path() + "/test.txt";
    QFile file(testFile);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("hello world");
    file.close();

    QCOMPARE(ZenzaiModelManager::calculateSHA256(testFile),
             QString("b94d27b9934d3e08a52e52d7da7dabfac484efe37a5380ee9088f7ace2efcde9"));
}

void ZenzaiModelManagementTest::testLabelFormatting() {
    ZenzaiModelOption m;
    m.displayName = "Test Model";
    m.sizeDisplay = "100 MB";
    m.recommended = false;

    QCOMPARE(ZenzaiModelManager::formatModelLabel(m, false),
             QString("Test Model : 100 MB"));

    const QString downloaded = ZenzaiModelManager::formatModelLabel(m, true);
    QVERIFY(downloaded.contains(" (downloaded)"));
    QVERIFY(downloaded.contains(" : "));

    m.recommended = true;
    QVERIFY(ZenzaiModelManager::formatModelLabel(m, false).contains("Recommended:"));
}

void ZenzaiModelManagementTest::migrateLegacyModel_data() {
    QTest::addColumn<QByteArray>("legacyBody");
    QTest::addColumn<QString>("catalogKey");
    QTest::addColumn<bool>("hasExisting");
    QTest::addColumn<QByteArray>("existingBody");
    QTest::addColumn<bool>("expectedSymlink");
    QTest::addColumn<QString>("expectedActiveKey");

    QTest::newRow("default catalog keeps unknown legacy")
        << QByteArray("not a real model") << QString() << false << QByteArray()
        << false << QString();
    QTest::newRow("matching catalog migrates legacy")
        << QByteArray("mock model data") << QString("mock-model") << false << QByteArray()
        << true << QString("mock-model");
    QTest::newRow("identical managed model is reused")
        << QByteArray("identical model data") << QString("mock-model") << true
        << QByteArray("identical model data") << true << QString("mock-model");
    QTest::newRow("mismatched managed model blocks migration")
        << QByteArray("valid legacy model data") << QString("mock-model") << true
        << QByteArray("mismatched existing model data") << false << QString();
}

void ZenzaiModelManagementTest::migrateLegacyModel() {
    QFETCH(QByteArray, legacyBody);
    QFETCH(QString, catalogKey);
    QFETCH(bool, hasExisting);
    QFETCH(QByteArray, existingBody);
    QFETCH(bool, expectedSymlink);
    QFETCH(QString, expectedActiveKey);

    writeLegacy(legacyBody);
    if (hasExisting) {
        QDir().mkpath(ZenzaiModelManager::getModelsDir());
        writeModel(catalogKey, existingBody);
    }

    if (catalogKey.isEmpty()) {
        // 既定カタログには固定の大きなSHAしか無いため、一致しない旧形式ファイルとして扱われる
        ZenzaiModelManager::migrateLegacyModel();
    } else {
        ZenzaiModelManager::migrateLegacyModel({catalogEntry(catalogKey, legacyBody)});
    }

    const QFileInfo info(ZenzaiModelManager::getSymlinkPath());
    QVERIFY(info.exists());
    QCOMPARE(info.isSymLink(), expectedSymlink);
    QCOMPARE(ZenzaiModelManager::getActiveModelKey(), expectedActiveKey);
    if (expectedSymlink) {
        QVERIFY(QFile::exists(ZenzaiModelManager::getModelPath(catalogKey)));
    } else {
        QCOMPARE(readLegacy(), legacyBody);
    }
}

void ZenzaiModelManagementTest::activation_data() {
    QTest::addColumn<QString>("firstKey");
    QTest::addColumn<bool>("removeFirstAfterActivate");
    QTest::addColumn<QString>("secondKey");
    QTest::addColumn<bool>("deactivate");
    QTest::addColumn<bool>("deleteActive");
    QTest::addColumn<QString>("expectedActiveKey");
    QTest::addColumn<bool>("expectedLink");

    QTest::newRow("activate and deactivate")
        << QString("m1") << false << QString() << true << false << QString() << false;
    QTest::newRow("switch activation")
        << QString("m1") << false << QString("m2") << false << false << QString("m2") << true;
    QTest::newRow("dangling managed link is cleaned")
        << QString("gone") << true << QString() << false << false << QString() << false;
    QTest::newRow("dangling managed link is replaced")
        << QString("old") << true << QString("fresh") << false << false << QString("fresh")
        << true;
    QTest::newRow("deleting active model clears link")
        << QString("first") << false << QString() << false << true << QString() << false;
}

void ZenzaiModelManagementTest::activation() {
    QFETCH(QString, firstKey);
    QFETCH(bool, removeFirstAfterActivate);
    QFETCH(QString, secondKey);
    QFETCH(bool, deactivate);
    QFETCH(bool, deleteActive);
    QFETCH(QString, expectedActiveKey);
    QFETCH(bool, expectedLink);

    writeModel(firstKey, "a");
    QVERIFY(ZenzaiModelManager::activateModel(firstKey));
    const QString firstPath = ZenzaiModelManager::getModelPath(firstKey);

    if (removeFirstAfterActivate) {
        QVERIFY(QFile::remove(firstPath));
    }
    if (!secondKey.isEmpty()) {
        writeModel(secondKey, "b");
        QVERIFY(ZenzaiModelManager::activateModel(secondKey));
        QCOMPARE(QFileInfo(ZenzaiModelManager::getSymlinkPath()).symLinkTarget(),
                 ZenzaiModelManager::getModelPath(secondKey));
    }
    if (deactivate) {
        QVERIFY(ZenzaiModelManager::deactivateModel());
    }
    if (deleteActive) {
        QVERIFY(ZenzaiModelManager::deleteModel(firstKey));
    }

    QCOMPARE(ZenzaiModelManager::getActiveModelKey(), expectedActiveKey);
    QCOMPARE(QFileInfo(ZenzaiModelManager::getSymlinkPath()).isSymLink(), expectedLink);
    if (expectedLink) {
        QCOMPARE(QFileInfo(ZenzaiModelManager::getSymlinkPath()).symLinkTarget(),
                 ZenzaiModelManager::getModelPath(expectedActiveKey));
    }
    if (deleteActive) {
        QVERIFY(!QFile::exists(firstPath));
    }
}

void ZenzaiModelManagementTest::testDanglingExternalLinkPreserved() {
    QDir().mkpath(ZenzaiModelManager::getZenzaiDir());
    const QString external = tempDir.path() + "/external/custom.gguf";
    QVERIFY(QFile::link(external, ZenzaiModelManager::getSymlinkPath()));

    QCOMPARE(ZenzaiModelManager::getActiveModelKey(), QString());
    QVERIFY(QFileInfo(ZenzaiModelManager::getSymlinkPath()).isSymLink());
}

void ZenzaiModelManagementTest::deleteNonActiveModelKeepsLink() {
    writeModel("active", "a");
    writeModel("other", "o");
    QVERIFY(ZenzaiModelManager::activateModel("active"));

    QVERIFY(ZenzaiModelManager::deleteModel("other"));
    QVERIFY(!QFile::exists(ZenzaiModelManager::getModelPath("other")));
    QVERIFY(QFileInfo(ZenzaiModelManager::getSymlinkPath()).isSymLink());
    QCOMPARE(ZenzaiModelManager::getActiveModelKey(), QString("active"));

    // 実体を手動で消した後のdeleteModelは失敗し、リンクも残さない
    QVERIFY(QFile::remove(ZenzaiModelManager::getModelPath("active")));
    QVERIFY(!ZenzaiModelManager::deleteModel("active"));
    QVERIFY(!QFileInfo(ZenzaiModelManager::getSymlinkPath()).isSymLink());
}

void ZenzaiModelManagementTest::testDownloadedModelKeysSnapshot() {
    const QByteArray validData("snapshot-valid");
    const QByteArray invalidData("snapshot-invalid");
    ZenzaiModelOption valid;
    valid.key = QStringLiteral("snapshot-valid");
    valid.sha256 = hexSha256(validData);
    ZenzaiModelOption invalid;
    invalid.key = QStringLiteral("snapshot-invalid");
    invalid.sha256 = QStringLiteral("not-a-matching-hash");

    writeModel(valid.key, validData);
    writeModel(invalid.key, invalidData);

    const QVector<ZenzaiModelOption> catalog = {valid, invalid, valid};
    const QSet<QString> snapshot = ZenzaiModelManager::downloadedModelKeys(catalog);
    QCOMPARE(snapshot, QSet<QString>({valid.key}));

    QVERIFY(QFile::remove(ZenzaiModelManager::getModelPath(valid.key)));
    QVERIFY(snapshot.contains(valid.key));
    QVERIFY(!ZenzaiModelManager::downloadedModelKeys(catalog).contains(valid.key));
}

void ZenzaiModelManagementTest::testDeleteModelInvalidatesCache() {
    const QByteArray good("cache-invalidate-good!");
    const QByteArray bad("cache-invalidate-bad!_");
    QCOMPARE(bad.size(), good.size());
    ZenzaiModelOption model;
    model.key = QStringLiteral("cache-invalidate-model");
    model.sha256 = hexSha256(good);

    writeModel(model.key, good);
    const QString path = ZenzaiModelManager::getModelPath(model.key);
    const QDateTime originalMtime = QFileInfo(path).lastModified();

    const QVector<ZenzaiModelOption> catalog = {model};
    QVERIFY(ZenzaiModelManager::downloadedModelKeys(catalog).contains(model.key));

    QVERIFY(ZenzaiModelManager::deleteModel(model.key));
    QVERIFY(!ZenzaiModelManager::downloadedModelKeys(catalog).contains(model.key));

    // 削除前に読んだサイズ・更新時刻と同じ壊れたデータを再配置する。キャッシュが残っていれば誤ってダウンロード済みと判定される
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(bad);
        file.close();
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.setFileTime(originalMtime, QFileDevice::FileModificationTime));
    }
    QVERIFY(!ZenzaiModelManager::downloadedModelKeys(catalog).contains(model.key));
}

void ZenzaiModelManagementTest::testManagedLegacyGenerationDetectionNeverReadsContent() {
    const QByteArray legacyData("legacy-generation-model-bytes");
    ZenzaiModelOption legacy = catalogEntry(QStringLiteral("legacy-gen-probe"), legacyData);
    legacy.isLegacyGen = true;
    legacy.expectedBytes = legacyData.size();

    ZenzaiModelOption current = legacy;
    current.key = QStringLiteral("current-gen-probe");
    current.isLegacyGen = false;

    ZenzaiModelOption unknownSize = legacy;
    unknownSize.key = QStringLiteral("unknown-size-legacy-probe");
    unknownSize.expectedBytes = 0;

    const QVector<ZenzaiModelOption> catalog = {legacy, current, unknownSize};
    const QString modelsDir = ZenzaiModelManager::getModelsDir();
    QVERIFY(QDir().mkpath(modelsDir));

    ZenzaiModelManager::resetSha256ActualComputeCount();

    const QString managed = ZenzaiModelManager::getModelPath(legacy.key);
    writeModel(legacy.key, legacyData);
    QVERIFY(isManagedLegacyGenerationModel(managed, catalog));

    // 内容が異なっても同名・同サイズなら案内対象 (案内専用でハッシュ検証をしない)
    QByteArray sameSizeOther = legacyData;
    sameSizeOther[0] = static_cast<char>(sameSizeOther[0] ^ 0x01);
    writeModel(legacy.key, sameSizeOther);
    QVERIFY(isManagedLegacyGenerationModel(managed, catalog));

    // サイズが違えば対象外
    writeModel(legacy.key, legacyData + QByteArray(4096, 'z'));
    QVERIFY(!isManagedLegacyGenerationModel(managed, catalog));
    writeModel(legacy.key, legacyData);

    // 管理ディレクトリ外の任意パスは、名前・サイズ・内容が一致しても対象外
    const QString customDir = tempDir.path() + "/custom-weights";
    QVERIFY(QDir().mkpath(customDir));
    const QString custom = customDir + "/" + legacy.key + ".gguf";
    {
        QFile file(custom);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(legacyData);
    }
    QVERIFY(!isManagedLegacyGenerationModel(custom, catalog));

    // カタログ名でないファイル、現行世代のみのカタログ、未知サイズの旧世代は対象外
    writeModel("not-in-catalog", legacyData);
    QVERIFY(!isManagedLegacyGenerationModel(modelsDir + "/not-in-catalog.gguf", catalog));
    writeModel(current.key, legacyData);
    QVERIFY(!isManagedLegacyGenerationModel(ZenzaiModelManager::getModelPath(current.key),
                                            {current}));
    writeModel(unknownSize.key, legacyData);
    QVERIFY(!isManagedLegacyGenerationModel(ZenzaiModelManager::getModelPath(unknownSize.key),
                                            {unknownSize}));

    // 有効化リンク経由でも実体が管理ディレクトリ内なら一致し、外を指すリンクは対象外
    QVERIFY(ZenzaiModelManager::activateModel(legacy.key));
    QVERIFY(isManagedLegacyGenerationModel(ZenzaiModelManager::getSymlinkPath(), catalog));
    QVERIFY(ZenzaiModelManager::deactivateModel());
    QVERIFY(QFile::link(custom, ZenzaiModelManager::getSymlinkPath()));
    QVERIFY(!isManagedLegacyGenerationModel(ZenzaiModelManager::getSymlinkPath(), catalog));

    // 存在しないパス、ディレクトリ、空パスは対象外
    QVERIFY(!isManagedLegacyGenerationModel(modelsDir + "/missing.gguf", catalog));
    QVERIFY(!isManagedLegacyGenerationModel(modelsDir, catalog));
    QVERIFY(!isManagedLegacyGenerationModel(QString(), catalog));

    // 判定はGUIスレッドで内容を読まない
    QCOMPARE(ZenzaiModelManager::sha256ActualComputeCount(), 0);
}

void ZenzaiModelManagementTest::testModelCapabilitySupport_data() {
    QTest::addColumn<QString>("key");
    QTest::addColumn<bool>("supportsConditioning");
    QTest::addColumn<bool>("supportsRightContext");
    QTest::addColumn<bool>("supportsAlignmentSeparator");

    QTest::newRow("zenz v3.2") << QString("zenz-v3.2-small") << true << true << true;
    QTest::newRow("zenz v3.2 xsmall") << QString("zenz-v3.2-xsmall") << true << true << true;
    QTest::newRow("zenz v3.1") << QString("zenz-v3.1-small") << true << false << false;
    QTest::newRow("jinen small variant") << QString("jinen-v2-small-Q4_K_M") << false << false
                                         << false;
    QTest::newRow("jinen small variant Q5_K_M") << QString("jinen-v2-small-Q5_K_M") << false
                                                << false << false;
    QTest::newRow("jinen xsmall variant") << QString("jinen-v2-xsmall-f16") << false << false
                                          << false;
    QTest::newRow("jinen xsmall variant Q4_K_M") << QString("jinen-v2-xsmall-Q4_K_M") << false
                                                 << false << false;
    QTest::newRow("jinen path") << QString("/path/to/jinen-v2-small-Q4_K_M.gguf") << false
                                << false << false;
    QTest::newRow("unknown custom weight") << QString("my-custom-model") << true << true
                                           << false;
    QTest::newRow("unknown custom weight short") << QString("my-custom") << true << true
                                                 << false;
    QTest::newRow("unknown custom weight with extension")
        << QString("my-custom-model.gguf") << true << true << false;
    QTest::newRow("v3.2 file name") << QString("/x/y/ZENZ-V3.2-Foo.gguf") << true << true
                                    << true;
    QTest::newRow("v3.2 plain file name") << QString("zenz-v3.2-small.gguf") << true << true
                                          << true;
    QTest::newRow("v3.1 file name") << QString("/x/y/zenz-v3.1-foo.gguf") << true << false
                                    << false;
    QTest::newRow("v3 file name") << QString("zenz-v3-small.gguf") << true << false << false;
    QTest::newRow("v2 file name") << QString("zenz-v2-small.gguf") << true << false << false;
    QTest::newRow("v4 file name") << QString("zenz-v4.0-small.gguf") << true << true << true;
    QTest::newRow("legacy symlink name") << QString("zenzai.gguf") << true << true << false;
    QTest::newRow("upper case file name") << QString("ZENZ-V3.2-SMALL.GGUF") << true << true
                                          << true;
    QTest::newRow("empty key") << QString() << true << true << false;
}

void ZenzaiModelManagementTest::testModelCapabilitySupport() {
    QFETCH(QString, key);
    QFETCH(bool, supportsConditioning);
    QFETCH(bool, supportsRightContext);
    QFETCH(bool, supportsAlignmentSeparator);

    QCOMPARE(zenzaiModelSupportsConditioning(key), supportsConditioning);
    QCOMPARE(zenzaiModelSupportsRightContext(key), supportsRightContext);
    QCOMPARE(zenzaiModelSupportsAlignmentSeparator(key), supportsAlignmentSeparator);

    // カタログのフラグは系列キー・バリアントキーの両方で一致する
    struct FamilyFlags {
        const char* familyKey;
        bool supportsConditioning;
        bool supportsRightContext;
        bool supportsAlignmentSeparator;
    };
    static const FamilyFlags expectedFamilies[] = {
        {"zenz-v3.2-small", true, true, true},
        {"zenz-v3.2-xsmall", true, true, true},
        {"zenz-v3.1-small", true, false, false},
        {"zenz-v3.5-xsmall", true, true, true},
        {"jinen-v2-small", false, false, false},
        {"jinen-v2-xsmall", false, false, false},
        {"nagamochi-v1-stage2", true, true, true},
    };
    for (const FamilyFlags& expected : expectedFamilies) {
        const ZenzaiModelFamily* family =
            findZenzaiFamilyByKey(QString::fromLatin1(expected.familyKey));
        QVERIFY2(family != nullptr, expected.familyKey);
        QCOMPARE(family->supportsConditioning, expected.supportsConditioning);
        QCOMPARE(family->supportsRightContext, expected.supportsRightContext);
        QCOMPARE(family->supportsAlignmentSeparator, expected.supportsAlignmentSeparator);
    }
    const ZenzaiModelFamily* jinenVariant = findZenzaiFamilyByKey("jinen-v2-xsmall-Q5_K_M");
    QVERIFY(jinenVariant != nullptr);
    QCOMPARE(jinenVariant->familyKey, QString("jinen-v2-xsmall"));
    QCOMPARE(findZenzaiFamilyByKey("no-such-model-key"), nullptr);

    // パス判定はファイル名部分で大文字小文字を区別しない
    QVERIFY(isJinenModelPath("JINEN-V2-SMALL.gguf"));
    QVERIFY(isJinenModelPath("/models/jinen-v2-xsmall-Q5_K_M.gguf"));
    QVERIFY(!isJinenModelPath("zenz-v3.2-small.gguf"));
    QVERIFY(!isJinenModelPath(QString()));
}

void ZenzaiModelManagementTest::testNagamochiCatalog() {
    const QVector<std::pair<QString, QString>> expected = {
        {QStringLiteral("nagamochi-v1-stage2"),
         QStringLiteral("bac5d6a0e9dd3a110c51b242eb9239f278e1bf8a5747a8611de8b0af9743c05c")},
    };
    for (const auto& [familyKey, sha256] : expected) {
        const ZenzaiModelFamily* family = findZenzaiFamilyByKey(familyKey);
        QVERIFY2(family != nullptr, qPrintable(familyKey));
        QCOMPARE(family->author, QStringLiteral("Miwa-Keita"));
        QCOMPARE(family->variants.size(), 1);
        QVERIFY(family->supportsConditioning);
        QVERIFY(family->supportsRightContext);
        QVERIFY(family->supportsAlignmentSeparator);

        const ZenzaiModelOption& variant = family->variants.first();
        QCOMPARE(variant.key, familyKey + QStringLiteral("-Q5_K_M"));
        QCOMPARE(variant.quantLabel, QStringLiteral("Q5_K_M"));
        QCOMPARE(variant.sha256, sha256);
        QCOMPARE(variant.expectedBytes, static_cast<qint64>(79340960));
        QVERIFY(!variant.recommended);
        QVERIFY(!variant.isLegacyGen);
        QVERIFY(variant.url.startsWith(QStringLiteral("https://huggingface.co/Miwa-Keita/")));
        QVERIFY(variant.url.endsWith(QStringLiteral("/model-Q5_K_M.gguf")));

        // 系列キーでもバリアントキーでも同じ系列へ解決する
        const ZenzaiModelFamily* byVariant = findZenzaiFamilyByKey(variant.key);
        QVERIFY(byVariant != nullptr);
        QCOMPARE(byVariant->familyKey, familyKey);
    }

    // Stage 1は一覧に出さない
    QCOMPARE(findZenzaiFamilyByKey(QStringLiteral("nagamochi-v1-stage1")), nullptr);
    QCOMPARE(findZenzaiModelByKey(QStringLiteral("nagamochi-v1-stage1-Q5_K_M")), nullptr);
    QCOMPARE(availableZenzaiModelFamilies().size(), 7);
    QCOMPARE(availableZenzaiModels().size(), 13);

    // 推奨は既存の zenz-v3.2-small のまま
    const ZenzaiModelOption* recommended = findZenzaiModelByKey(QStringLiteral("zenz-v3.2-small"));
    QVERIFY(recommended != nullptr);
    QVERIFY(recommended->recommended);
}

void ZenzaiModelManagementTest::testNagamochiDetection() {
    QVERIFY(zenzaiModelIsNagamochi(QStringLiteral("nagamochi-v1-stage2-Q5_K_M")));
    QVERIFY(!zenzaiModelIsNagamochi(QStringLiteral("zenz-v3.2-small")));
    QVERIFY(!zenzaiModelIsNagamochi(QString()));

    const auto writeGguf = [](const QString& path, const QByteArray& architecture) {
        QFile file(path);
        const QByteArray bytes = makeGgufHeader(architecture);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };

    // カスタム重みはファイル名ではなくGGUFのアーキテクチャで判定する
    const QString custom = tempDir.path() + QStringLiteral("/my-weight.gguf");
    QVERIFY(writeGguf(custom, "rwkv7"));
    QVERIFY(zenzaiModelIsNagamochi(custom));
    const QString other = tempDir.path() + QStringLiteral("/nagamochi-lookalike.gguf");
    QVERIFY(writeGguf(other, "llama"));
    QVERIFY(!zenzaiModelIsNagamochi(other));

    // カタログから外したStage 1が有効な場合は、管理ディレクトリのファイルから判定する
    const QString stage1 = QStringLiteral("nagamochi-v1-stage1-Q5_K_M");
    QVERIFY(QDir().mkpath(ZenzaiModelManager::getModelsDir()));
    QVERIFY(writeGguf(ZenzaiModelManager::getModelPath(stage1), "rwkv7"));
    QVERIFY(ZenzaiModelManager::activateModel(stage1));
    const QString activeKey = ZenzaiModelManager::getActiveModelKey();
    QCOMPARE(activeKey, stage1);
    QVERIFY(zenzaiModelIsNagamochi(activeKey));
    QVERIFY(zenzaiModelSupportsConditioning(activeKey));
    QVERIFY(zenzaiModelSupportsRightContext(activeKey));
    QVERIFY(zenzaiModelSupportsAlignmentSeparator(activeKey));
}

void ZenzaiModelManagementTest::testZenzV35Catalog() {
    const QString key = QStringLiteral("zenz-v3.5-xsmall");

    // zenz-v3.2-xsmallの1つ上に並ぶ
    const QVector<ZenzaiModelFamily>& families = availableZenzaiModelFamilies();
    QVERIFY(families.size() > 2);
    QCOMPARE(families.at(2).familyKey, QStringLiteral("zenz-v3.2-xsmall"));
    const ZenzaiModelFamily& family = families.at(1);
    QCOMPARE(family.familyKey, key);
    QCOMPARE(family.displayName, key);
    QCOMPARE(family.author, QStringLiteral("Miwa-Keita"));
    QCOMPARE(family.sourceUrl,
             QStringLiteral("https://huggingface.co/Miwa-Keita/zenz-v3.5-xsmall-gguf"));
    QCOMPARE(family.licenseName, QStringLiteral("CC-BY-SA-4.0"));
    QCOMPARE(family.licenseUrl,
             QStringLiteral("https://creativecommons.org/licenses/by-sa/4.0/"));
    QVERIFY(family.supportsConditioning);
    QVERIFY(family.supportsRightContext);
    QVERIFY(family.supportsAlignmentSeparator);
    QCOMPARE(family.variants.size(), 1);

    const ZenzaiModelOption& variant = family.variants.first();
    QCOMPARE(variant.key, key);
    QCOMPARE(variant.displayName, QStringLiteral("zenz-v3.5-xsmall (Q8_0)"));
    QCOMPARE(variant.url,
             QStringLiteral("https://huggingface.co/Miwa-Keita/zenz-v3.5-xsmall-gguf/resolve/"
                            "3f1dd14ab8e172e9be09ed02b9772678b9b5705a/ggml-model-Q8_0.gguf"));
    QCOMPARE(variant.sha256,
             QStringLiteral("47267b1158ef284d6b1229afd96c66ac6e1c520c41f73219792c49c9381df64b"));
    QCOMPARE(variant.expectedBytes, static_cast<qint64>(58415808));
    QVERIFY(!variant.recommended);
    QVERIFY(!variant.isLegacyGen);
}

void ZenzaiModelManagementTest::testGgufArchitecture() {
    const QString path = tempDir.path() + QStringLiteral("/custom-weird-name.gguf");
    auto writeBytes = [](const QString& p, const QByteArray& bytes) {
        QFile file(p);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        return file.write(bytes) == bytes.size();
    };

    QVERIFY(writeBytes(path, makeGgufHeader("rwkv7")));
    QCOMPARE(ggufArchitecture(path), QStringLiteral("rwkv7"));
    // ファイル名の規則に当てはまらないカスタム重みでも rwkv7 なら3機能とも対応扱いになる
    QVERIFY(zenzaiModelSupportsConditioning(path));
    QVERIFY(zenzaiModelSupportsRightContext(path));
    QVERIFY(zenzaiModelSupportsAlignmentSeparator(path));

    // サイズが変わればキャッシュを捨てて読み直す
    QVERIFY(writeBytes(path, makeGgufHeader("llama") + QByteArray(1, '\0')));
    QCOMPARE(ggufArchitecture(path), QStringLiteral("llama"));
    QVERIFY(!zenzaiModelSupportsAlignmentSeparator(path));

    // magic 不正は空文字列
    QVERIFY(writeBytes(path, QByteArray("NOTGGUF", 7)));
    QVERIFY(ggufArchitecture(path).isEmpty());

    // ヘッダが途中で切れている場合も空文字列
    QVERIFY(writeBytes(path, makeGgufHeader("rwkv7").left(20)));
    QVERIFY(ggufArchitecture(path).isEmpty());

    // version 2/3 以外は対象外
    QVERIFY(writeBytes(path, makeGgufHeader("rwkv7", 1)));
    QVERIFY(ggufArchitecture(path).isEmpty());

    // メタデータ件数が上限を超えていても、上限までにある general.architecture は読む (サーバと同じ規則)
    QByteArray manyKeyValues = makeGgufHeader("rwkv7") + QByteArray(2, '\0');
    manyKeyValues[16] = static_cast<char>(100);
    QVERIFY(writeBytes(path, manyKeyValues));
    QCOMPARE(ggufArchitecture(path), QStringLiteral("rwkv7"));

    QVERIFY(ggufArchitecture(tempDir.path() + QStringLiteral("/missing.gguf")).isEmpty());
    QVERIFY(ggufArchitecture(QString()).isEmpty());
}

void ZenzaiModelManagementTest::testVerifyModelFileIntegrity() {
    const QByteArray data("verify-integrity-model-payload");
    ZenzaiModelOption model;
    model.key = QStringLiteral("verify-probe");
    model.sha256 = hexSha256(data);
    model.expectedBytes = data.size();

    QVERIFY(QDir().mkpath(ZenzaiModelManager::getModelsDir()));
    const QString path = ZenzaiModelManager::getModelPath(model.key);
    auto writeFile = [](const QString& p, const QByteArray& bytes) {
        QFile f(p);
        const bool opened = f.open(QIODevice::WriteOnly | QIODevice::Truncate);
        if (opened) f.write(bytes);
        return opened;
    };

    ZenzaiModelManager::resetSha256ActualComputeCount();

    QString error;
    QVERIFY(!ZenzaiModelManager::verifyModelFileIntegrity(model, &error));
    QVERIFY(!error.isEmpty());

    QVERIFY(writeFile(path, data));
    error.clear();
    QVERIFY2(ZenzaiModelManager::verifyModelFileIntegrity(model, &error), qPrintable(error));

    // 期待SHA256が大文字でも比較は大文字小文字を区別しない
    ZenzaiModelOption upper = model;
    upper.sha256 = model.sha256.toUpper();
    QVERIFY(ZenzaiModelManager::verifyModelFileIntegrity(upper));

    // 同サイズで内容だけ異なる場合は失敗
    QByteArray sameSizeOther = data;
    sameSizeOther[0] = static_cast<char>(sameSizeOther[0] ^ 0x01);
    QVERIFY(writeFile(path, sameSizeOther));
    QVERIFY(!ZenzaiModelManager::verifyModelFileIntegrity(model));

    // サイズ不一致 (長い/短い) は失敗
    QVERIFY(writeFile(path, data + "x"));
    QVERIFY(!ZenzaiModelManager::verifyModelFileIntegrity(model));
    QVERIFY(writeFile(path, data.left(data.size() - 1)));
    QVERIFY(!ZenzaiModelManager::verifyModelFileIntegrity(model));

    // 有効なファイルを指すシンボリックリンクは O_NOFOLLOW で拒否
    QVERIFY(QFile::remove(path));
    const QString linkTarget = tempDir.path() + "/verify-link-target.gguf";
    QVERIFY(writeFile(linkTarget, data));
    QVERIFY(QFile::link(linkTarget, path));
    QVERIFY(QFileInfo(path).isSymLink());
    QVERIFY(!ZenzaiModelManager::verifyModelFileIntegrity(model));

    // 書き手のいないFIFOは open() で停止せずに拒否する (停止すればテストがタイムアウトする)
    QVERIFY(QFile::remove(path));
    QCOMPARE(::mkfifo(QFile::encodeName(path).constData(), 0600), 0);
    QVERIFY(!ZenzaiModelManager::verifyModelFileIntegrity(model));
    QVERIFY(QFile::remove(path));

    QCOMPARE(ZenzaiModelManager::sha256ActualComputeCount(), 0);
}

QTEST_MAIN(ZenzaiModelManagementTest)
#include "zenzai_model_management_test.moc"
