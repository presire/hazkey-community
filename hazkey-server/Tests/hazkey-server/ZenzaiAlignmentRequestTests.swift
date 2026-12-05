import Foundation
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// アラインメント区切りの送信判定と読み超過候補の除外、変換エンジンへ渡す組成テキストを固定する
///
/// モデルを読み込まない純関数テスト。全文を変換エンジンへ渡すのは、非サジェスト・Zenzai 有効・設定が適用可能・カーソル途中・末尾が文節区切りの時のみ
/// それ以外は、カーソルまでの読みを渡す
final class ZenzaiAlignmentRequestTests: XCTestCase {
    private static func profile(separatorOn: Bool) -> Hazkey_Config_Profile {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.zenzaiAlignmentSeparator = separatorOn
        return profile
    }

    private static func modelURL(named fileName: String) -> URL {
        URL(fileURLWithPath: "/models/\(fileName)")
    }

    /// サーバが変換時に作るのと同じ形の組成テキストを作成する
    ///
    /// 読みを挿入して、末尾に文節区切りを足して (ensureCompositionSeparatorForConversionと同じ形)、カーソルを左へ動かす
    /// 区切り無しの場合は、末尾の区切りを省く (未確定のローマ字が残る形)
    private static func midCursorText(
        reading: String, moveLeft: Int, withSeparator: Bool
    ) -> ComposingText {
        var text = ComposingText()
        text.insertAtCursorPosition(reading, inputStyle: .direct)
        if withSeparator {
            text.insertAtCursorPosition([
                .init(piece: .compositionSeparator, inputStyle: .direct)
            ])
        }
        _ = text.moveCursorFromCursorPosition(count: moveLeft)
        return text
    }

    private static func candidate(text: String, ruby: String) -> Candidate {
        Candidate(
            text: text,
            value: 0,
            composingCount: .surfaceCount(text.count),
            lastMid: MIDData.一般.mid,
            data: [
                .init(
                    word: text, ruby: ruby, cid: CIDData.固有名詞.cid,
                    mid: MIDData.一般.mid, value: 0)
            ]
        )
    }

    // MARK: - (a) 設定の適用判定

    /// フラグOFFでは適用されず、対応モデルとフラグONの組み合わせだけで適用される
    ///
    /// 名前から版を判別できないモデルは、フラグONでも適用しない
    func testAlignmentSeparatorAppliesFlagOffAndOn() {
        let table: [(name: String?, supported: Bool)] = [
            ("zenz-v3.2-small.gguf", true),
            ("zenz-v4.0-small.gguf", true),
            ("zenz-v3.1-small.gguf", false),
            ("my-custom.gguf", false),
            ("zenzai.gguf", false),
            (nil, false),
        ]
        for row in table {
            let url = row.name.map { Self.modelURL(named: $0) }
            XCTAssertFalse(
                HazkeyServerConfig.alignmentSeparatorApplies(
                    profile: Self.profile(separatorOn: false), modelURL: url),
                row.name ?? "nil")
            XCTAssertEqual(
                HazkeyServerConfig.alignmentSeparatorApplies(
                    profile: Self.profile(separatorOn: true), modelURL: url),
                row.supported,
                row.name ?? "nil")
        }
    }

    // MARK: - (b) 全文の送信判定

    /// 非サジェスト・Zenzai有効・設定適用可能・カーソル途中・末尾が文節区切りのすべてを満たすときだけ全文を送る
    func testShouldSendFullReadingAcceptanceTable() {
        let rows: [(name: String, suggest: Bool, zenzaiOn: Bool, applies: Bool, moveLeft: Int, separator: Bool, expected: Bool)] = [
            ("suggest", true, true, true, -1, true, false),
            ("zenzai off", false, false, true, -1, true, false),
            ("not applicable", false, true, false, -1, true, false),
            ("cursor at zero", false, true, true, -100, true, false),
            ("cursor at end", false, true, true, 0, true, false),
            ("mid cursor with separator", false, true, true, -1, true, true),
            ("no trailing separator", false, true, true, -1, false, false),
        ]
        for row in rows {
            let text = Self.midCursorText(
                reading: "にほんご", moveLeft: row.moveLeft, withSeparator: row.separator)
            if row.name == "cursor at zero" {
                XCTAssertEqual(text.convertTargetCursorPosition, 0)
            }
            if row.name == "cursor at end" {
                XCTAssertTrue(text.isAtEndIndex)
            }
            if row.name == "mid cursor with separator" {
                XCTAssertFalse(text.isAtEndIndex)
                XCTAssertGreaterThan(text.convertTargetCursorPosition, 0)
            }
            XCTAssertEqual(
                HazkeyServerState.shouldSendFullReadingForAlignment(
                    fullText: text, isSuggest: row.suggest, zenzaiOn: row.zenzaiOn,
                    alignmentApplies: row.applies),
                row.expected, row.name)
        }
    }

    // MARK: - (c) 読み超過候補の除外

    /// 読み文字数以内の候補だけを残し、超過候補を除外した件数を返す
    func testCandidatesWithinReadingKeepsOnlyCandidatesWithinTheReading() {
        let inside = [
            Self.candidate(text: "日本", ruby: "にほん"),
            Self.candidate(text: "二本", ruby: "にほん"),
        ]
        let kept = HazkeyServerState.candidatesWithinReading(inside, readingLength: 3)
        XCTAssertEqual(kept.kept.map(\.text), ["日本", "二本"])
        XCTAssertEqual(kept.droppedCount, 0)

        let mixed = [
            Self.candidate(text: "日本", ruby: "にほん"),
            Self.candidate(text: "ニホンゴ", ruby: "にほんご"),
            Self.candidate(text: "にほ", ruby: "にほ"),
            Self.candidate(text: "にほんご", ruby: "にほんご"),
        ]
        let filtered = HazkeyServerState.candidatesWithinReading(mixed, readingLength: 3)
        XCTAssertEqual(filtered.kept.map(\.text), ["日本", "にほ"])
        XCTAssertEqual(filtered.droppedCount, 2)
    }

    // MARK: - (d) 変換エンジンへ渡す組成テキスト

    /// カーソルが途中なら、変換はカーソルまでの読み、サジェストはカーソルを末尾へ移した全文を渡す
    ///
    /// カーソルが末尾なら、どちらも組成テキストをそのまま渡す
    func testRequestTextUsesPrefixExceptSuggestAtMidCursor() {
        let midCursor = Self.midCursorText(reading: "にほんご", moveLeft: -2, withSeparator: true)
        let suggest = HazkeyServerState.candidateRequestText(for: midCursor, isSuggest: true)
        XCTAssertTrue(suggest.isAtEndIndex)
        XCTAssertEqual(suggest.toHiragana(), "にほんご")
        XCTAssertEqual(suggest.input.count, midCursor.input.count)
        XCTAssertEqual(
            HazkeyServerState.candidateRequestText(for: midCursor, isSuggest: false).toHiragana(),
            "にほ")

        let atEnd = Self.midCursorText(reading: "にほんご", moveLeft: 0, withSeparator: true)
        for isSuggest in [true, false] {
            XCTAssertEqual(
                HazkeyServerState.candidateRequestText(for: atEnd, isSuggest: isSuggest), atEnd)
        }
    }
}
