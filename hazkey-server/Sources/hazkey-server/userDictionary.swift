import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftUtils

/// ユーザ定義の単語エントリ ([reading]から[word]への対応)
///
/// [reading]と[word]とコメントと[pos]と[exactMatch]を持つ
struct UserDictionaryEntry {
    /// 照合に使うひらがな読み
    let reading: String
    /// 表記
    let word: String
    /// 備考
    let comment: String
    /// 品詞トークン
    let pos: String
    /// 完全一致の語であるか
    ///
    /// trueの語は変換エンジンへ注入せず、読み全体が一致したときだけ候補の先頭へ差し込む
    let exactMatch: Bool

    /// エントリを生成する
    ///
    /// - Parameters:
    ///   - reading: 照合に使うひらがな読み
    ///   - word: 表記
    ///   - comment: 備考
    ///   - pos: 品詞トークンであり既定値は[noun]
    ///   - exactMatch: 完全一致の語であるか、既定値はfalse
    init(
        reading: String, word: String, comment: String, pos: String = "noun",
        exactMatch: Bool = false
    ) {
        self.reading = reading
        self.word = word
        self.comment = comment
        self.pos = pos
        self.exactMatch = exactMatch
    }

    /// 変換エンジン用のDicdataElementを1件組み立てる
    ///
    /// [pos]が[verb]の場合はVerbConjugator.detectBaseCidでCIDを決める
    ///
    /// 検出できない場合は、772へフォールバックする
    ///
    /// [verb]以外はcid(for:)でCIDを決める
    ///
    /// MIDはMIDData一般とし値は-5とする
    ///
    /// - Returns: 組み立てた単一要素
    func toDicdataElement() -> DicdataElement {
        let cid: Int
        if pos == "verb" {
            cid = VerbConjugator.detectBaseCid(hiraganaReading: reading) ?? 772
        } else {
            cid = Self.cid(for: pos)
        }
        return DicdataElement(
            word: word,
            ruby: reading.toKatakana(),
            cid: cid,
            mid: MIDData.一般.mid,
            value: -5
        )
    }

    /// エントリを1件以上のDicdataElementへ展開する
    ///
    /// [verb]エントリはVerbConjugator.dicdataElementsで全活用形を生成する
    ///
    /// それ以外の品詞は単一要素を生成する
    ///
    /// - Returns: 展開した要素列
    func expandedDicdataElements() -> [DicdataElement] {
        if pos == "verb" {
            return VerbConjugator.dicdataElements(word: word, hiraganaReading: reading)
        }
        return [toDicdataElement()]
    }

    // 動詞の品詞はVerbConjugator (末尾検出と活用展開) で別途処理する
    /// [pos]トークンをCIDへ変換する
    ///
    /// [noun]は固有名詞へ変換する
    ///
    /// [person]は人名一般へ変換する
    ///
    /// [place]は地名一般へ変換する
    ///
    /// 未知のトークンは警告を出して[noun]として扱う
    ///
    /// - Parameter pos: 品詞トークン
    /// - Returns: 対応するCID
    private static func cid(for pos: String) -> Int {
        switch pos {
        case "noun":
            return CIDData.固有名詞.cid
        case "person":
            return CIDData.人名一般.cid
        case "place":
            return CIDData.地名一般.cid
        default:
            hazkeyLog("[hazkey] Unknown user dictionary POS token '\(pos)', defaulting to noun")
            return CIDData.固有名詞.cid
        }
    }
}

