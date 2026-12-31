import Foundation
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// 英字の名前の一覧の読み込みと検索、ユーザ辞書の綴りの位置の判定を検証する
final class RomanNameDictionaryTests: XCTestCase {
    private func keys(_ text: String) -> [UInt8?] { text.utf8.map { $0 } }

    /// 同じ位置から始まる名前は長い順に返し、対象外の打鍵で止まる
    func testMatchesLongestFirstAndStopsAtForeignKey() throws {
        let dictionary = RomanNameDictionary([
            try XCTUnwrap(.init(spelling: "yahoo", surface: "Yahoo", placement: .whole)),
            try XCTUnwrap(.init(spelling: "yahoojapan", surface: "Yahoo Japan", placement: .first)),
        ])
        XCTAssertEqual(
            dictionary.matches(in: keys("yahoojapande"), from: 0).map(\.surface), ["Yahoo Japan", "Yahoo"])
        XCTAssertEqual(dictionary.matches(in: keys("yahoo") + [nil] + keys("japan"), from: 0).map(\.surface), ["Yahoo"])
        XCTAssertTrue(dictionary.matches(in: keys("yaho"), from: 0).isEmpty)
    }

    /// 一覧の不正な行は読み飛ばし、有効な行が無い一覧は読み込まない
    func testLoadingSkipsInvalidRows() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        let url = root.appendingPathComponent("names.tsv")
        try "# 見出し\n\ngithub\tGitHub\tfirst\nGitLab\tGitLab\tfirst\nx\tX\tfirst\nnote\tnote\tunknown\nkana\tかな\tfirst\n"
            .write(to: url, atomically: true, encoding: .utf8)
        let dictionary = try XCTUnwrap(RomanNameDictionary(tsvURL: url))
        XCTAssertEqual(dictionary.count, 1)
        XCTAssertEqual(dictionary.entry(for: "github")?.surface, "GitHub")

