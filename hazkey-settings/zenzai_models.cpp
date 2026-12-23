/**
 * @file zenzai_models.cpp
 * @brief Zenzaiモデルカタログとローカル管理処理の実装
 *
 * 固定カタログのメタデータを提供して、XDGのデータディレクトリ配下で管理対象モデルとアクティブモデル用シンボリックリンクを操作する
 */

#include "zenzai_models.h"
#include "zenzai_download_validation.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QtEndian>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
// NOTE:
// 以下はGUIスレッド専用を前提とした単一スレッドキャッシュである
// スナップショット取得 (downloadedModelKeys/isModelDownloaded/calculateSHA256) と
// 管理対象ファイルへの書き込み (ダウンロード完了・移行・削除) は全てGUIスレッドで走るため、ロックは不要
// 他スレッドから呼ぶ場合は別途同期を導入すること
struct Sha256CacheEntry {
    qint64 size = -1;
    QDateTime lastModified;
    QString sha256;
};

QHash<QString, Sha256CacheEntry>& sha256Cache() {
    static QHash<QString, Sha256CacheEntry> cache;
    return cache;
}

int& sha256ComputeCounter() {
    static int count = 0;
    return count;
}

QString sha256CacheKey(const QString& filePath) {
    return QFileInfo(filePath).absoluteFilePath();
}

void invalidateCachedSHA256(const QString& filePath) {
    sha256Cache().remove(sha256CacheKey(filePath));
}

QString computeSHA256Uncached(const QString& filePath) {
    ++sha256ComputeCounter();
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) {
        file.close();
        return QString();
    }

    file.close();
    return QString(hash.result().toHex());
}

// statで検証済みのSHA256を返す ヒット時はファイルを読み直さない
QString cachedSHA256(const QString& filePath) {
    const QFileInfo before(filePath);
    const QString key = before.absoluteFilePath();
    auto& cache = sha256Cache();
    if (!before.exists() || !before.isFile()) {
        cache.remove(key);
        return QString();
    }
    const auto it = cache.constFind(key);
    if (it != cache.constEnd() && !it->sha256.isEmpty()
        && it->size == before.size()
        && it->lastModified == before.lastModified()) {
        return it->sha256;
    }
    const QString sha = computeSHA256Uncached(filePath);
    if (sha.isEmpty()) {
        // 読み取り失敗はキャッシュしない (後続リトライで再計算させる)
        return sha;
    }
    // ハッシュ中に外部から書き換えられた場合はキャッシュしない
    const QFileInfo after(filePath);
    if (!after.exists() || !after.isFile()
        || after.size() != before.size()
        || after.lastModified() != before.lastModified()) {
        cache.remove(key);
        return sha;
    }
    Sha256CacheEntry entry;
    entry.size = after.size();
    entry.lastModified = after.lastModified();
    entry.sha256 = sha;
    cache.insert(key, entry);
    return sha;
}

// GGUF v2/v3のヘッダだけを読んで general.architecture を取り出すための定数
// 仕様 (gguf.md) の可変長値・配列は、残量で上限を確認しながら読み飛ばす
constexpr qint64 kGgufHeaderReadLimitBytes = 1024 * 1024;
constexpr quint64 kGgufMaxKeyValueCount = 64;
constexpr quint64 kGgufMaxKeyLengthBytes = 256;
constexpr quint64 kGgufMaxStringValueBytes = 256;
constexpr int kGgufMaxArrayDepth = 4;

/** @brief GGUFの値型 (gguf_type) */
enum GgufValueType : quint32 {
    kGgufUint8 = 0,
    kGgufInt8 = 1,
    kGgufUint16 = 2,
    kGgufInt16 = 3,
    kGgufUint32 = 4,
    kGgufInt32 = 5,
    kGgufFloat32 = 6,
    kGgufBool = 7,
    kGgufString = 8,
    kGgufArray = 9,
    kGgufUint64 = 10,
    kGgufInt64 = 11,
    kGgufFloat64 = 12,
};

/** @brief 範囲外アクセスを検出するリトルエンディアン読み取りカーソル */
class GgufHeaderReader {
public:
    explicit GgufHeaderReader(const QByteArray& data) : data_(data) {}

    bool ok() const { return ok_; }
    qint64 remaining() const { return static_cast<qint64>(data_.size()) - position_; }

    bool readU32(quint32& value) {
        if (!ensure(4)) {
            return false;
        }
        value = qFromLittleEndian<quint32>(data_.constData() + position_);
        position_ += 4;
        return true;
    }

    bool readU64(quint64& value) {
        if (!ensure(8)) {
            return false;
        }
        value = qFromLittleEndian<quint64>(data_.constData() + position_);
        position_ += 8;
        return true;
    }

    bool readBytes(qint64 length, const char*& out) {
        if (!ensure(length)) {
            return false;
        }
        out = data_.constData() + position_;
        position_ += length;
        return true;
    }

private:
    bool ensure(qint64 length) {
        if (!ok_ || length < 0 || remaining() < length) {
            ok_ = false;
            return false;
        }
        return true;
    }

    const QByteArray& data_;
    qint64 position_ = 0;
    bool ok_ = true;
};

/** @brief 固定長の値型のバイト数 可変長 (STRING/ARRAY) と未知の型は0 */
qint64 ggufFixedValueSize(quint32 type) {
    switch (type) {
    case kGgufUint8:
    case kGgufInt8:
    case kGgufBool:
        return 1;
    case kGgufUint16:
    case kGgufInt16:
        return 2;
    case kGgufUint32:
    case kGgufInt32:
    case kGgufFloat32:
        return 4;
    case kGgufUint64:
    case kGgufInt64:
    case kGgufFloat64:
        return 8;
    default:
        return 0;
    }
}