/// ユーザ辞書TSVファイルを読み込み保持する
///
/// ファイル形式はTSV(UTF-8)とする
///
/// 形式は、[reading]TAB[word][TAB comment][TAB pos][TAB match]とする
///
/// [match]が[exact]の語は完全一致の語として扱う
///
/// [#]で始まる行と空行は無視する
///
/// [reading]はUnicodeの正規化形式C (NFC) へ揃える
class UserDictionary {
    /// 保持中のエントリ一覧
    private(set) var entries: [UserDictionaryEntry] = [] {
        didSet { revision += 1 }
    }
    /// エントリ一覧を差し替えた回数 (一覧から作る索引の作り直しの判定に使用する)
    private(set) var revision = 0
    /// 完全一致の語の索引
    ///
    /// キーはカタカナへ変換した読みとし、値は表記をファイル順で重複なく並べる
    private var exactMatchIndex: [String: [String]] = [:]
    /// 英小文字に直した読みから、完全一致の語の表記列への索引 (ローマ字の打鍵列との照合に使用する)
    private var exactMatchSpellingIndex: [String: [String]] = [:]
    /// 前回読込時の更新時刻
    private var lastModified: Date? = nil
    /// 前回読込時のリンク先の識別子 (デバイス・inode・サイズ)
    ///
    /// 更新時刻の粒度は粗いため、リンクの付け替えや同時刻の書き換えも検出できるように併せて比較する
    private var lastFileIdentity: [UInt64] = []
    /// 前回読込時のファイルパス
    private var lastLoadedPath: String = ""
    /// 直近にファイルを確認した単調時刻 (ナノ秒)
    ///
    /// 未確認の場合はnilとする
    ///
    /// 実時刻(Date)は時計変更の影響を受けるため使わない
    private var lastCheckUptime: UInt64? = nil

    /// ファイル再確認の最短間隔 (秒)
    ///
    /// 打鍵ごとにstatしないための間引きとする
    static let reloadThrottleInterval: TimeInterval = 1.0

    /// 大規模なTSV (数十万語程度) にも余裕を持たせる読込み上限 (16 MiB未満)
    static let fileSizeLimit = 16 * 1024 * 1024

    /// 最短間隔のナノ秒換算値
    ///
    /// 比較のたびに変換しないため保持する
    private static let reloadThrottleIntervalNanoseconds: UInt64 =
        UInt64(reloadThrottleInterval * 1_000_000_000)

    /// 既定パスを返す
    ///
    /// [$XDG_CONFIG_HOME]/hazkey-community/[user_dictionary.tsv]を指す
    ///
    /// - Returns: 既定パスのURL
    static func defaultPath() -> URL {
        return HazkeyServerConfig.getConfigDirectory()
            .appendingPathComponent("user_dictionary.tsv", isDirectory: false)
    }

    /// TSVの1行をエントリへ変換する
    ///
    /// 形式は、[reading]TAB[word][TAB comment][TAB pos][TAB match]とする
    ///
    /// コメント行と空行と不正な行はnilを返す
    ///
    /// [reading]はUnicodeの正規化形式C (NFC) へ揃える
    ///
    /// [pos]が空の場合は警告なしで[noun]として扱い、未知のトークンは警告を出して[noun]として扱う
    ///
    /// [match]は空白を除いて小文字へ揃え、[exact]のとき完全一致の語とする
    ///
    /// 空の[match]は警告なしで通常の語とし、未知のトークンは警告を出して通常の語とする
    ///
    /// 6列目以降は無視する
    ///
    /// - Parameter line: 変換対象の1行
    /// - Returns: 変換したエントリ、対象外の行ではnil
    static func parseLine(_ line: String) -> UserDictionaryEntry? {
        if line.isEmpty || line.hasPrefix("#") { return nil }
        let cols = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
        guard cols.count >= 2 else { return nil }
        let reading = cols[0].trimmingCharacters(in: .whitespaces)
            .precomposedStringWithCanonicalMapping
        let word = cols[1]
        let comment = cols.count >= 3 ? cols[2] : ""
        let rawPos = cols.count >= 4 ? cols[3].trimmingCharacters(in: .whitespaces).lowercased() : "noun"
        let knownPosTokens: Set<String> = ["noun", "person", "place", "verb"]
        let pos: String
        if rawPos.isEmpty {
            pos = "noun"
        } else if knownPosTokens.contains(rawPos) {
            pos = rawPos
        } else {
            hazkeyLog("[hazkey] Unknown user dictionary POS token '\(rawPos)', defaulting to noun")
            pos = "noun"
        }
        let rawMatch = cols.count >= 5 ? cols[4].trimmingCharacters(in: .whitespaces).lowercased() : ""
        let exactMatch: Bool
        if rawMatch.isEmpty {
            exactMatch = false
        } else if rawMatch == "exact" {
            exactMatch = true
        } else {
            hazkeyLog("[hazkey] Unknown user dictionary match token '\(rawMatch)', defaulting to normal")
            exactMatch = false
        }
        if reading.isEmpty || word.isEmpty { return nil }
        return UserDictionaryEntry(
            reading: reading, word: word, comment: comment, pos: pos, exactMatch: exactMatch)
    }

