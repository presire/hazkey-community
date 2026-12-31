import Foundation
import KanaKanjiConverterModule

/// ローマ字のまま打った綴りから英字の名前を引く辞書
///
/// 綴りはトライ木で保持し、同じ位置から始まる名前を長い順に返す
struct RomanNameDictionary {
    /// 名前を変換する位置
    enum Placement: String {
        /// どこでも変換する
        case first
        /// 直後が母音か[y]の場合は、日本語の読みの途中と重なるため文脈で選ぶ
        case tail
        /// 単独で打った場合は変換し、文中では日本語の文と重なるため文脈で選ぶ
        case whole
        /// 日本語の語と同じ綴りのため、単独で打った場合は2番目の候補とし、文中では文脈で選ぶ
        case second
        /// 変換しない語 (短い名前を含む英単語等)
        case skip
    }

    /// 1件の名前
    struct Entry: Equatable {
        /// 英小文字と数字とハイフンの綴り
        let spelling: String
        /// 表記 (ASCIIの印字可能文字)
        var surface: String
        /// 変換する位置
        let placement: Placement
        /// 一覧に手掛かりの語の列があるかどうか (語が空の場合を含む)
        var hasCueColumns = false
        /// 前後にある場合に名前を選ぶ語 (正規化済み)
        var nameCues: [String] = []
        /// 前後にある場合に日本語を選ぶ語 (正規化済み)
        ///
        /// [^]で始まる語は名前の直後のみ、[$]で終わる語は名前の直前のみと照合する
        var japaneseCues: [String] = []
        /// 前後に手掛かりが無い場合に日本語を選ぶかどうか (一覧の日本語を選ぶ語に[*]がある綴り)
        var defaultsToJapanese = false

        /// 綴りと表記を検査して名前を作る
        ///
        /// - Returns: 綴りが2〜64文字の英小文字と数字とハイフン (英字を1文字以上含み、両端はハイフン以外) でない場合や、表記が1〜64文字のASCIIの印字可能文字でない場合はnil
        init?(spelling: String, surface: String, placement: Placement) {
            guard (2...RomanNameDictionary.maxNameLength).contains(spelling.utf8.count),
                spelling.utf8.allSatisfy(RomanNameDictionary.isKey), !spelling.hasPrefix("-"), !spelling.hasSuffix("-"),
                spelling.utf8.contains(where: RomanNameDictionary.isLetter),
                (1...RomanNameDictionary.maxNameLength).contains(surface.utf8.count),
                surface.utf8.allSatisfy({ (0x20...0x7E).contains($0) })
            else { return nil }
            self.spelling = spelling
            self.surface = surface
            self.placement = placement
        }

        /// 前後の文にある手掛かり
        enum Cue { case none, japanese, nameInComposition, nameInContext }

        /// 名前の直後にある場合に日本語 (人の名前) を選ぶ敬称
        private static let honorifics = [
            "さん", "ちゃん", "くん", "さま", "せんせい", "かちょう", "ぶちょう", "しゃちょう", "せんぱい", "し、", "し。",
        ]
        /// 名前の直後にある場合に、名前がそこで終わるとみなす助詞と記号
        static let particles = [
            "は", "が", "を", "に", "で", "の", "と", "も", "へ", "や", "か", "から", "まで", "より", "って", "という", "など", "だけ",
            "しか", "だ", "せい", "、", "。", ",", ".", "!", "?", "！", "？", " ",
        ]

        /// 前後の文にある手掛かりを返す
        ///
        /// 日本語を選ぶ語を優先する。名前を選ぶ語は、入力中の文を確定済みの文より優先する。
        /// 手掛かりが無い場合は、`defaultsToJapanese`の綴りのみ日本語を選ぶ
        ///
        /// - Parameters:
        ///   - context: 確定済みの前の文
        ///   - before: 入力中の文の、名前より前の読み
        ///   - after: 入力中の文の、名前より後ろの読み
        func cue(context: String, before: String, after: String) -> Cue {
            guard hasCueColumns else { return .none }
            let (context, before, after) = (
                Self.normalizedCue(context), Self.normalizedCue(before), Self.normalizedCue(after)
            )
            if Self.honorifics.contains(where: after.hasPrefix) { return .japanese }
            let preceding = context + before
            let choosesJapanese = japaneseCues.contains { cue in
                if cue.hasPrefix("^") { return after.hasPrefix(cue.dropFirst()) }
                if cue.hasSuffix("$") { return preceding.hasSuffix(cue.dropLast()) }
                return [context, before, after].contains { $0.contains(cue) }
            }
            if choosesJapanese { return .japanese }
            let fallback: Cue = defaultsToJapanese ? .japanese : .none
            // 直後が助詞・文末・名前を選ぶ語のどれでもない場合は、綴りが語の途中にあるとみなす
            guard after.isEmpty || (Self.particles + nameCues).contains(where: after.hasPrefix) else { return fallback }
            if nameCues.contains(where: { before.contains($0) || after.contains($0) }) { return .nameInComposition }
            return nameCues.contains(where: context.contains) ? .nameInContext : fallback
        }