/** @brief 値を読み飛ばす (配列は深さ上限つきで再帰する) */
bool skipGgufValue(GgufHeaderReader& reader, quint32 type, int depth) {
    const char* ignored = nullptr;
    const qint64 fixedSize = ggufFixedValueSize(type);
    if (fixedSize > 0) {
        return reader.readBytes(fixedSize, ignored);
    }
    if (type == kGgufString) {
        quint64 length = 0;
        if (!reader.readU64(length)
            || length > static_cast<quint64>(reader.remaining())) {
            return false;
        }
        return reader.readBytes(static_cast<qint64>(length), ignored);
    }
    if (type != kGgufArray || depth >= kGgufMaxArrayDepth) {
        return false;
    }
    quint32 elementType = 0;
    quint64 count = 0;
    if (!reader.readU32(elementType) || !reader.readU64(count)) {
        return false;
    }
    const qint64 elementSize = ggufFixedValueSize(elementType);
    if (elementSize > 0) {
        if (count > static_cast<quint64>(reader.remaining() / elementSize)) {
            return false;
        }
    } else if (count > static_cast<quint64>(reader.remaining())) {
        return false;
    }
    for (quint64 i = 0; i < count; ++i) {
        if (!skipGgufValue(reader, elementType, depth + 1)) {
            return false;
        }
    }
    return true;
}

/** @brief 読み込んだヘッダから general.architecture を探す 不正な形式は空文字列 */
QString parseGgufArchitecture(const QByteArray& header) {
    GgufHeaderReader reader(header);
    const char* magic = nullptr;
    if (!reader.readBytes(4, magic) || std::memcmp(magic, "GGUF", 4) != 0) {
        return QString();
    }
    quint32 version = 0;
    if (!reader.readU32(version) || (version != 2 && version != 3)) {
        return QString();
    }
    quint64 tensorCount = 0;
    quint64 keyValueCount = 0;
    if (!reader.readU64(tensorCount) || !reader.readU64(keyValueCount)) {
        return QString();
    }
    // サーバ (ZenzaiModelCapabilities.ggufArchitecture(modelURL:)) と同じく、先頭から上限件数までだけを走査する
    const quint64 scanCount = std::min(keyValueCount, kGgufMaxKeyValueCount);
    for (quint64 i = 0; i < scanCount; ++i) {
        quint64 keyLength = 0;
        const char* key = nullptr;
        if (!reader.readU64(keyLength) || keyLength == 0 || keyLength > kGgufMaxKeyLengthBytes
            || !reader.readBytes(static_cast<qint64>(keyLength), key)) {
            return QString();
        }
        quint32 valueType = 0;
        if (!reader.readU32(valueType)) {
            return QString();
        }
        const bool isArchitectureKey =
            keyLength == 20 && std::memcmp(key, "general.architecture", 20) == 0;
        if (isArchitectureKey && valueType == kGgufString) {
            quint64 valueLength = 0;
            const char* value = nullptr;
            if (!reader.readU64(valueLength) || valueLength > kGgufMaxStringValueBytes
                || !reader.readBytes(static_cast<qint64>(valueLength), value)) {
                return QString();
            }
            return QString::fromUtf8(value, static_cast<int>(valueLength));
        }
        if (!skipGgufValue(reader, valueType, 0)) {
            return QString();
        }
    }
    return QString();
}

/** @brief 通常ファイルだけを非ブロッキングで開いて先頭1[MiB]を読む 読めない場合はfalse */
bool readGgufArchitectureHeader(const QString& canonicalPath, QString& architecture) {
    const QByteArray pathBytes = QFile::encodeName(canonicalPath);
    const int fd = ::open(pathBytes.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return false;
    }
    struct stat status {};
    if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        ::close(fd);
        return false;
    }
    QByteArray header;
    header.reserve(static_cast<int>(kGgufHeaderReadLimitBytes));
    char chunk[16384];
    bool readFailed = false;
    while (header.size() < kGgufHeaderReadLimitBytes) {
        const qint64 want = qMin<qint64>(static_cast<qint64>(sizeof(chunk)),
                                         kGgufHeaderReadLimitBytes - header.size());
        const ssize_t got = ::read(fd, chunk, static_cast<size_t>(want));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            readFailed = true;
            break;
        }
        if (got == 0) {
            break;
        }
        header.append(chunk, static_cast<int>(got));
    }
    ::close(fd);
    if (readFailed) {
        return false;
    }
    architecture = parseGgufArchitecture(header);
    return true;
}

struct GgufArchitectureCacheEntry {
    qint64 size = -1;
    QDateTime lastModified;
    QString architecture;
};

QHash<QString, GgufArchitectureCacheEntry>& ggufArchitectureCache() {
    static QHash<QString, GgufArchitectureCacheEntry> cache;
    return cache;
}
} // namespace