    /// 1つの読みに対応させる完全一致の語の上限件数
    ///
    /// 同じ読みへ大量に登録しても、候補の応答が上限を超えて通常の候補まで失われないようにする
    static let maxExactMatchWordsPerReading = 16

    /// 1つの読みに対応させる完全一致の語の表記の合計バイト数 (UTF-8) の上限
    static let maxExactMatchBytesPerReading = 64 * 1024

    /// エントリ列から完全一致の語の索引を組み立てる
    ///
    /// 読みごとにファイル順で重複を除き、上限の件数とバイト数を超える語は読み飛ばす
    ///
    /// - Parameters:
    ///   - entries: 対象のエントリ列
    ///   - key: 読みを索引のキーに直す処理 (既定はカタカナ)
    /// - Returns: 索引のキーから表記列への索引
    static func buildExactMatchIndex(
        _ entries: [UserDictionaryEntry], key: (String) -> String = { $0.toKatakana() }
    ) -> [String: [String]] {
        var index: [String: [String]] = [:]
        var seen: Set<[String]> = []
        var usedBytes: [String: Int] = [:]
        var skippedCount = 0
        for entry in entries where entry.exactMatch {
            let key = key(entry.reading)
            guard !seen.contains([key, entry.word]) else { continue }
            let bytes = entry.word.utf8.count
            guard (index[key]?.count ?? 0) < maxExactMatchWordsPerReading,
                usedBytes[key, default: 0] + bytes <= maxExactMatchBytesPerReading
            else {
                skippedCount += 1
                continue
            }
            seen.insert([key, entry.word])
            usedBytes[key, default: 0] += bytes
            index[key, default: []].append(entry.word)
        }
        if skippedCount > 0 {
            hazkeyLog("[hazkey] Skipped \(skippedCount) exact-match user dictionary entries over the per-reading limit")
        }
        return index
    }