        /// カタカナをひらがなに、英字を小文字に直す
        static func normalizedCue(_ text: String) -> String {
            var scalars = String.UnicodeScalarView()
            for scalar in text.lowercased().unicodeScalars {
                scalars.append((0x30A1...0x30F6).contains(scalar.value) ? Unicode.Scalar(scalar.value - 0x60)! : scalar)
            }
            return String(scalars)
        }
    }

    private struct Node {
        var children: [UInt8: Int] = [:]
        var entry: Entry?
    }

    /// 綴りと表記の長さの上限 (変換要求が巨大になることを防ぐ)
    static let maxNameLength = 64
    /// 一覧の読み込み上限 (1MiB)
    static let maxFileSize = 1024 * 1024

    private var nodes = [Node()]
    /// 登録した名前の数
    private(set) var count = 0

    /// 名前の列から辞書を作る (同じ綴りでは先の名前を優先する)
    init(_ entries: [Entry] = []) {
        for entry in entries { insert(entry) }
    }

    /// 一覧 (names.tsv) を読み込む
    ///
    /// 各行は「綴り<TAB>表記<TAB>位置」の3列か、名前を選ぶ語と日本語を選ぶ語 (それぞれカンマ区切り) を加えた5列で、[#]で始まる行と空行は無視する
    ///
    /// 不正な行は読み飛ばし、最初の1件のみをログに出す
    ///
    /// - Parameter tsvURL: 一覧のパス
    /// - Returns: 有効な行が1つ以上ある場合は辞書、読み込めない場合はnil
    init?(tsvURL: URL) {
        let text: String
        do {
            let data = try readValidatedFileData(at: tsvURL, limit: Self.maxFileSize + 1, followFinalSymlink: true)
            guard let decoded = String(data: data, encoding: .utf8) else { throw POSIXError(.EILSEQ) }
            text = decoded
        } catch {
            hazkeyLog("[hazkey] Failed to read roman name dictionary \(tsvURL.path): \(error)")
            return nil
        }
        var entries: [Entry] = []
        var reportedInvalidRow = false
        for (offset, line) in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline).enumerated()
        where !line.isEmpty && !line.hasPrefix("#") {
            let columns = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            if columns.count == 3 || columns.count == 5, let placement = Placement(rawValue: columns[2]),
                var entry = Entry(spelling: columns[0], surface: columns[1], placement: placement)
            {
                if columns.count == 5 {
                    let cues = columns[3...].map { $0.split(separator: ",").map { Entry.normalizedCue(String($0)) } }
                    entry.hasCueColumns = true
                    entry.nameCues = cues[0]
                    entry.japaneseCues = cues[1].filter { $0 != "*" }
                    entry.defaultsToJapanese = cues[1].contains("*")
                }
                entries.append(entry)
            } else if !reportedInvalidRow {
                reportedInvalidRow = true
                hazkeyLog("[hazkey] Skipped invalid roman name row \(offset + 1) in \(tsvURL.path)")
            }
        }
        self.init(entries)
        guard count > 0 else {
            hazkeyLog("[hazkey] Roman name dictionary has no usable rows: \(tsvURL.path)")
            return nil
        }
    }

    /// 利用者の名前を加えた辞書を返す
    ///
    /// 同じ綴りでは利用者の表記を優先し、一覧で文中でも変換する綴りは一覧の位置と手掛かりの語を保つ
    ///
    /// - Parameter entries: 利用者の名前 (同じ綴りでは先の名前を優先する)
    func overriding(with entries: [Entry]) -> RomanNameDictionary {
        var merged = RomanNameDictionary(
            entries.map { entry in
                guard var bundled = self.entry(for: entry.spelling),
                    bundled.placement == .first || bundled.placement == .tail
                else { return entry }
                bundled.surface = entry.surface
                return bundled
            })
        for node in nodes {
            if let entry = node.entry { merged.insert(entry) }
        }
        return merged
    }

    /// 指定した位置から始まる名前を長い順に返す
    ///
    /// - Parameters:
    ///   - keys: 打鍵列 (照合の対象外の打鍵はnil)
    ///   - start: 照合を始める位置
    func matches(in keys: [UInt8?], from start: Int) -> [Entry] {
        var result: [Entry] = []
        var node = 0
        for key in keys[start...] {
            guard let key, let next = nodes[node].children[key] else { break }
            node = next
            if let entry = nodes[node].entry { result.append(entry) }
        }
        return result.reversed()
    }

    /// 綴りに対応する名前を返す
    func entry(for spelling: String) -> Entry? {
        var node = 0
        for key in spelling.utf8 {
            guard let next = nodes[node].children[key] else { return nil }
            node = next
        }
        return nodes[node].entry
    }

    private mutating func insert(_ entry: Entry) {
        var node = 0
        for key in entry.spelling.utf8 {
            if let next = nodes[node].children[key] {
                node = next
            } else {
                nodes.append(Node())
                nodes[node].children[key] = nodes.count - 1
                node = nodes.count - 1
            }
        }
        guard nodes[node].entry == nil else { return }
        nodes[node].entry = entry
        count += 1
    }

    /// 綴りに使用できる打鍵かどうか
    static func isKey(_ key: UInt8) -> Bool { isLetter(key) || isDigit(key) || key == 0x2D }
    static func isLetter(_ key: UInt8) -> Bool { (0x61...0x7A).contains(key) }
    static func isDigit(_ key: UInt8) -> Bool { (0x30...0x39).contains(key) }
}