const QVector<ZenzaiModelFamily>& availableZenzaiModelFamilies() {
    /**
     * @brief アプリケーションが提供する固定モデル系列カタログ
     *
     * @details 各エントリのURL、SHA256、表示サイズ、推奨フラグ、旧世代フラグ、期待バイト数はアプリケーションデータ契約の一部であり、実行時には変更されない
     *          先頭4件は単一バリアントのzenz系列であり、
     *          順に推奨の現行small、zenz-v3.5-xsmall、小容量のxsmall、旧世代smallが並ぶ
     *          続く2件はjinen-v2 small/xsmall系列 (各4量子化バリアント)、末尾2件はNagamochi v1 Stage 1/2系列 (各1バリアント) である
     *          全バリアントのexpectedBytesは実測値である (zenz系列はHugging Faceが返すx-linked-sizeで、同時に返るx-linked-etagがここに固定したSHA256と一致することを確認済み)
     *          このためダウンロードは全て正確なサイズ検証と上限判定の対象となり、未知サイズ用の上限 (kUnknownSizeModelDownloadLimitBytes) はカタログ外のオプションに対する安全網にとどまる
     *          zenz-v3.5-xsmallを除くzenz系列の帰属フィールド (author/sourceUrl/licenseName/licenseUrl) は空のままで、
     *          zenz-v3.5-xsmall系列、jinen系列、Nagamochi系列は作成者・配布元・ライセンスの情報を保持する
     */
    static const QVector<ZenzaiModelFamily> families = {
        /** @brief 推奨される現行small系列 (単一バリアント、約74[MB]) */
        {
            QStringLiteral("zenz-v3.2-small"),
            QStringLiteral("zenz-v3.2-small"),
            QCoreApplication::translate("MainWindow",
                              "Recommended: Best conversion accuracy."),
            {
                {
                    QStringLiteral("zenz-v3.2-small"),
                    QStringLiteral("zenz-v3.2-small (Q5_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Recommended: Best conversion accuracy."),
                    QStringLiteral(
                        "https://huggingface.co/Miwa-Keita/zenz-v3.2-small-gguf/resolve/"
                        "main/ggml-model-Q5_K_M.gguf"),
                    QStringLiteral(
                        "29c223d4c23327b80fd13ebb5ab2555057a46317997d5da391584ffbef0db"
                        "673"),
                    QStringLiteral("~74 MB"),
                    true,
                    false,
                    73871936,
                },
            },
            QString(), // 作成者 (帰属表示なしのため空)
            QString(), // 配布元URL (帰属表示なしのため空)
            QString(), // ライセンス名 (帰属表示なしのため空)
            QString(), // ライセンスURL (帰属表示なしのため空)
            true,      // 条件付け対応
            true,      // 右文脈対応
            true,      // アラインメント区切り対応
        },
        /** @brief 新しい構造 (zenz-hc4) の小容量系列 (単一バリアント、約58[MB]) */
        {
            QStringLiteral("zenz-v3.5-xsmall"),
            QStringLiteral("zenz-v3.5-xsmall"),
            QCoreApplication::translate(
                "MainWindow",
                "Small model with a new architecture.\n"
                "Lighter than zenz-v3.2-small, with lower accuracy."),
            {
                {
                    QStringLiteral("zenz-v3.5-xsmall"),
                    QStringLiteral("zenz-v3.5-xsmall (Q8_0)"),
                    QCoreApplication::translate(
                        "MainWindow",
                        "Small model with a new architecture.\n"
                        "Lighter than zenz-v3.2-small, with lower accuracy."),
                    QStringLiteral(
                        "https://huggingface.co/Miwa-Keita/zenz-v3.5-xsmall-gguf/resolve/"
                        "3f1dd14ab8e172e9be09ed02b9772678b9b5705a/ggml-model-Q8_0.gguf"),
                    QStringLiteral(
                        "47267b1158ef284d6b1229afd96c66ac6e1c520c41f73219792c49c9381df64b"),
                    QStringLiteral("~58 MB"),
                    false,
                    false,
                    58415808,
                },
            },
            QStringLiteral("Miwa-Keita"),
            QStringLiteral("https://huggingface.co/Miwa-Keita/zenz-v3.5-xsmall-gguf"),
            QStringLiteral("CC-BY-SA-4.0"),
            QStringLiteral("https://creativecommons.org/licenses/by-sa/4.0/"),
            true,      // 条件付け対応
            true,      // 右文脈対応
            true,      // アラインメント区切り対応
        },
        /** @brief 小容量でCPU上の高速動作を意図したxsmall系列 (単一バリアント、約21[MB]) */
        {
            QStringLiteral("zenz-v3.2-xsmall"),
            QStringLiteral("zenz-v3.2-xsmall"),
            QCoreApplication::translate("MainWindow",
                              "Smaller size. Faster on CPU, slightly lower accuracy."),
            {
                {
                    QStringLiteral("zenz-v3.2-xsmall"),
                    QStringLiteral("zenz-v3.2-xsmall (Q5_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Smaller size. Faster on CPU, slightly lower accuracy."),
                    QStringLiteral(
                        "https://huggingface.co/Miwa-Keita/zenz-v3.2-xsmall-gguf/resolve/"
                        "main/ggml-model-Q5_K_M.gguf"),
                    QStringLiteral(
                        "00c64b3d318045a708d0cad5434faccab10f5481a49e6362864551fd0995fa"
                        "58"),
                    QStringLiteral("~21 MB"),
                    false,
                    false,
                    20970304,
                },
            },
            QString(), // 作成者 (帰属表示なしのため空)
            QString(), // 配布元URL (帰属表示なしのため空)
            QString(), // ライセンス名 (帰属表示なしのため空)
            QString(), // ライセンスURL (帰属表示なしのため空)
            true,      // 条件付け対応
            true,      // 右文脈対応
            true,      // アラインメント区切り対応
        },
        /** @brief 旧世代との互換性を担うsmall系列 (単一バリアント、約74[MB]) */
        {
            QStringLiteral("zenz-v3.1-small"),
            QStringLiteral("zenz-v3.1-small"),
            QCoreApplication::translate("MainWindow",
                              "Previous version. Legacy compatibility."),
            {
                {
                    QStringLiteral("zenz-v3.1-small"),
                    QStringLiteral("zenz-v3.1-small (Q5_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Previous version. Legacy compatibility."),
                    QStringLiteral(
                        "https://huggingface.co/Miwa-Keita/zenz-v3.1-small-gguf/resolve/"
                        "main/ggml-model-Q5_K_M.gguf"),
                    QStringLiteral(
                        "4de930c06bef8c263aa1aa40684af206db4ce1b96375b3b8ed0ea508e0b14f"
                        "6c"),
                    QStringLiteral("~74 MB"),
                    false,
                    true,
                    73871968,
                },
            },
        },
        /** @brief jinen-v2 small系列 (4量子化バリアント) */
        {
            QStringLiteral("jinen-v2-small"),
            QStringLiteral("jinen-v2-small"),
            QCoreApplication::translate("MainWindow",
                              "Jinen v2 small model. Choose a quantization."),
            {
                {
                    QStringLiteral("jinen-v2-small-f16"),
                    QStringLiteral("jinen-v2-small (f16)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 small model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-small.gguf/resolve/"
                        "main/jinen-v2-small-f16.gguf"),
                    QStringLiteral(
                        "904c40debcf04e6189d63c046425051bfa4c999ca22962c50dd01a7776af6820"),
                    QStringLiteral("~210 MB"),
                    false,
                    false,
                    219865856,
                    QStringLiteral("f16"),
                },
                {
                    QStringLiteral("jinen-v2-small-Q8_0"),
                    QStringLiteral("jinen-v2-small (Q8_0)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 small model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-small.gguf/resolve/"
                        "main/jinen-v2-small-Q8_0.gguf"),
                    QStringLiteral(
                        "215fe5a513fffdc7c9570a8bf1ad45439d80dc7db2b2f43a1c55f28ffc9fba99"),
                    QStringLiteral("~112 MB"),
                    false,
                    false,
                    117197472,
                    QStringLiteral("Q8_0"),
                },
                {
                    QStringLiteral("jinen-v2-small-Q5_K_M"),
                    QStringLiteral("jinen-v2-small (Q5_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 small model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-small.gguf/resolve/"
                        "main/jinen-v2-small-Q5_K_M.gguf"),
                    QStringLiteral(
                        "80482707513d6b67dafc31774371cf95d765542abf8d74eebf5f32f92d788bd3"),
                    QStringLiteral("~77 MB"),
                    false,
                    false,
                    81117824,
                    QStringLiteral("Q5_K_M"),
                },
                {
                    QStringLiteral("jinen-v2-small-Q4_K_M"),
                    QStringLiteral("jinen-v2-small (Q4_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 small model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-small.gguf/resolve/"
                        "main/jinen-v2-small-Q4_K_M.gguf"),
                    QStringLiteral(
                        "26a6a71020a8d12908615d6ed2541ad6d6d9b73fc179d8d5472eb1c709bb1300"),
                    QStringLiteral("~69 MB"),
                    false,
                    false,
                    72123008,
                    QStringLiteral("Q4_K_M"),
                },
            },
            QStringLiteral("togatogah"),
            QStringLiteral("https://huggingface.co/togatogah/jinen-v2-small.gguf"),
            QStringLiteral("CC-BY-SA-4.0"),
            QStringLiteral("https://creativecommons.org/licenses/by-sa/4.0/"),
            // jinen-v2系は条件トークンによる条件付けを持たない
            false,
        },
        /** @brief jinen-v2 xsmall系列 (4量子化バリアント) */
        {
            QStringLiteral("jinen-v2-xsmall"),
            QStringLiteral("jinen-v2-xsmall"),
            QCoreApplication::translate("MainWindow",
                              "Jinen v2 xsmall model. Choose a quantization."),
            {
                {
                    QStringLiteral("jinen-v2-xsmall-f16"),
                    QStringLiteral("jinen-v2-xsmall (f16)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 xsmall model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-xsmall.gguf/resolve/"
                        "main/jinen-v2-xsmall-f16.gguf"),
                    QStringLiteral(
                        "1010735eed3794d116d572edc51080abb0e1a59c94bc6f6865429637f4d6f7f3"),
                    QStringLiteral("~69 MB"),
                    false,
                    false,
                    72089024,
                    QStringLiteral("f16"),
                },
                {
                    QStringLiteral("jinen-v2-xsmall-Q8_0"),
                    QStringLiteral("jinen-v2-xsmall (Q8_0)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 xsmall model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-xsmall.gguf/resolve/"
                        "main/jinen-v2-xsmall-Q8_0.gguf"),
                    QStringLiteral(
                        "bc75a02512bdbb2a4786fec281a57d4d58ac3c2f118c3a29c2a9b41f2a4898b7"),
                    QStringLiteral("~37 MB"),
                    false,
                    false,
                    38664224,
                    QStringLiteral("Q8_0"),
                },
                {
                    QStringLiteral("jinen-v2-xsmall-Q5_K_M"),
                    QStringLiteral("jinen-v2-xsmall (Q5_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 xsmall model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-xsmall.gguf/resolve/"
                        "main/jinen-v2-xsmall-Q5_K_M.gguf"),
                    QStringLiteral(
                        "24ff3af5db712fbbb4aa9254ee28ec4d731207134471ab68b06c1828726284c2"),
                    QStringLiteral("~27 MB"),
                    false,
                    false,
                    28261056,
                    QStringLiteral("Q5_K_M"),
                },
                {
                    QStringLiteral("jinen-v2-xsmall-Q4_K_M"),
                    QStringLiteral("jinen-v2-xsmall (Q4_K_M)"),
                    QCoreApplication::translate("MainWindow",
                                      "Jinen v2 xsmall model. Choose a quantization."),
                    QStringLiteral(
                        "https://huggingface.co/togatogah/jinen-v2-xsmall.gguf/resolve/"
                        "main/jinen-v2-xsmall-Q4_K_M.gguf"),
                    QStringLiteral(
                        "1783be74e4bf0eaadcd6f217ec6dea06cecb0833b94c24b417b93d93fbe01d4e"),
                    QStringLiteral("~25 MB"),
                    false,
                    false,
                    26278592,
                    QStringLiteral("Q4_K_M"),
                },
            },
            QStringLiteral("togatogah"),
            QStringLiteral("https://huggingface.co/togatogah/jinen-v2-xsmall.gguf"),
            QStringLiteral("CC-BY-SA-4.0"),
            QStringLiteral("https://creativecommons.org/licenses/by-sa/4.0/"),
            // jinen-v2系は条件トークンによる条件付けを持たない
            false,
        },
        /** @brief Nagamochi v1 Stage 1系列 (RWKV-7、単一バリアント、約79[MB]) */
        {
            QStringLiteral("nagamochi-v1-stage1"),
            QStringLiteral("nagamochi-v1-stage1"),
            QCoreApplication::translate(
                "MainWindow",
                "Nagamochi v1 (RWKV-7) Stage 1.\n"
                "Recommended among the Nagamochi models.\n"
                "Trained on the same data as zenz."),
            {
                {
                    QStringLiteral("nagamochi-v1-stage1-Q5_K_M"),
                    QStringLiteral("nagamochi-v1-stage1 (Q5_K_M)"),
                    QCoreApplication::translate(
                        "MainWindow",
                        "Nagamochi v1 (RWKV-7) Stage 1.\n"
                        "Recommended among the Nagamochi models.\n"
                        "Trained on the same data as zenz."),
                    QStringLiteral(
                        "https://huggingface.co/Miwa-Keita/nagamochi-v1-stage1-gguf/resolve/"
                        "22c428a19cd1b8f7380a4ea7f7b876ae1c263047/model-Q5_K_M.gguf"),
                    QStringLiteral(
                        "e0fe34a7d8d3c3411d81834436d26745b4c61cbafab541bda9a8cc5728f0f952"),
                    QStringLiteral("~79 MB"),
                    false,
                    false,
                    79340960,
                    QStringLiteral("Q5_K_M"),
                },
            },
            QStringLiteral("Miwa-Keita"),
            QStringLiteral("https://huggingface.co/Miwa-Keita/nagamochi-v1-stage1-gguf"),
            QStringLiteral("Apache-2.0 (weights) / CC-BY-SA-4.0 (tokenizer)"),
            QStringLiteral("https://www.apache.org/licenses/LICENSE-2.0"),
            true,      // 条件付け対応 (zenzと同じプロンプト形式)
            true,      // 右文脈対応
            true,      // アラインメント区切り対応
        },
        /** @brief Nagamochi v1 Stage 2系列 (RWKV-7、単一バリアント、約79[MB]) */
        {
            QStringLiteral("nagamochi-v1-stage2"),
            QStringLiteral("nagamochi-v1-stage2"),
            QCoreApplication::translate(
                "MainWindow",
                "Nagamochi v1 (RWKV-7) Stage 2.\n"
                "Extra training with input history and corrections.\n"
                "Less accurate than Stage 1 without context.\n"
                "Records and uses correction history while input history is enabled."),
            {
                {
                    QStringLiteral("nagamochi-v1-stage2-Q5_K_M"),
                    QStringLiteral("nagamochi-v1-stage2 (Q5_K_M)"),
                    QCoreApplication::translate(
                        "MainWindow",
                        "Nagamochi v1 (RWKV-7) Stage 2.\n"
                        "Extra training with input history and corrections.\n"
                        "Less accurate than Stage 1 without context.\n"
                        "Records and uses correction history while input history is enabled."),
                    QStringLiteral(
                        "https://huggingface.co/Miwa-Keita/nagamochi-v1-stage2-gguf/resolve/"
                        "f8c94fb3efe4915b21dddf8bdeafd3a27682d8d4/model-Q5_K_M.gguf"),
                    QStringLiteral(
                        "bac5d6a0e9dd3a110c51b242eb9239f278e1bf8a5747a8611de8b0af9743c05c"),
                    QStringLiteral("~79 MB"),
                    false,
                    false,
                    79340960,
                    QStringLiteral("Q5_K_M"),
                },
            },
            QStringLiteral("Miwa-Keita"),
            QStringLiteral("https://huggingface.co/Miwa-Keita/nagamochi-v1-stage2-gguf"),
            QStringLiteral("Apache-2.0 (weights) / CC-BY-SA-4.0 (tokenizer)"),
            QStringLiteral("https://www.apache.org/licenses/LICENSE-2.0"),
            true,      // 条件付け対応 (zenzと同じプロンプト形式)
            true,      // 右文脈対応
            true,      // アラインメント区切り対応
        },
    };
    return families;
}

