/**
 * @file zenzai_download_validation_test.cpp
 * @brief 管理対象Zenzaiモデルのダウンロード検証と確定処理のQt Test
 *
 * 実受信本文のサイズ、SHA256、tmp経由の確定処理を一時XDGデータディレクトリで検証する
 * ストリーミング経路は、確定の直前に同じ記述子の実バイト列から再計算した結果で判定する
 */

#include <QtTest/QtTest>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "zenzai_download_validation.h"

namespace {

/** @brief 検証済みディレクトリと一時ファイルの記述子を閉じるだけの保持用構造体 */
struct StreamedFile {
    int directoryFd = -1;
    int fd = -1;
    QString temporaryName;
    QString finalName;

    StreamedFile() = default;
    StreamedFile(const StreamedFile&) = delete;
    StreamedFile& operator=(const StreamedFile&) = delete;
    ~StreamedFile() {
        if (fd >= 0) ::close(fd);
        if (directoryFd >= 0) ::close(directoryFd);
    }
};

}  // namespace

/**
 * @class ZenzaiDownloadValidationTest
 * @brief ダウンロード検証とアトミック確定の安全性を検証するテストクラス
 *
 * @details [XDG_DATA_HOME] を一時ディレクトリへ差し替え、各テストの開始時に内容を空にする
 */
class ZenzaiDownloadValidationTest : public QObject {
    Q_OBJECT

   private slots:
    /** @brief 環境変数を保存し、一時ディレクトリを [XDG_DATA_HOME] にする */
    void initTestCase();
    /** @brief 環境変数 [XDG_DATA_HOME] を元の状態へ戻す */
    void cleanupTestCase();
    /** @brief 一時ディレクトリの内容を空にしてから各テストを始める */
    void init();

    /** @brief 受理される受信内容の入力を用意する */
    void testStreamedAcceptedArtifactIsFinalized_data();
    /** @brief サイズ・SHA256を満たす受信内容が確定され、期待サイズ不明ではSHA256だけで受理されることを検証する */
    void testStreamedAcceptedArtifactIsFinalized();
    /** @brief 拒否される受信内容の入力を用意する */
    void streamedRejection_data();
    /** @brief サイズ不一致・SHA256不一致・不正な入力のいずれも確定せず、成果物を残さないことを検証する */
    void streamedRejection();
    /** @brief 拒否時に既存モデルを保持し、一時ファイルを片付けることを検証する */
    void testStreamedRejectionClearsTmpAndPreservesExistingModel();
    /** @brief 確定前は旧モデルが残り、確定後に差し替わることを検証する */
    void testStreamedFinalizeReplacesOldModelAtomically();
    /** @brief 受信後に同じinodeを書き換えられた場合は、再計算したSHA256で拒否することを検証する */
    void testStreamedFinalizeRejectsInPlaceRewriteOfSameInode();
    /** @brief 差し替え・ハードリンク・権限変更・記述子なしの入力を用意する */
    void testStreamedFinalizeRejectsUnsafeTemporary_data();
    /** @brief 一時ファイルのオブジェクトが受信時のものと一致しない場合は確定しないことを検証する */
    void testStreamedFinalizeRejectsUnsafeTemporary();
    /** @brief 保存先ディレクトリの生成・symlink拒否・緩い権限の締め直しを検証する */
    void testOpenVerifiedModelDirectoryModes();
    /** @brief 一時ファイルが0600で作られ、symlinkを置き換え、親参照を含む名前を拒否することを検証する */
    void testCreatePrivateTemporaryFileIsOwnerOnlyAndReplacesSymlink();
    /** @brief 古い一時ファイルのsymlinkを辿らず、確定先へ書いた内容がリンク先へ漏れないことを検証する */
    void testFinalizeDoesNotFollowStaleTmpSymlink();
    /** @brief 非ストリーミングの確定でも保存先symlinkを拒否し、緩い権限は締め直すことを検証する */
    void testFinalizeModelDownloadRejectsUnsafeDirectory();
    /** @brief サイズ上限の判定入力を用意する */
    void testDownloadSizeLimit_data();
    /** @brief 既知サイズと未知サイズそれぞれの受信上限を検証する */
    void testDownloadSizeLimit();

