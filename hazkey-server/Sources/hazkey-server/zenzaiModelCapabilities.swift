import Foundation
import Glibc

/// モデルファイルの名前とGGUFヘッダからZenzaiの機能対応を判定する関数群
///
/// 呼び出し側は、resolvingSymlinksInPath()済みのURLを渡すこと
/// シンボリックリンク越しの実体ファイル名で判定する必要があるため
///
/// - Note: アーキテクチャの読み取りは先頭1MiBだけを対象とし、結果は解決済みパスとサイズと更新時刻でキャッシュする
enum ZenzaiModelCapabilities {
    /// 右側文脈 (カーソルの右側にある文章) を変換器へ渡せるモデルかを判定する
    ///
    /// GGUFの[general.architecture]が[rwkv7]のモデルはtrueとし、それ以外はファイル名の規則で判定する
    ///
    /// ファイル名の判定は、lastPathComponentを小文字化して、".gguf"を除いた語に対して行う
    /// - nilは、false
    /// - jinenを含むモデルは、false
    /// - "zenz-v<major>.<minor>"に一致して "(major, minor) >= (3, 2)"の場合はtrue、未満はfalse
    ///   (zenz-v3のようにminorが無い場合は、0とみなす)
    /// - いずれの名前規則にも当てはまらない場合は、true
    ///   (名前から判別できないモデルは設定に従う)
    /// - Note: 判別不能なモデルを許容するのは、右文脈がプロンプトの補助情報であり、候補との対応を変えない
    ///   アラインメント区切り (U+EE08) は全文プロンプトとカーソルまでの候補の対応を壊し得るため、別の厳格判定を使用する
    static func supportsRightContext(modelURL: URL?) -> Bool {
        guard let modelURL else {
            return false
        }
        if Self.isRecurrentArchitecture(modelURL: modelURL) {
            return true
        }
        if modelURL.lastPathComponent.lowercased().contains("jinen") {
            return false
        }
        guard let version = Self.zenzVersion(from: modelURL) else {
            return true
        }
        return version >= (3, 2)
    }

    /// U+EE08アラインメント区切りを理解するモデルかを厳格に判定する
    ///
    /// GGUFの[general.architecture]が[rwkv7]のモデルは対応とする
    ///
    /// 名前で判別できないモデルは非対応とする
    /// (対応しないモデルへ全文を渡すと、プロンプトとカーソルまでの候補の対応が壊れるため)
    static func supportsAlignmentSeparator(modelURL: URL?) -> Bool {
        guard let modelURL else {
            return false
        }
        if Self.isRecurrentArchitecture(modelURL: modelURL) {
            return true
        }
        guard !modelURL.lastPathComponent.lowercased().contains("jinen"),
            let version = Self.zenzVersion(from: modelURL)
        else {
            return false
        }
        return version >= (3, 2)
    }

    /// GGUFファイルの[general.architecture]を読む
    ///
    /// シンボリックリンクを解決した通常ファイルの先頭最大1MiBだけを読み、GGUF v2 / v3のメタデータKVを最大64件走査する
    ///
    /// 壊れたヘッダ、切り詰められたファイル、長すぎる長さ、想定外の型の場合はnilを返す
    ///
    /// - Parameter modelURL: 読み取るモデルファイルのパス
    /// - Returns: [general.architecture]の値 (UTF-8)、見つからない場合や読めない場合はnil
    /// - Note: 結果は解決済みパスとサイズと更新時刻をキーにキャッシュする
    static func ggufArchitecture(modelURL: URL) -> String? {
        let resolvedURL = modelURL.resolvingSymlinksInPath()
        let fd = open(resolvedURL.path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)
        guard fd >= 0 else {
            return nil
        }
        defer { close(fd) }
        var info = stat()
        // FIFO等の非正規ファイルを開いても読み取りでブロックしないよう、通常ファイルだけを対象にする
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG else {
            return nil
        }
        let key = GGUFArchitectureCacheKey(
            path: resolvedURL.path,
            size: Int64(info.st_size),
            modifiedSeconds: Int64(info.st_mtim.tv_sec),
            modifiedNanoseconds: Int64(info.st_mtim.tv_nsec))
        if let cached = Self.architectureCache.lookup(key) {
            switch cached {
            case .found(let architecture):
                return architecture
            case .unknown:
                return nil
            }
        }
        let architecture = Self.readPrefix(fd: fd, limit: Self.maxArchitectureReadBytes)
            .flatMap { GGUFParser.architecture(from: $0) }
        Self.architectureCache.store(
            architecture.map { GGUFArchitectureCacheEntry.found($0) } ?? .unknown, for: key)
        return architecture
    }