/// ユーザ辞書の語から、英字の綴りの名前を作る
///
/// 利用者の登録には位置の指定が無いため、綴りをローマ字として読んだ結果から決める
struct RomanNameUserEntries {
    /// ユーザ辞書から取り込む名前の上限 (登録の読み込みで変換を長く止めないため)
    static let maxCount = 5000

    /// 綴りをローマ字として読むための入力方式
    let inputStyle: InputStyle
    /// 末尾の未確定のローマ字ごとの、次の1打鍵でかなになるかどうか
    private var completes: [String: Bool] = [:]

    init(inputStyle: InputStyle) {
        self.inputStyle = inputStyle
    }

    /// 読みが英字の語を名前にする
    ///
    /// 完全一致の語は読み全体が一致した場合のみに出すため、名前に含めない
    ///
    /// - Parameter entries: ユーザ辞書の語 (ファイル順)
    /// - Returns: 綴りと表記が名前の条件に合う語 (上限の件数まで)
    mutating func names(from entries: [UserDictionaryEntry]) -> [RomanNameDictionary.Entry] {
        var names: [RomanNameDictionary.Entry] = []
        for entry in entries {
            guard !entry.exactMatch, entry.reading.utf8.count <= RomanNameDictionary.maxNameLength,
                case let spelling = entry.reading.lowercased(),
                RomanNameDictionary.Entry(spelling: spelling, surface: entry.word, placement: .first) != nil
            else { continue }
            guard names.count < Self.maxCount else {
                hazkeyLog("[hazkey] Only the first \(Self.maxCount) user dictionary names are used")
                break
            }
            if let name = RomanNameDictionary.Entry(
                spelling: spelling, surface: entry.word, placement: placement(of: spelling))
            {
                names.append(name)
            }
        }
        return names
    }

    /// 日本語の読みと重なる度合いから、変換する位置を決める
    ///
    /// 全部かなに読める綴り ([kyo]等) と、次の1打鍵で全部かなになる4文字以下の綴り ([sh]・[bash]等) は、日本語の入力の途中に現れるため、文中では文脈で選ぶ
    mutating func placement(of spelling: String) -> RomanNameDictionary.Placement {
        let reading = Self.reading(of: spelling, inputStyle: inputStyle)
        let kana = reading.prefix { !$0.isASCII }
        let pending = String(reading.dropFirst(kana.count))
        if pending.isEmpty { return .whole }
        let isCompleted =
            completes[pending]
            ?? "abcdefghijklmnopqrstuvwxyz".contains { key in
                Self.reading(of: pending + String(key), inputStyle: inputStyle).allSatisfy { !$0.isASCII }
            }
        completes[pending] = isCompleted
        guard isCompleted else { return .first }
        return spelling.utf8.count <= 4 ? .whole : .tail
    }

    private static func reading(of spelling: String, inputStyle: InputStyle) -> String {
        var text = ComposingText()
        text.insertAtCursorPosition(spelling, inputStyle: inputStyle)
        return text.convertTarget
    }
}