const QVector<ZenzaiModelOption>& availableZenzaiModels() {
    /**
     * @brief 系列カタログを平坦化したアーティファクト一覧
     *
     * @details availableZenzaiModelFamilies()の各系列のvariantsを順に連結したもので、従来の呼び出し側 (mainwindow.cpp等) との互換性を保つ
     *          先頭4件はzenz系列の単一バリアントである
     */
    static const QVector<ZenzaiModelOption> options = []() {
        QVector<ZenzaiModelOption> flat;
        for (const auto& family : availableZenzaiModelFamilies()) {
            flat += family.variants;
        }
        return flat;
    }();
    return options;
}

const ZenzaiModelOption* findZenzaiModelByKey(const QString& key) {
    for (const auto& m : availableZenzaiModels()) {
        if (m.key == key) {
            return &m;
        }
    }
    return nullptr;
}

const ZenzaiModelFamily* findZenzaiFamilyByKey(const QString& key) {
    for (const auto& family : availableZenzaiModelFamilies()) {
        if (family.familyKey == key) {
            return &family;
        }
        for (const auto& variant : family.variants) {
            if (variant.key == key) {
                return &family;
            }
        }
    }
    return nullptr;
}

bool isJinenModelPath(const QString& path) {
    const QString fileName = QFileInfo(path).fileName();
    const QString target = fileName.isEmpty() ? path : fileName;
    return target.contains(QStringLiteral("jinen"), Qt::CaseInsensitive);
}