    /// 再帰型 (RWKV-7、Nagamochi) のモデルかをGGUFヘッダから判定する
    ///
    /// - Parameter modelURL: 判定するモデルのパス
    /// - Returns: [general.architecture]が[rwkv7]ならtrue、読めない場合とそれ以外はfalse
    private static func isRecurrentArchitecture(modelURL: URL) -> Bool {
        Self.ggufArchitecture(modelURL: modelURL)?.lowercased() == "rwkv7"
    }

    /// ファイル名からzenzのバージョンを取り出す
    ///
    /// - Parameter modelURL: 判定するモデルのパス
    /// - Returns: 名前から読めた(major, minor)、読めない場合はnil
    private static func zenzVersion(from modelURL: URL?) -> (major: Int, minor: Int)? {
        guard let modelURL else {
            return nil
        }
        var name = modelURL.lastPathComponent.lowercased()
        if name.hasSuffix(".gguf") {
            name.removeLast(".gguf".count)
        }
        guard let match = name.firstMatch(of: /zenz-v(\d+)(?:\.(\d+))?/) else {
            return nil
        }
        let major = Int(match.1) ?? 0
        let minor = match.2.flatMap { Int($0) } ?? 0
        return (major, minor)
    }

    // MARK: - ファイル読み取り

    /// アーキテクチャの判定に読む先頭バイト数の上限
    private static let maxArchitectureReadBytes = 1 << 20

    /// ファイル先頭から上限バイト数までを読む
    ///
    /// - Parameters:
    ///   - fd: 読み取り済みのファイルディスクリプタ
    ///   - limit: 読み取る上限バイト数
    /// - Returns: 読めたバイト列、読み取りに失敗した場合はnil
    private static func readPrefix(fd: Int32, limit: Int) -> [UInt8]? {
        var bytes: [UInt8] = []
        bytes.reserveCapacity(Swift.min(limit, 64 * 1024))
        var chunk = [UInt8](repeating: 0, count: 64 * 1024)
        while bytes.count < limit {
            let wanted = Swift.min(chunk.count, limit - bytes.count)
            let readCount = chunk.withUnsafeMutableBytes { buffer in
                read(fd, buffer.baseAddress, wanted)
            }
            if readCount < 0 {
                if errno == EINTR {
                    continue
                }
                return nil
            }
            if readCount == 0 {
                break
            }
            bytes.append(contentsOf: chunk[0..<readCount])
        }
        return bytes
    }

    // MARK: - キャッシュ

    /// 解析結果のキャッシュキー
    private struct GGUFArchitectureCacheKey: Hashable {
        /// シンボリックリンクを解決したパス
        let path: String
        /// ファイルサイズ (バイト)
        let size: Int64
        /// 更新時刻の秒
        let modifiedSeconds: Int64
        /// 更新時刻のナノ秒
        let modifiedNanoseconds: Int64
    }

    /// キャッシュされた解析結果
    private enum GGUFArchitectureCacheEntry {
        /// [general.architecture]が見つかった
        case found(String)
        /// 見つからないか解析できなかった
        case unknown
    }

    /// 解析結果をスレッド安全に保持するキャッシュ
    private final class GGUFArchitectureCache: @unchecked Sendable {
        /// 保持する上限件数 (超過時は全消去する)
        private static let maxEntries = 32
        /// キャッシュを守るロック
        private let lock = NSLock()
        /// キーごとの解析結果
        private var entries: [GGUFArchitectureCacheKey: GGUFArchitectureCacheEntry] = [:]