   private:
    /** @brief 検証済みモデルディレクトリのパス */
    QString modelDirectory() const;
    /** @brief キーに対応するモデル本体のパス */
    QString modelPath(const QString& key) const;
    /** @brief データのSHA256を小文字16進で返す */
    QString sha256(const QByteArray& data) const;
    /** @brief 親ディレクトリを作ってファイルを書き込む */
    void writeFile(const QString& path, const QByteArray& data) const;
    /** @brief ファイルの内容を読む (開けなければ空) */
    QByteArray readFile(const QString& path) const;
    /** @brief 保存先を検証して開き、0600の一時ファイルへ本文を書き出して保持する */
    void openStream(const QString& key, const QByteArray& body, StreamedFile* stream) const;
    /** @brief 保持した記述子のままストリーミング確定を実行する */
    StreamedModelFinalization finalize(const StreamedFile& stream, qint64 expectedBytes,
                                       const QString& expectedSha256) const;

    /** @brief 全テストでファイルを作成する一時ディレクトリ */
    QTemporaryDir tempDir_;
    /** @brief [initTestCase] 前の [XDG_DATA_HOME] の値 (空は未設定) */
    QString originalXdgDataHome_;
};

void ZenzaiDownloadValidationTest::initTestCase() {
    QVERIFY(tempDir_.isValid());
    originalXdgDataHome_ = qEnvironmentVariable("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", tempDir_.path().toUtf8());
}

void ZenzaiDownloadValidationTest::cleanupTestCase() {
    if (originalXdgDataHome_.isEmpty()) {
        qunsetenv("XDG_DATA_HOME");
    } else {
        qputenv("XDG_DATA_HOME", originalXdgDataHome_.toUtf8());
    }
}

void ZenzaiDownloadValidationTest::init() {
    QDir(tempDir_.path()).removeRecursively();
    QVERIFY(QDir().mkpath(tempDir_.path()));
}

QString ZenzaiDownloadValidationTest::modelDirectory() const {
    return tempDir_.path() + "/hazkey-community/zenzai/models";
}

QString ZenzaiDownloadValidationTest::modelPath(const QString& key) const {
    return modelDirectory() + "/" + key + ".gguf";
}