QString ggufArchitecture(const QString& filePath) {
    // シンボリックリンク越しでも実体ファイルの同一性でキャッシュするため、実体パスへ解決する
    const QString canonicalPath = QFileInfo(filePath).canonicalFilePath();
    if (canonicalPath.isEmpty()) {
        return QString();
    }
    const QFileInfo before(canonicalPath);
    if (!before.isFile()) {
        return QString();
    }
    auto& cache = ggufArchitectureCache();
    const auto it = cache.constFind(canonicalPath);
    if (it != cache.constEnd() && it->size == before.size()
        && it->lastModified == before.lastModified()) {
        return it->architecture;
    }
    QString architecture;
    if (!readGgufArchitectureHeader(canonicalPath, architecture)) {
        return QString();
    }
    // 読み取り中に外部から書き換えられた場合はキャッシュしない
    const QFileInfo after(canonicalPath);
    if (after.isFile() && after.size() == before.size()
        && after.lastModified() == before.lastModified()) {
        GgufArchitectureCacheEntry entry;
        entry.size = after.size();
        entry.lastModified = after.lastModified();
        entry.architecture = architecture;
        cache.insert(canonicalPath, entry);
    }
    return architecture;
}

bool zenzaiModelSupportsConditioning(const QString& modelKey) {
    if (const ZenzaiModelFamily* family = findZenzaiFamilyByKey(modelKey)) {
        return family->supportsConditioning;
    }
    // カタログ外 (カスタム重み等) はGGUFのアーキテクチャを優先し、
    // Nagamochi (rwkv7) はzenzと同じプロンプト形式で条件付けトークンを持つ
    if (ggufArchitecture(modelKey).compare(QStringLiteral("rwkv7"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    // それ以外はファイル名で推定して、不明な場合は有効側に倒す
    return !isJinenModelPath(modelKey);
}

namespace {
// ファイル名から"zenz-v<major>.<minor>"を拾う共通推定 (マイナー部省略時は0扱い、右文脈とアラインメント区切りで共有)
// 拡張子 (.gguf) を除いた小文字名の部分一致で判定して、マッチしなければfalseを返す
bool zenzVersionFromModelName(const QString& modelKeyOrPath, int& major, int& minor) {
    QString fileName = QFileInfo(modelKeyOrPath).fileName();
    if (fileName.isEmpty()) {
        fileName = modelKeyOrPath;
    }
    fileName = fileName.toLower();
    if (fileName.endsWith(QStringLiteral(".gguf"))) {
        fileName.chop(QStringLiteral(".gguf").size());
    }

    static const QRegularExpression versionPattern(
        QStringLiteral("zenz-v(\\d+)(?:\\.(\\d+))?"));
    const QRegularExpressionMatch match = versionPattern.match(fileName);
    if (!match.hasMatch()) {
        return false;
    }
    major = match.captured(1).toInt();
    minor = match.captured(2).isEmpty() ? 0 : match.captured(2).toInt();
    return true;
}

// 世代番号から v3.2 以降かどうかを判定する (右文脈・アラインメント区切り共通の閾値)
bool zenzVersionIsV32OrNewer(int major, int minor) {
    return major > 3 || (major == 3 && minor >= 2);
}
}  // namespace

bool zenzaiModelSupportsRightContext(const QString& modelKeyOrPath) {
    if (const ZenzaiModelFamily* family = findZenzaiFamilyByKey(modelKeyOrPath)) {
        return family->supportsRightContext;
    }
    // カタログ外 (カスタム重み等) はGGUFのアーキテクチャを優先し、Nagamochi (rwkv7) は対応とする
    if (ggufArchitecture(modelKeyOrPath).compare(QStringLiteral("rwkv7"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    // それ以外はファイル名で世代を推定する
    if (isJinenModelPath(modelKeyOrPath)) {
        return false;
    }

    int major = 0;
    int minor = 0;
    if (!zenzVersionFromModelName(modelKeyOrPath, major, minor)) {
        // 名前から世代を判別できないモデルは対応側に倒す
        return true;
    }
    return zenzVersionIsV32OrNewer(major, minor);
}

bool zenzaiModelSupportsAlignmentSeparator(const QString& modelKeyOrPath) {
    if (const ZenzaiModelFamily* family = findZenzaiFamilyByKey(modelKeyOrPath)) {
        return family->supportsAlignmentSeparator;
    }
    // カタログ外 (カスタム重み等) はGGUFのアーキテクチャを優先し、Nagamochi (rwkv7) は対応とする
    if (ggufArchitecture(modelKeyOrPath).compare(QStringLiteral("rwkv7"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    // それ以外は右文脈と同じファイル名推定だが、判別不能は非対応側に倒す (右文脈とは逆)
    if (isJinenModelPath(modelKeyOrPath)) {
        return false;
    }

    int major = 0;
    int minor = 0;
    if (!zenzVersionFromModelName(modelKeyOrPath, major, minor)) {
        return false;
    }
    return zenzVersionIsV32OrNewer(major, minor);
}

QString ZenzaiModelManager::getZenzaiDir() {
    QString dataHome = qEnvironmentVariable("XDG_DATA_HOME");
    // XDG Base Directory仕様に従い、絶対パスでない値は無効として既定位置を使う (サーバと同じ規則)
    if (!dataHome.startsWith(QLatin1Char('/'))) {
        dataHome = QDir::homePath() + "/.local/share";
    }
    return dataHome + "/hazkey-community/zenzai";
}

QString ZenzaiModelManager::getModelsDir() {
    return getZenzaiDir() + "/models";
}

QString ZenzaiModelManager::getSymlinkPath() {
    return getZenzaiDir() + "/zenzai.gguf";
}

QString ZenzaiModelManager::getModelPath(const QString& key) {
    return getModelsDir() + "/" + key + ".gguf";
}

bool isManagedLegacyGenerationModel(const QString& path,
                                    const QVector<ZenzaiModelOption>& catalog) {
    // 用途は「最新ではありません」という案内表示だけで、機能の有効化には関与しない
    // そのため内容の検証 (SHA256) はGUIスレッドでは行わず、管理ディレクトリ内の
    // カタログ名ファイルをメタデータ (名前とサイズ) だけで識別する
    // 任意パスのカスタム重みは常に対象外 (未検証のカスタム扱い) で、1バイトも読まない
    // トレードオフ:
    //   管理ディレクトリ内で旧世代と同名かつ同サイズに差し替えられたファイルにも案内が出る
    //   影響は案内の文言だけである
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    if (canonical.isEmpty() || !QFileInfo(canonical).isFile()) {
        return false;
    }
    const QString canonicalModelsDir =
        QFileInfo(ZenzaiModelManager::getModelsDir()).canonicalFilePath();
    const QFileInfo target(canonical);
    if (canonicalModelsDir.isEmpty() || target.absolutePath() != canonicalModelsDir ||
        !target.fileName().endsWith(QStringLiteral(".gguf"))) {
        return false;
    }
    const QString key = target.fileName().chopped(5);
    const qint64 size = target.size();
    for (const ZenzaiModelOption& m : catalog) {
        if (m.isLegacyGen && m.key == key && m.expectedBytes > 0 &&
            m.expectedBytes == size) {
            return true;
        }
    }
    return false;
}

QString ZenzaiModelManager::calculateSHA256(const QString& filePath) {
    return cachedSHA256(filePath);
}

int ZenzaiModelManager::sha256ActualComputeCount() {
    return sha256ComputeCounter();
}

void ZenzaiModelManager::resetSha256ActualComputeCount() {
    sha256ComputeCounter() = 0;
}

bool ZenzaiModelManager::isModelDownloaded(const ZenzaiModelOption& model) {
    QString path = getModelPath(model.key);
    if (!QFile::exists(path)) {
        return false;
    }
    return calculateSHA256(path).compare(model.sha256, Qt::CaseInsensitive) == 0;
}

QSet<QString> ZenzaiModelManager::downloadedModelKeys(
    const QVector<ZenzaiModelOption>& catalog) {
    QSet<QString> downloadedKeys;
    QSet<QString> scannedKeys;
    for (const ZenzaiModelOption& model : catalog) {
        if (scannedKeys.contains(model.key)) {
            continue;
        }
        scannedKeys.insert(model.key);
        if (isModelDownloaded(model)) {
            downloadedKeys.insert(model.key);
        }
    }
    return downloadedKeys;
}

bool ZenzaiModelManager::activateModel(const QString& key) {
    QString target = getModelPath(key);
    if (!QFile::exists(target)) {
        return false;
    }

    QString link = getSymlinkPath();
    QFileInfo info(link);
    // 存在しないリンク先を指す切れたシンボリックリンクも扱うため、isSymLink()で判定する
    if (info.isSymLink()) {
        if (!QFile::remove(link)) {
            return false;
        }
    } else if (info.exists()) {
        // 旧形式やカスタムの通常ファイルを暗黙に置き換えない
        return false;
    }

    QDir().mkpath(getZenzaiDir());
    return QFile::link(target, link);
}

bool ZenzaiModelManager::verifyModelFileIntegrity(const ZenzaiModelOption& model,
                                                  QString* errorMessage) {
    // 作業スレッドから呼ばれるため、GUIスレッド専用のSHA256キャッシュには一切触れない
    const auto fail = [errorMessage](const QString& message) {
        if (errorMessage) {
            *errorMessage = message;
        }
        return false;
    };

    const QByteArray path = QFile::encodeName(getModelPath(model.key));
    // O_NONBLOCK: 書き手のいないFIFOへ差し替えられても open() で停止させず、下の通常ファイル検査で拒否する
    const int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return fail(QStringLiteral("Failed to open model file: %1")
                        .arg(QString::fromLocal8Bit(std::strerror(errno))));
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return fail(QStringLiteral("Model file is not a regular file"));
    }

    const qint64 limit = model.expectedBytes > 0 ? model.expectedBytes
                                                 : kUnknownSizeModelDownloadLimitBytes;
    qint64 bytesRead = 0;
    QString shaHex;
    QString hashError;
    const bool hashed = hashDescriptorContents(fd, limit, &bytesRead, &shaHex, &hashError);
    ::close(fd);
    if (!hashed) {
        return fail(hashError);
    }

    if (validateStreamedModelDownload(bytesRead, model.expectedBytes, shaHex,
                                      model.sha256) != ModelDownloadValidation::Accepted) {
        return fail(QStringLiteral("Model file size or SHA256 does not match the catalog"));
    }
    return true;
}

bool ZenzaiModelManager::deactivateModel() {
    QString link = getSymlinkPath();
    QFileInfo info(link);
    // 存在しないリンク先を指す切れたシンボリックリンクも扱うため、isSymLink()で判定する
    if (info.isSymLink()) {
        return QFile::remove(link);
    }
    // 通常ファイルの場合はカスタムモデルの誤削除を避けるため手を付けない
    // deactivateModelは管理対象シンボリックリンク専用である
    return !info.exists();
}

bool ZenzaiModelManager::deleteModel(const QString& key) {
    QString path = getModelPath(key);
    // 先に切れた管理対象リンクを掃除しておく (対象が既に無い場合の孤立リンクも残さない)
    const bool wasActive = getActiveModelKey() == key;
    if (!QFile::exists(path)) {
        invalidateCachedSHA256(path);
        return false;
    }

    const bool removed = QFile::remove(path);
    if (removed) {
        invalidateCachedSHA256(path);
        // 有効化中のモデルを消した場合は、切れたシンボリックリンクを残さず外す
        // (ファイル削除に失敗したときは有効化状態を保つため、削除成功後に外す)
        if (wasActive) {
            deactivateModel();
        }
    }
    return removed;
}

void ZenzaiModelManager::migrateLegacyModel() {
    migrateLegacyModel(availableZenzaiModels());
}

void ZenzaiModelManager::migrateLegacyModel(
    const QVector<ZenzaiModelOption>& models) {
    QString legacyPath = getSymlinkPath();
    QFileInfo info(legacyPath);
    if (!info.exists() || info.isSymLink()) {
        return;
    }

    // 通常ファイルの場合のみ対象とし、カタログ内の既知モデルと照合する
    QString sha = calculateSHA256(legacyPath);
    if (sha.isEmpty()) return;

    for (const auto& m : models) {
        if (m.sha256.compare(sha, Qt::CaseInsensitive) == 0) {
            // 一致あり
            // models/へ移動してシンボリックリンク化する
            QDir().mkpath(getModelsDir());
            QString newPath = getModelPath(m.key);
            if (QFile::exists(newPath)) {
                // models/側に同名ファイルあり
                // 移動先のSHA256も一致する場合のみ旧ファイルを削除する
                QString existingSha = calculateSHA256(newPath);
                if (existingSha.compare(m.sha256, Qt::CaseInsensitive) == 0) {
                    if (QFile::remove(legacyPath)) {
                        invalidateCachedSHA256(legacyPath);
                        activateModel(m.key);
                    }
                } else {
                    // 移動先の管理対象ファイルが破損・不一致の場合
                    // 旧形式のzenzai.ggufは残したまま何もせず戻る
                    return;
                }
            } else {
                if (QFile::rename(legacyPath, newPath)) {
                    invalidateCachedSHA256(legacyPath);
                    // 移動後の実測statと既知のSHAでキャッシュを更新して、直後の再ハッシュを避ける
                    const QFileInfo movedInfo(newPath);
                    if (movedInfo.exists() && movedInfo.isFile()) {
                        Sha256CacheEntry entry;
                        entry.size = movedInfo.size();
                        entry.lastModified = movedInfo.lastModified();
                        entry.sha256 = sha;
                        sha256Cache().insert(sha256CacheKey(newPath), entry);
                    }
                    activateModel(m.key);
                }
            }
            return;
        }
    }
    // 一致なしの場合は手を付けない
    // (不明なカスタムファイルはGUIでの明示的な確認なく削除・上書きしない方針のため)
}

QString ZenzaiModelManager::getActiveModelKey() {
    QString link = getSymlinkPath();
    QFileInfo info(link);
    // exists()はリンク先を辿るため、切れたリンクを見落とさないようisSymLink()で判定する
    if (!info.isSymLink()) {
        return QString();
    }

    QString target = info.symLinkTarget();
    QFileInfo targetInfo(target);
    if (!targetInfo.exists()) {
        // リンク先が無い切れたリンクは「有効なモデル無し」として扱う
        // 管理対象ディレクトリ内を指すものだけ、安全に掃除する (外部のカスタムパスは触らない)
        if (QDir::cleanPath(targetInfo.absolutePath()) ==
            QDir::cleanPath(getModelsDir())) {
            QFile::remove(link);
        }
        return QString();
    }
    QString filename = targetInfo.fileName();
    if (filename.endsWith(".gguf")) {
        return filename.left(filename.length() - 5);
    }
    return QString();
}

QString ZenzaiModelManager::formatModelLabel(const ZenzaiModelOption& model, bool downloaded) {
    QString radioText = model.displayName;
    if (model.recommended) {
        radioText = QCoreApplication::translate("MainWindow", "Recommended: %1").arg(model.displayName);
    }
    if (downloaded) {
        radioText += QCoreApplication::translate("MainWindow", " (downloaded)");
    }
    return QString("%1 : %2").arg(radioText, model.sizeDisplay);
}