        /// キーの解析結果を取り出す
        ///
        /// - Parameter key: キャッシュキー
        /// - Returns: 保持済みの解析結果、未保持の場合はnil
        func lookup(_ key: GGUFArchitectureCacheKey) -> GGUFArchitectureCacheEntry? {
            lock.lock()
            defer { lock.unlock() }
            return entries[key]
        }

        /// キーの解析結果を保持する
        ///
        /// - Parameters:
        ///   - entry: 保持する解析結果
        ///   - key: キャッシュキー
        func store(_ entry: GGUFArchitectureCacheEntry, for key: GGUFArchitectureCacheKey) {
            lock.lock()
            defer { lock.unlock() }
            if entries[key] == nil, entries.count >= Self.maxEntries {
                entries.removeAll(keepingCapacity: true)
            }
            entries[key] = entry
        }
    }

    /// プロセス共有の解析キャッシュ
    private static let architectureCache = GGUFArchitectureCache()

    // MARK: - GGUFヘッダの解析

    /// GGUF v2 / v3のメタデータKVから[general.architecture]を取り出すパーサ
    private struct GGUFParser {
        /// GGUFのマジック ("GGUF")
        static let magic: UInt32 = 0x4655_4747
        /// 走査するメタデータKVの上限件数
        static let maxKVEntries: UInt64 = 64
        /// キー名の長さ上限 (バイト)
        static let maxKeyBytes: UInt64 = 256
        /// [general.architecture]の値の長さ上限 (バイト)
        static let maxArchitectureBytes: UInt64 = 256
        /// 配列の入れ子の深さ上限
        static let maxArrayDepth = 4

        /// GGUFの値型
        private enum ValueType: UInt32 {
            /// 符号なし8ビット整数
            case uint8 = 0
            /// 符号付き8ビット整数
            case int8 = 1
            /// 符号なし16ビット整数
            case uint16 = 2
            /// 符号付き16ビット整数
            case int16 = 3
            /// 符号なし32ビット整数
            case uint32 = 4
            /// 符号付き32ビット整数
            case int32 = 5
            /// 32ビット浮動小数
            case float32 = 6
            /// 真偽値
            case bool = 7
            /// UTF-8文字列
            case string = 8
            /// 配列
            case array = 9
            /// 符号なし64ビット整数
            case uint64 = 10
            /// 符号付き64ビット整数
            case int64 = 11
            /// 64ビット浮動小数
            case float64 = 12
        }

        /// 解析対象のバイト列
        private let bytes: [UInt8]
        /// 次に読む位置
        private var offset = 0

        /// バイト列を保持してパーサを作る
        ///
        /// - Parameter bytes: 解析対象のバイト列
        init(bytes: [UInt8]) {
            self.bytes = bytes
        }

        /// バイト列から[general.architecture]を取り出す
        ///
        /// - Parameter bytes: GGUFファイルの先頭バイト列
        /// - Returns: [general.architecture]の値、見つからないか解析できない場合はnil
        static func architecture(from bytes: [UInt8]) -> String? {
            var parser = GGUFParser(bytes: bytes)
            return parser.readArchitecture()
        }

        /// ヘッダとKVを順に読んで[general.architecture]を探す
        ///
        /// - Returns: 見つかったアーキテクチャ名、見つからないか解析できない場合はnil
        private mutating func readArchitecture() -> String? {
            guard readUInt32() == Self.magic else {
                return nil
            }
            guard let version = readUInt32(), version == 2 || version == 3 else {
                return nil
            }
            // tensor_countは使わないが、KVの位置を決めるために読み飛ばす
            guard readUInt64() != nil, let kvCount = readUInt64() else {
                return nil
            }
            for _ in 0..<Int(Swift.min(kvCount, Self.maxKVEntries)) {
                guard let keyLength = readUInt64(), keyLength <= Self.maxKeyBytes,
                    let key = readString(byteCount: Int(keyLength)),
                    let rawType = readUInt32(),
                    let type = ValueType(rawValue: rawType)
                else {
                    return nil
                }
                if key == "general.architecture" {
                    guard type == .string,
                        let valueLength = readUInt64(), valueLength <= Self.maxArchitectureBytes,
                        let value = readString(byteCount: Int(valueLength))
                    else {
                        return nil
                    }
                    return value
                }
                guard skipValue(type: type, depth: 1) else {
                    return nil
                }
            }
            return nil
        }