        try "# 見出しのみ\n".write(to: url, atomically: true, encoding: .utf8)
        XCTAssertNil(RomanNameDictionary(tsvURL: url))
    }

    /// 5列の行は手掛かりの語を正規化して読み込み、前後の文から日本語と名前のどちらを選ぶかを返す
    func testLoadsCueColumnsAndChoosesByCue() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        let url = root.appendingPathComponent("names.tsv")
        try "kimi\tKimi\tsecond\tモデル,API\tたまご,^がい,を$\nasa\tASA\tsecond\t樹脂\tごはん,*\nfedora\tFedora\ttail\t\t\ngithub\tGitHub\tfirst\n"
            .write(to: url, atomically: true, encoding: .utf8)
        let dictionary = try XCTUnwrap(RomanNameDictionary(tsvURL: url))
        let kimi = try XCTUnwrap(dictionary.entry(for: "kimi"))
        let fedora = try XCTUnwrap(dictionary.entry(for: "fedora"))
        let github = try XCTUnwrap(dictionary.entry(for: "github"))
        XCTAssertEqual(kimi.nameCues, ["もでる", "api"])
        XCTAssertEqual(kimi.japaneseCues, ["たまご", "^がい", "を$"])
        XCTAssertTrue(fedora.hasCueColumns && fedora.nameCues.isEmpty && fedora.japaneseCues.isEmpty)
        XCTAssertFalse(github.hasCueColumns)

        // 列は前の文、名前より前の読み、後ろの読み、期待する手掛かり
        let rows: [(String, String, String, RomanNameDictionary.Entry.Cue)] = [
            ("", "", "とあう", .none),
            ("APIの話。", "", "とあう", .nameInContext),
            ("", "", "のモデルをつかう", .nameInComposition),
            ("APIの話。", "", "のモデルをつかう", .nameInComposition),
            ("APIの話。", "", "のたまご", .japanese),
            ("", "", "がいい", .japanese),
            ("", "がい", "", .none),
            ("", "これを", "", .japanese),
            ("", "", "をつかう", .none),
            // 直後が助詞・文末・名前を選ぶ語でない場合は、名前を選ぶ語を使用しない
            ("APIの話。", "", "ぐらい", .none),
            ("", "", "API", .nameInComposition),
            ("", "", "さんのモデル", .japanese),
        ]
        for (context, before, after, expected) in rows {
            XCTAssertEqual(
                kimi.cue(context: context, before: before, after: after), expected, "\(context)/\(before)/\(after)")
        }
        // [*]の綴りは、手掛かりが無い場合のみ日本語を選ぶ
        let asa = try XCTUnwrap(dictionary.entry(for: "asa"))
        XCTAssertEqual(asa.japaneseCues, ["ごはん"])
        XCTAssertEqual(asa.cue(context: "", before: "", after: "でいんさつする"), .japanese)
        XCTAssertEqual(asa.cue(context: "", before: "", after: "いんさつする"), .japanese)
        XCTAssertEqual(asa.cue(context: "", before: "樹脂は", after: "でいんさつする"), .nameInComposition)
        XCTAssertEqual(asa.cue(context: "樹脂を買う。", before: "", after: "でいんさつする"), .nameInContext)
        // 敬称は5列の行のみで働く (語が空の行を含む)
        XCTAssertEqual(fedora.cue(context: "", before: "", after: "さん"), .japanese)
        XCTAssertEqual(github.cue(context: "", before: "", after: "さん"), RomanNameDictionary.Entry.Cue.none)
    }

    /// 同梱の一覧は全行が有効で、同じ綴りの重複が無い
    func testBundledListHasNoInvalidOrDuplicatedRows() throws {
        let url = HazkeyTestCase.packageRoot.appendingPathComponent("NameDictionary/names.tsv")
        let rows = try String(contentsOf: url, encoding: .utf8).split(separator: "\n").filter { !$0.hasPrefix("#") }
        XCTAssertGreaterThan(rows.count, 0)
        XCTAssertEqual(try XCTUnwrap(RomanNameDictionary(tsvURL: url)).count, rows.count)

        // 手掛かりの語の列は日本語と重なる位置の行の全件に持ち、名前を選ぶ語は日本語の語と同じ綴りのみに書く
        for row in rows {
            let columns = row.split(separator: "\t", omittingEmptySubsequences: false)
            let placement = columns[2]
            XCTAssertEqual(columns.count == 5, ["second", "whole", "tail"].contains(placement), String(row))
            guard columns.count == 5 else { continue }
            XCTAssertEqual(!columns[3].isEmpty, placement == "second" || columns[0] == "suica", String(row))
        }
    }

    /// 日本語としても読める綴りは採点で選び、選ばなかった方も返す
    func testSelectsAmbiguousNameByScoreAndKeepsTheOther() throws {
        let dictionary = RomanNameDictionary([
            try XCTUnwrap(.init(spelling: "github", surface: "GitHub", placement: .first)),
            try XCTUnwrap(.init(spelling: "yahoo", surface: "Yahoo", placement: .whole)),
            try XCTUnwrap(.init(spelling: "hirose", surface: "Hirose", placement: .second)),
            try XCTUnwrap(.init(spelling: "ros", surface: "ROS", placement: .second)),
            try XCTUnwrap(.init(spelling: "ntt", surface: "NTT", placement: .whole)),
            try XCTUnwrap(.init(spelling: "imac", surface: "iMac", placement: .whole)),
            try XCTUnwrap(.init(spelling: "mac", surface: "Mac", placement: .whole)),
            try XCTUnwrap(.init(spelling: "canon", surface: "Canon", placement: .tail)),
        ])
        let style = InputStyle.mapped(id: .defaultRomanToKana)
        func select(_ keys: String, isTyping: Bool = false, score: Float?, scores: [String: Float] = [:]) -> RomanNameConversion.Selection {
            var text = ComposingText()
            text.insertAtCursorPosition(keys, inputStyle: style)
            return RomanNameConversion.select(
                request: text, original: text, dictionary: dictionary, inputStyle: style, isTyping: isTyping,
                nameScore: { scores[$0.entry.spelling] ?? score })
        }
        func reading(_ conversion: RomanNameConversion?) -> String? { conversion?.composing.convertTarget }

        let name = select("githubtohirosewo", score: 1)
        XCTAssertEqual(reading(name.chosen), "GitHubとHiroseを")
        XCTAssertEqual(reading(name.alternative), "GitHubとひろせを")

        let close = select("hirosewo", score: -3)
        XCTAssertNil(close.chosen)
        XCTAssertEqual(reading(close.alternative), "Hiroseを")

        for score in [-100, nil] as [Float?] {
            let japanese = select("yahoowo", score: score)
            XCTAssertNil(japanese.chosen)
            XCTAssertFalse(japanese.hasAlternative)
        }

        let alone = select("yahoo", score: nil)
        XCTAssertEqual(reading(alone.chosen), "Yahoo")
        XCTAssertTrue(alone.hasAlternative)
        XCTAssertNil(alone.alternative)

        // 入力中は、日本語の読みが打ちかけの間は待ち、選ばなかった方は返さない
        XCTAssertNil(select("yoros", isTyping: true, score: 1).chosen)
        XCTAssertEqual(reading(select("yoros", score: 1).chosen), "よROS")
        XCTAssertFalse(select("hirosewo", isTyping: true, score: 1).hasAlternative)

        // 日本語では打たない並びの綴りは、判定できない場合も名前にする
        XCTAssertEqual(reading(select("nttnituku", isTyping: true, score: nil).chosen), "NTTにつく")
        XCTAssertEqual(reading(select("roswoireru", isTyping: true, score: nil).chosen), "ROSをいれる")
        XCTAssertNil(select("yorosiku", isTyping: true, score: nil).chosen)
        // 綴りの前後に元から残るローマ字は、綴りの根拠にしない
        XCTAssertNil(select("kpanohirosetokpa", isTyping: true, score: nil).chosen)

        // 重なり合う綴りは、文脈に合う方を選ぶ
        XCTAssertEqual(reading(select("atarasiimacga", score: 1, scores: ["mac": 2]).chosen), "あたらしいMacが")
        XCTAssertEqual(reading(select("atarasiimacga", score: 1, scores: ["imac": 2]).chosen), "あたらしiMacが")
        // 直後が語の始まりになり得ない場合は、日本語とする
        XCTAssertNil(select("canonnya", score: 1).chosen)
        XCTAssertEqual(reading(select("canonya", score: 1).chosen), "Canonや")
    }

    /// 誤字訂正の対象は名前を代わりの文字に置き換え、訂正した後に名前の表記か元の打鍵へ戻せる
    func testTypoCorrectionInputRestoresNames() throws {
        let dictionary = RomanNameDictionary([
            try XCTUnwrap(.init(spelling: "github", surface: "GitHub", placement: .first)),
            try XCTUnwrap(.init(spelling: "youtube", surface: "YouTube", placement: .first)),
        ])
        let style = InputStyle.mapped(id: .defaultRomanToKana)
        var text = ComposingText()
        text.insertAtCursorPosition("githubtoyoutubewo", inputStyle: style)
        let conversion = try XCTUnwrap(
            RomanNameConversion.select(request: text, original: text, dictionary: dictionary, inputStyle: style).chosen)

        let masked = conversion.typoCorrectionInput
        func mask(_ count: Int) -> String { String(repeating: TypoCorrector.maskCharacter, count: count) }
        XCTAssertEqual(masked.convertTarget, mask(6) + "と" + mask(7) + "を")
        XCTAssertEqual(conversion.restoringNames(in: masked, as: .surface).input, conversion.composing.input)
        XCTAssertEqual(conversion.restoringNames(in: masked, as: .typed).input, text.input)
    }

    /// ユーザ辞書の表記を優先し、一覧で文中でも変換する綴りの位置と手掛かりの語は保つ
    func testUserNamesOverrideSurfaceAndKeepPlacement() throws {
        var fedora = try XCTUnwrap(RomanNameDictionary.Entry(spelling: "fedora", surface: "Fedora", placement: .tail))
        fedora.hasCueColumns = true
        fedora.japaneseCues = ["ぼうし"]
        let bundled = RomanNameDictionary([
            try XCTUnwrap(.init(spelling: "github", surface: "GitHub", placement: .first)),
            try XCTUnwrap(.init(spelling: "kimi", surface: "Kimi", placement: .second)),
            fedora,
        ])
        let merged = bundled.overriding(with: [
            try XCTUnwrap(.init(spelling: "github", surface: "GITHUB", placement: .whole)),
            try XCTUnwrap(.init(spelling: "kimi", surface: "KIMI", placement: .whole)),
            try XCTUnwrap(.init(spelling: "fedora", surface: "FEDORA", placement: .tail)),
        ])
        XCTAssertEqual(merged.entry(for: "github"), .init(spelling: "github", surface: "GITHUB", placement: .first))
        XCTAssertEqual(merged.entry(for: "kimi"), .init(spelling: "kimi", surface: "KIMI", placement: .whole))
        XCTAssertEqual(merged.entry(for: "fedora")?.surface, "FEDORA")
        XCTAssertEqual(merged.entry(for: "fedora")?.cue(context: "", before: "ぼうしの", after: ""), .japanese)
    }

    /// ユーザ辞書の綴りは、日本語の入力の途中に現れるものほど変換する位置を狭める
    func testUserSpellingPlacement() {
        var names = RomanNameUserEntries(inputStyle: .roman2kana)
        let expected: [(String, RomanNameDictionary.Placement)] = [
            ("kyo", .whole), ("sh", .whole), ("bash", .whole), ("debian", .tail), ("zephyr", .first),
        ]
        for (spelling, placement) in expected {
            XCTAssertEqual(names.placement(of: spelling), placement, spelling)
        }
        // 完全一致の語は名前に含めない
        let exact = UserDictionaryEntry(reading: "pu", word: "me@example.com", comment: "", exactMatch: true)
        let normal = UserDictionaryEntry(reading: "zephyr", word: "Zephyr", comment: "")
        XCTAssertEqual(names.names(from: [exact, normal]).map(\.surface), ["Zephyr"])
    }
}