    /// 更新時刻変化や未読込時にファイルを読み込み直す
    ///
    /// forceがfalseの場合は前回確認から最短間隔未満ならstatも再読込も行わずfalseを返す
    ///
    /// 初回は未確認のため必ず確認する
    ///
    /// forceがtrueの場合は間引きせず必ず確認する
    ///
    /// - Parameter force: 間引きを迂回して必ず確認する場合はtrue
    /// - Returns: 読み込み直した場合やファイルが空や不在になった場合はtrue
    /// - Note: 設定適用時の強制再読込で使う
    @discardableResult
    func reloadIfNeeded(force: Bool = false) -> Bool {
        if !force, let lastCheck = lastCheckUptime {
            let elapsed = DispatchTime.now().uptimeNanoseconds - lastCheck
            if elapsed < Self.reloadThrottleIntervalNanoseconds {
                return false
            }
        }
        lastCheckUptime = DispatchTime.now().uptimeNanoseconds
        let url = Self.defaultPath()
        var info = stat()
        // リンク先の種類・サイズ・更新日時で判定する (GUIのQSaveFileはリンクを保ったままリンク先を書き換える)
        let statResult = stat(url.path, &info)
        if statResult != 0, errno == ENOENT {
            let stateChanged = !entries.isEmpty || lastModified != nil || lastLoadedPath != url.path
            if !entries.isEmpty || lastModified != nil {
                entries = []
                exactMatchIndex = [:]
                exactMatchSpellingIndex = [:]
                lastModified = nil
            }
            lastLoadedPath = url.path
            return stateChanged
        }
        do {
            guard statResult == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
            guard (info.st_mode & S_IFMT) == S_IFREG else { throw POSIXError(.EINVAL) }
            guard info.st_size >= 0, info.st_size < Self.fileSizeLimit else { throw POSIXError(.EFBIG) }
            let mtime: Date? = Date(
                timeIntervalSince1970: TimeInterval(info.st_mtim.tv_sec)
                    + TimeInterval(info.st_mtim.tv_nsec) / 1_000_000_000)
            let identity = [UInt64(info.st_dev), UInt64(info.st_ino), UInt64(info.st_size)]
            if lastLoadedPath == url.path, let last = lastModified, let cur = mtime, last == cur,
                lastFileIdentity == identity
            {
                return false
            }
            let data = try readValidatedFileData(at: url, limit: Self.fileSizeLimit, followFinalSymlink: true)
            guard let content = String(data: data, encoding: .utf8) else { throw POSIXError(.EILSEQ) }
            var newEntries: [UserDictionaryEntry] = []
            for rawLine in content.split(whereSeparator: { $0 == "\n" || $0 == "\r" }) {
                if let entry = Self.parseLine(String(rawLine)) {
                    newEntries.append(entry)
                }
            }
            entries = newEntries
            exactMatchIndex = Self.buildExactMatchIndex(newEntries)
            exactMatchSpellingIndex = Self.buildExactMatchIndex(newEntries.filter { $0.reading.allSatisfy(\.isASCII) }) {
                $0.lowercased()
            }
            lastModified = mtime
            lastFileIdentity = identity
            lastLoadedPath = url.path
            hazkeyLog("[hazkey] Loaded \(entries.count) user dictionary entries from \(url.path)")
            return true
        } catch {
            hazkeyLog("[hazkey] Failed to load user dictionary: \(error.localizedDescription)")
            return false
        }
    }

    /// [reading]が[hiragana]と完全一致するエントリを返す
    ///
    /// - Parameter hiragana: 照合するひらがな読み
    /// - Returns: 完全一致したエントリ列
    func exactMatches(hiragana: String) -> [UserDictionaryEntry] {
        if hiragana.isEmpty { return [] }
        return entries.filter { $0.reading == hiragana }
    }

    /// 読みが[reading]と完全一致する完全一致の語を返す
    ///
    /// ひらがなとカタカナの違いは区別しない
    ///
    /// - Parameter reading: 照合する読み
    /// - Returns: 表記をファイル順で重複なく並べた配列、該当が無ければ空
    func exactMatchWords(reading: String) -> [String] {
        if reading.isEmpty { return [] }
        return exactMatchIndex[reading.toKatakana()] ?? []
    }

    /// 読みがローマ字の打鍵列と完全一致する完全一致の語を返す
    ///
    /// - Parameter spelling: 照合する打鍵列 (英小文字、読みの大文字と小文字は区別しない)
    /// - Returns: 表記をファイル順で重複なく並べた配列、該当が無ければ空
    func exactMatchWords(spelling: String) -> [String] { exactMatchSpellingIndex[spelling] ?? [] }

    /// 完全一致でないエントリを展開して変換エンジン用の要素列を作る
    ///
    /// - Returns: 変換器へ注入する要素列
    func toDicdataElements() -> [DicdataElement] {
        return entries.filter { !$0.exactMatch }.flatMap { $0.expandedDicdataElements() }
    }

    /// エントリ件数(診断用)
    var count: Int { entries.count }
}