        /// 値を読み飛ばす
        ///
        /// 長さはバッファの残量で上限を確認し、配列の入れ子は[maxArrayDepth]までに制限する
        ///
        /// - Parameters:
        ///   - type: 読み飛ばす値の型
        ///   - depth: 配列の入れ子の深さ (最外周を1とする)
        /// - Returns: 読み飛ばせた場合はtrue、切り詰めや不正な値の場合はfalse
        private mutating func skipValue(type: ValueType, depth: Int) -> Bool {
            if let size = Self.fixedSize(of: type) {
                return advance(size)
            }
            switch type {
            case .string:
                guard let length = readUInt64(), length <= UInt64(bytes.count - offset) else {
                    return false
                }
                return advance(Int(length))
            case .array:
                guard depth <= Self.maxArrayDepth,
                    let rawElementType = readUInt32(),
                    let elementType = ValueType(rawValue: rawElementType),
                    let count = readUInt64(),
                    count <= UInt64((bytes.count - offset) / (Self.fixedSize(of: elementType) ?? 1))
                else {
                    return false
                }
                for _ in 0..<Int(count) {
                    guard skipValue(type: elementType, depth: depth + 1) else {
                        return false
                    }
                }
                return true
            default:
                // 固定長型は先頭のfixedSize(of:)で処理済み
                return false
            }
        }

        /// 固定長の値型のバイト幅を返す
        ///
        /// 配列の要素数を、残量を要素幅で割った値までに制限するために使う
        ///
        /// - Parameter type: 値型
        /// - Returns: 固定長型ならバイト幅、文字列と配列はnil
        private static func fixedSize(of type: ValueType) -> Int? {
            switch type {
            case .uint8, .int8, .bool:
                return 1
            case .uint16, .int16:
                return 2
            case .uint32, .int32, .float32:
                return 4
            case .uint64, .int64, .float64:
                return 8
            case .string, .array:
                return nil
            }
        }

        /// 位置を指定バイト数だけ進める
        ///
        /// - Parameter count: 進めるバイト数
        /// - Returns: 残量が足りた場合はtrue
        private mutating func advance(_ count: Int) -> Bool {
            guard count >= 0, count <= bytes.count - offset else {
                return false
            }
            offset += count
            return true
        }

        /// 指定バイト数のUTF-8文字列を読む
        ///
        /// - Parameter byteCount: 文字列のバイト長
        /// - Returns: 読めた文字列、残量不足や不正なUTF-8の場合はnil
        private mutating func readString(byteCount: Int) -> String? {
            guard byteCount >= 0, byteCount <= bytes.count - offset else {
                return nil
            }
            let start = offset
            offset += byteCount
            return String(bytes: bytes[start..<offset], encoding: .utf8)
        }

        /// 8ビットを読む
        ///
        /// - Returns: 読めた値、残量不足の場合はnil
        private mutating func readUInt8() -> UInt8? {
            guard offset < bytes.count else {
                return nil
            }
            defer { offset += 1 }
            return bytes[offset]
        }

        /// リトルエンディアンの32ビットを読む
        ///
        /// - Returns: 読めた値、残量不足の場合はnil
        private mutating func readUInt32() -> UInt32? {
            guard let b0 = readUInt8(), let b1 = readUInt8(),
                let b2 = readUInt8(), let b3 = readUInt8()
            else {
                return nil
            }
            return UInt32(b0) | UInt32(b1) << 8 | UInt32(b2) << 16 | UInt32(b3) << 24
        }

        /// リトルエンディアンの64ビットを読む
        ///
        /// - Returns: 読めた値、残量不足の場合はnil
        private mutating func readUInt64() -> UInt64? {
            guard let low = readUInt32(), let high = readUInt32() else {
                return nil
            }
            return UInt64(low) | UInt64(high) << 32
        }
    }
}