QString ZenzaiDownloadValidationTest::sha256(const QByteArray& data) const {
    return QString::fromLatin1(
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

void ZenzaiDownloadValidationTest::writeFile(const QString& path,
                                             const QByteArray& data) const {
    QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(data), qint64(data.size()));
}

QByteArray ZenzaiDownloadValidationTest::readFile(const QString& path) const {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    return file.readAll();
}

void ZenzaiDownloadValidationTest::openStream(const QString& key, const QByteArray& body,
                                              StreamedFile* stream) const {
    QString error;
    stream->directoryFd = openVerifiedModelDirectory(modelDirectory(), &error);
    QVERIFY2(stream->directoryFd >= 0, qPrintable(error));
    stream->finalName = key + ".gguf";
    stream->temporaryName = stream->finalName + ".tmp";
    stream->fd = createPrivateTemporaryFile(stream->directoryFd, stream->temporaryName, &error);
    QVERIFY2(stream->fd >= 0, qPrintable(error));
    QCOMPARE(::write(stream->fd, body.constData(), static_cast<size_t>(body.size())),
             static_cast<ssize_t>(body.size()));
}

StreamedModelFinalization ZenzaiDownloadValidationTest::finalize(
    const StreamedFile& stream, qint64 expectedBytes, const QString& expectedSha256) const {
    return finalizeStreamedModelDownload(stream.directoryFd, stream.temporaryName,
                                         stream.finalName, stream.fd, expectedBytes,
                                         expectedSha256);
}

void ZenzaiDownloadValidationTest::testStreamedAcceptedArtifactIsFinalized_data() {
    QTest::addColumn<QString>("key");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<qint64>("expectedBytes");

    QTest::newRow("verified body")
        << QString("accepted") << QByteArray("verified streamed model artifact") << qint64(-2);
    QTest::newRow("unknown size zero")
        << QString("accepted-zero") << QByteArray("legacy zenz body") << qint64(0);
    QTest::newRow("unknown size negative")
        << QString("accepted-negative") << QByteArray("legacy zenz body 2") << qint64(-1);
}

void ZenzaiDownloadValidationTest::testStreamedAcceptedArtifactIsFinalized() {
    QFETCH(QString, key);
    QFETCH(QByteArray, body);
    QFETCH(qint64, expectedBytes);
    if (expectedBytes == -2) expectedBytes = body.size();

    // 大文字の期待SHA256も同じ結果になる (比較は大文字小文字を区別しない)
    const QString upperSha = sha256(body).toUpper();
    QCOMPARE(static_cast<int>(validateStreamedModelDownload(
                 body.size(), expectedBytes, sha256(body), upperSha)),
             static_cast<int>(ModelDownloadValidation::Accepted));

    StreamedFile stream;
    openStream(key, body, &stream);
    const StreamedModelFinalization result = finalize(stream, expectedBytes, upperSha);

    QVERIFY2(result.committed, qPrintable(result.errorMessage));
    QCOMPARE(static_cast<int>(result.validation),
             static_cast<int>(ModelDownloadValidation::Accepted));
    QCOMPARE(result.diskBytes, qint64(body.size()));
    QCOMPARE(result.diskSha256Hex, sha256(body));
    QCOMPARE(readFile(modelPath(key)), body);
    QVERIFY(!QFile::exists(modelPath(key) + ".tmp"));
}

void ZenzaiDownloadValidationTest::streamedRejection_data() {
    QTest::addColumn<QString>("key");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<qint64>("expectedBytes");
    QTest::addColumn<QString>("expectedSha256");
    QTest::addColumn<int>("expectedValidation");

    QTest::newRow("size mismatch")
        << QString("rejected-size") << QByteArray("short") << qint64(6)
        << QString() << static_cast<int>(ModelDownloadValidation::SizeMismatch);
    QTest::newRow("checksum mismatch")
        << QString("rejected-checksum") << QByteArray("same-size payload") << qint64(17)
        << sha256(QByteArray("other-payload"))  // 形式は正しいが本文とは異なるSHA256
        << static_cast<int>(ModelDownloadValidation::ChecksumMismatch);
    QTest::newRow("truncated")
        << QString("rejected-truncated") << QByteArray("short") << qint64(6) << QString()
        << static_cast<int>(ModelDownloadValidation::SizeMismatch);
    QTest::newRow("empty body")
        << QString("rejected-empty") << QByteArray() << qint64(1) << QString()
        << static_cast<int>(ModelDownloadValidation::SizeMismatch);
    QTest::newRow("oversized body")
        << QString("rejected-oversize") << QByteArray("too long") << qint64(1)
        << sha256(QByteArray("too long"))  // SHA256が一致してもサイズ超過で拒否する
        << static_cast<int>(ModelDownloadValidation::SizeMismatch);
    QTest::newRow("non hex checksum")
        << QString("rejected-nonhex") << QByteArray("same") << qint64(4)
        << QStringLiteral("not-a-hex-sha")
        << static_cast<int>(ModelDownloadValidation::ChecksumMismatch);
}

void ZenzaiDownloadValidationTest::streamedRejection() {
    QFETCH(QString, key);
    QFETCH(QByteArray, body);
    QFETCH(qint64, expectedBytes);
    QFETCH(QString, expectedSha256);
    QFETCH(int, expectedValidation);
    // 空の期待SHA256は、本文のSHA256とは必ず異なる値として扱う
    if (expectedSha256.isEmpty()) {
        expectedSha256 = sha256(body + QByteArray("x"));
    }

    StreamedFile stream;
    openStream(key, body, &stream);
    const StreamedModelFinalization result = finalize(stream, expectedBytes, expectedSha256);

    QVERIFY(!result.committed);
    QCOMPARE(static_cast<int>(result.validation), expectedValidation);
    QVERIFY(!QFile::exists(modelPath(key)));
    QVERIFY(!QFile::exists(modelPath(key) + ".tmp"));
}

void ZenzaiDownloadValidationTest::testStreamedRejectionClearsTmpAndPreservesExistingModel() {
    const QString path = modelPath("streamed-preserve-existing");
    const QByteArray existingData("previously verified managed model");
    writeFile(path, existingData);
    const QByteArray rejectedData("short");

    StreamedFile stream;
    openStream("streamed-preserve-existing", rejectedData, &stream);
    const StreamedModelFinalization result =
        finalize(stream, rejectedData.size() + 1, sha256(QByteArray("wrong checksum")));

    QVERIFY(!result.committed);
    QCOMPARE(static_cast<int>(result.validation),
             static_cast<int>(ModelDownloadValidation::SizeMismatch));
    QCOMPARE(readFile(path), existingData);
    QVERIFY(!QFile::exists(path + ".tmp"));
}

void ZenzaiDownloadValidationTest::testStreamedFinalizeReplacesOldModelAtomically() {
    const QString path = modelPath("streamed-replace");
    const QByteArray oldData("previously verified managed model");
    const QByteArray newData("new verified streamed body");
    writeFile(path, oldData);

    StreamedFile stream;
    openStream("streamed-replace", newData, &stream);
    // 確定前は旧モデルがそのまま残る (先に削除しない)
    QCOMPARE(readFile(path), oldData);

    const StreamedModelFinalization result = finalize(stream, newData.size(), sha256(newData));
    QVERIFY2(result.committed, qPrintable(result.errorMessage));
    QCOMPARE(readFile(path), newData);
    QVERIFY(!QFile::exists(path + ".tmp"));

    struct stat info {};
    QVERIFY(::stat(QFile::encodeName(path).constData(), &info) == 0);
    QCOMPARE(static_cast<int>(info.st_mode & 0777), 0600);
}

void ZenzaiDownloadValidationTest::testStreamedFinalizeRejectsInPlaceRewriteOfSameInode() {
    const QString path = modelPath("streamed-inplace");
    const QString temporaryPath = path + ".tmp";
    const QByteArray existingData("previously verified managed model");
    const QByteArray receivedBody("body as received from the network");
    const QByteArray rewrittenBody("body rewritten in place by someone!");
    writeFile(path, existingData);

    StreamedFile stream;
    openStream("streamed-inplace", receivedBody, &stream);

    // 受信した本文のSHA256を期待値として、同じinodeの内容を別の記述子から書き換える
    const int rewriter = ::open(QFile::encodeName(temporaryPath).constData(),
                                O_WRONLY | O_TRUNC | O_CLOEXEC);
    QVERIFY(rewriter >= 0);
    QCOMPARE(::write(rewriter, rewrittenBody.constData(),
                     static_cast<size_t>(rewrittenBody.size())),
             static_cast<ssize_t>(rewrittenBody.size()));
    ::close(rewriter);

    const StreamedModelFinalization result =
        finalize(stream, rewrittenBody.size(), sha256(receivedBody));

    // dev/ino/uid/nlinkは同じでも、ディスク上の内容から再計算したSHA256で拒否される
    QVERIFY(!result.committed);
    QCOMPARE(static_cast<int>(result.validation),
             static_cast<int>(ModelDownloadValidation::ChecksumMismatch));
    QCOMPARE(result.diskSha256Hex, sha256(rewrittenBody));
    QCOMPARE(readFile(path), existingData);
    QVERIFY(!QFile::exists(temporaryPath));
}

void ZenzaiDownloadValidationTest::testStreamedFinalizeRejectsUnsafeTemporary_data() {
    QTest::addColumn<QString>("scenario");
    QTest::newRow("swapped regular file") << QString("swapped regular file");
    QTest::newRow("swapped symlink") << QString("swapped symlink");
    QTest::newRow("hard linked temporary") << QString("hard linked temporary");
    QTest::newRow("group writable temporary") << QString("group writable temporary");
    QTest::newRow("missing descriptor") << QString("missing descriptor");
}

void ZenzaiDownloadValidationTest::testStreamedFinalizeRejectsUnsafeTemporary() {
    QFETCH(QString, scenario);
    const QString key = QStringLiteral("unsafe-") + QString(scenario).replace(' ', '-');
    const QString path = modelPath(key);
    const QString temporaryPath = path + ".tmp";
    const QByteArray existingData("previously verified managed model");
    const QByteArray body("verified streamed body");
    const QByteArray victimData("must stay untouched");
    writeFile(path, existingData);

    if (scenario == "missing descriptor") {
        // 記述子が無い場合、パスを開き直して検証済みとみなす経路は存在しない
        const QString victim = tempDir_.path() + "/victim-" + key;
        writeFile(victim, victimData);
        QString error;
        const int directoryFd = openVerifiedModelDirectory(modelDirectory(), &error);
        QVERIFY2(directoryFd >= 0, qPrintable(error));
        const QString temporaryName = key + ".gguf.tmp";
        QVERIFY(QFile::link(victim, modelDirectory() + "/" + temporaryName));

        const StreamedModelFinalization result = finalizeStreamedModelDownload(
            directoryFd, temporaryName, key + ".gguf", -1, body.size(), sha256(body));
        ::close(directoryFd);

        QVERIFY(!result.committed);
        QVERIFY(!result.errorMessage.isEmpty());
        QCOMPARE(readFile(path), existingData);
        QCOMPARE(readFile(victim), victimData);
        QVERIFY(QFileInfo(temporaryPath).isSymLink());
        return;
    }

    StreamedFile stream;
    openStream(key, body, &stream);
    const QString victim = tempDir_.path() + "/victim-" + key;
    if (scenario == "swapped regular file") {
        writeFile(victim, victimData);
        QVERIFY(QFile::rename(temporaryPath, temporaryPath + ".moved"));
        writeFile(temporaryPath, "attacker supplied content");
    } else if (scenario == "swapped symlink") {
        writeFile(victim, victimData);
        QVERIFY(QFile::remove(temporaryPath));
        QVERIFY(QFile::link(victim, temporaryPath));
    } else if (scenario == "hard linked temporary") {
        const QString alias = tempDir_.path() + "/alias-of-" + key;
        QVERIFY(::link(QFile::encodeName(temporaryPath).constData(),
                       QFile::encodeName(alias).constData()) == 0);
    } else {
        QVERIFY(::fchmod(stream.fd, 0666) == 0);
    }

    const StreamedModelFinalization result = finalize(stream, body.size(), sha256(body));
    QVERIFY(!result.committed);
    QVERIFY(!result.errorMessage.isEmpty());
    QCOMPARE(readFile(path), existingData);

    if (scenario == "swapped regular file") {
        QCOMPARE(readFile(temporaryPath), QByteArray("attacker supplied content"));
    } else if (scenario == "swapped symlink") {
        QCOMPARE(readFile(victim), victimData);
        QVERIFY(QFileInfo(temporaryPath).isSymLink());
    }
}

void ZenzaiDownloadValidationTest::testOpenVerifiedModelDirectoryModes() {
    // 新規ディレクトリは0700で作られる
    const QString fresh = tempDir_.path() + "/fresh/models";
    QString error;
    int fd = openVerifiedModelDirectory(fresh, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    struct stat info {};
    QVERIFY(::fstat(fd, &info) == 0);
    ::close(fd);
    QVERIFY(S_ISDIR(info.st_mode));
    QCOMPARE(static_cast<int>(info.st_mode & 0777), 0700);

    // ディレクトリを指すsymlinkは拒否する
    const QString realDirectory = tempDir_.path() + "/real-models";
    const QString linkedDirectory = tempDir_.path() + "/linked-models";
    QVERIFY(QDir().mkpath(realDirectory));
    QVERIFY(::chmod(QFile::encodeName(realDirectory).constData(), 0700) == 0);
    QVERIFY(QFile::link(realDirectory, linkedDirectory));
    error.clear();
    QCOMPARE(openVerifiedModelDirectory(linkedDirectory, &error), -1);
    QVERIFY(!error.isEmpty());

    // umask 002 などで作られた group/other 書込可のディレクトリは、拒否せず書込権限だけを外す
    for (const mode_t mode : {mode_t(0775), mode_t(0757), mode_t(0777)}) {
        const QString directory =
            tempDir_.path() + QStringLiteral("/mode-%1").arg(int(mode), 0, 8);
        QVERIFY(QDir().mkpath(directory));
        QVERIFY(::chmod(QFile::encodeName(directory).constData(), mode) == 0);

        error.clear();
        fd = openVerifiedModelDirectory(directory, &error);
        QVERIFY2(fd >= 0, qPrintable(error));
        QVERIFY(::fstat(fd, &info) == 0);
        ::close(fd);
        QCOMPARE(info.st_mode & (S_IWGRP | S_IWOTH), mode_t(0));
        QCOMPARE(info.st_mode & 0777, mode & 0755);
    }

    // group/otherに書込権限がなければ、読取・実行権限があっても受け入れる
    const QString readable = tempDir_.path() + "/mode-readable";
    QVERIFY(QDir().mkpath(readable));
    QVERIFY(::chmod(QFile::encodeName(readable).constData(), 0755) == 0);
    fd = openVerifiedModelDirectory(readable, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    ::close(fd);
}

void ZenzaiDownloadValidationTest::testCreatePrivateTemporaryFileIsOwnerOnlyAndReplacesSymlink() {
    const QString victim = tempDir_.path() + "/victim-create.txt";
    const QByteArray victimData("must stay untouched");
    writeFile(victim, victimData);
    QVERIFY(QDir().mkpath(modelDirectory()));
    QVERIFY(QFile::link(victim, modelDirectory() + "/create.gguf.tmp"));

    QString error;
    const int directoryFd = openVerifiedModelDirectory(modelDirectory(), &error);
    QVERIFY2(directoryFd >= 0, qPrintable(error));
    const int fd =
        createPrivateTemporaryFile(directoryFd, QStringLiteral("create.gguf.tmp"), &error);
    QVERIFY2(fd >= 0, qPrintable(error));

    struct stat info {};
    QVERIFY(::fstat(fd, &info) == 0);
    QVERIFY(S_ISREG(info.st_mode));
    QCOMPARE(static_cast<int>(info.st_mode & 0777), 0600);
    QCOMPARE(readFile(victim), victimData);
    QVERIFY(!QFileInfo(modelDirectory() + "/create.gguf.tmp").isSymLink());

    // ディレクトリ区切りや親参照を含む名前は受け付けない
    QCOMPARE(createPrivateTemporaryFile(directoryFd, QStringLiteral("../escape.tmp"), &error),
             -1);
    QCOMPARE(createPrivateTemporaryFile(directoryFd, QStringLiteral(".."), &error), -1);
    ::close(fd);
    ::close(directoryFd);
}

void ZenzaiDownloadValidationTest::testFinalizeDoesNotFollowStaleTmpSymlink() {
    const QString path = modelPath("symlinked-tmp");
    const QString victim = tempDir_.path() + "/victim.txt";
    const QByteArray victimData("must stay untouched");
    writeFile(victim, victimData);
    QVERIFY(QDir().mkpath(modelDirectory()));
    QVERIFY(QFile::link(victim, path + ".tmp"));

    const QByteArray body("verified");
    const ModelDownloadValidation validation =
        validateModelDownload(body, body.size(), sha256(body));
    QVERIFY(finalizeModelDownload(path, body, validation));
    QCOMPARE(readFile(path), body);
    QCOMPARE(readFile(victim), victimData);
    QVERIFY(!QFileInfo(path).isSymLink());
}

void ZenzaiDownloadValidationTest::testFinalizeModelDownloadRejectsUnsafeDirectory() {
    const QString realDirectory = tempDir_.path() + "/real-target";
    const QString linkedDirectory = tempDir_.path() + "/linked-target";
    QVERIFY(QDir().mkpath(realDirectory));
    QVERIFY(::chmod(QFile::encodeName(realDirectory).constData(), 0700) == 0);
    QVERIFY(QFile::link(realDirectory, linkedDirectory));

    const QByteArray body("verified");
    QString error;
    QVERIFY(!finalizeModelDownload(linkedDirectory + "/linked.gguf", body,
                                   validateModelDownload(body, body.size(), sha256(body)),
                                   &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(!QFile::exists(realDirectory + "/linked.gguf"));

    // 書込権限の緩いディレクトリは、権限を外した上で保存する
    const QString looseDirectory = tempDir_.path() + "/loose-target";
    QVERIFY(QDir().mkpath(looseDirectory));
    QVERIFY(::chmod(QFile::encodeName(looseDirectory).constData(), 0777) == 0);
    QVERIFY2(finalizeModelDownload(looseDirectory + "/loose.gguf", body,
                                   validateModelDownload(body, body.size(), sha256(body)),
                                   &error),
             qPrintable(error));
    QCOMPARE(readFile(looseDirectory + "/loose.gguf"), body);
    QCOMPARE(QFileInfo(looseDirectory).permissions() &
                 (QFileDevice::WriteGroup | QFileDevice::WriteOther),
             QFileDevice::Permissions());
}

void ZenzaiDownloadValidationTest::testDownloadSizeLimit_data() {
    QTest::addColumn<qint64>("expectedBytes");
    QTest::newRow("known expected size") << qint64(1000);
    QTest::newRow("unknown expected size") << qint64(0);
}

void ZenzaiDownloadValidationTest::testDownloadSizeLimit() {
    QFETCH(qint64, expectedBytes);
    if (expectedBytes > 0) {
        QVERIFY(!downloadExceedsSizeLimit(0, -1, expectedBytes));
        QVERIFY(!downloadExceedsSizeLimit(expectedBytes, expectedBytes, expectedBytes));
        QVERIFY(downloadExceedsSizeLimit(expectedBytes + 1, -1, expectedBytes));
        QVERIFY(downloadExceedsSizeLimit(10, expectedBytes + 1, expectedBytes));
        QVERIFY(!downloadExceedsSizeLimit(10, 0, expectedBytes));
        return;
    }

    // 配布中の最大モデル (jinen-v2-small f16, 219865856バイト) を余裕を持って受け入れ、1 GiB未満に抑える
    const qint64 limit = kUnknownSizeModelDownloadLimitBytes;
    QCOMPARE(limit, Q_INT64_C(1) << 30);
    QVERIFY(limit > Q_INT64_C(219865856) * 4);
    QVERIFY(!downloadExceedsSizeLimit(Q_INT64_C(219865856), Q_INT64_C(219865856), 0));
    QVERIFY(downloadExceedsSizeLimit(Q_INT64_C(2) << 30, -1, 0));
    for (const qint64 unknown : {qint64(0), qint64(-1)}) {
        QVERIFY(!downloadExceedsSizeLimit(limit, limit, unknown));
        QVERIFY(downloadExceedsSizeLimit(limit + 1, -1, unknown));
        QVERIFY(downloadExceedsSizeLimit(0, limit + 1, unknown));
    }
}

QTEST_MAIN(ZenzaiDownloadValidationTest)
#include "zenzai_download_validation_test.moc"
