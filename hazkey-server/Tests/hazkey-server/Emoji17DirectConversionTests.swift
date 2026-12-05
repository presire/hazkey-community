import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// Emoji 17.0直接変換のテスト範囲
///
/// 絵文字候補は一致した正規化済みクエリ長を保持し、prefixCompleteにより確定する
/// 未消費の接尾辞は学習せずに保持する
final class Emoji17DirectConversionTests: HazkeyTestCase {

    // E17限定の目印:
    // とろんぼーん -> trombone 🪊 は、emoji_all_E17.0.txtにあり、emoji_all_E16.0.txtにはない
    private static let sentinelReading = "とろんぼーん"
    private static let sentinelEmoji = "🪊"
    private static let zwjReading = "ばれえ"
    private static let zwjEmoji = "🧑‍🩰"
    private static let vs16Emoji = "☺️"

    // MARK: - 固定データヘルパー

    private func writeFixture(_ contents: String, named name: String = "emoji_fixture.txt") throws -> URL {
        let root = try XCTUnwrap(temporaryDirectory)
        let url = root.appendingPathComponent(name)
        try contents.write(to: url, atomically: true, encoding: .utf8)
        return url
    }

    private func validFixtureURL() throws -> URL {
        // emoji_all_E*.txtと同じTSV形式: 絵文字TABカンマ区切りの読み
        let contents = [
            "\(Self.sentinelEmoji)\t\(Self.sentinelReading),とろんぼーんのえもじ\t",
            "\(Self.zwjEmoji)\t\(Self.zwjReading),ばれえだんさー\t",
            "\(Self.vs16Emoji)\tにっこりほほえみ\t",
        ].joined(separator: "\n") + "\n"
        return try writeFixture(contents)
    }

    private func makeState(fixtureURL: URL?, extendedEmoji: Bool = true) throws -> HazkeyServerState {
        let state = HazkeyServerState(emojiDictionaryURL: fixtureURL)
        state.serverConfig.currentProfile.zenzaiEnable = false
        state.serverConfig.currentProfile.specialConversionMode.extendedEmoji = extendedEmoji
        state.serverConfig.currentProfile.numCandidatesPerPage = 9
        state.serverConfig.currentProfile.numSuggestions = 9
        return state
    }

    private func candidateResult(
        forReading reading: String,
        isSuggest: Bool,
        fixtureURL: URL?,
        extendedEmoji: Bool = true
    ) throws -> Hazkey_Commands_CandidatesResult {
        let state = try makeState(fixtureURL: fixtureURL, extendedEmoji: extendedEmoji)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in reading {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        let response = state.getCandidates(is_suggest: isSuggest)
        XCTAssertEqual(response.status, .success)
        guard case .candidates(let result)? = response.payload else {
            XCTFail("Expected candidates response")
            return Hazkey_Commands_CandidatesResult()
        }
        return result
    }

    /// 指定した絵文字候補の位置を返す
    private func emojiIndex(_ state: HazkeyServerState, word: String) throws -> Int {
        try XCTUnwrap(state.currentCandidateList?.firstIndex(where: {
            if case .fromEmoji(let inserted, _) = $0 { return inserted == word }
            return false
        }))
    }

    // MARK: - E17は通常変換のみ

    /// E17限定の絵文字は通常変換だけに現れ、サジェストとライブ変換には混入しない
    func testE17SentinelAppearsInNormalConversion() throws {
        let fixture = try validFixtureURL()
        let normal = try candidateResult(forReading: Self.sentinelReading, isSuggest: false, fixtureURL: fixture)
        XCTAssertTrue(
            normal.candidates.map(\.text).contains(Self.sentinelEmoji),
            "E17 sentinel emoji missing: \(normal.candidates.map(\.text))")
        let suggest = try candidateResult(forReading: Self.sentinelReading, isSuggest: true, fixtureURL: fixture)
        XCTAssertFalse(
            suggest.candidates.map(\.text).contains(Self.sentinelEmoji),
            "Emoji must not leak into suggestion results")
    }

    /// extendedEmojiを無効にすると候補を注入しない
    func testDisabledExtendedEmojiSuppressesCandidates() throws {
        let result = try candidateResult(
            forReading: Self.sentinelReading, isSuggest: false,
            fixtureURL: try validFixtureURL(), extendedEmoji: false)
        XCTAssertFalse(result.candidates.map(\.text).contains(Self.sentinelEmoji))
    }

    // MARK: - 完全一致の重複除去

    /// 同じ読みを同じ絵文字へ2回対応付けても1件だけ残る
    ///
    /// TextReplacerは生のクエリを索引化する一方、検索には小文字化してひらがなへ直した形を使う
    func testExactDuplicateEmojiAppearsOnce() throws {
        let fixture = try writeFixture("✅\tぴよぴよえもじ\t\n✅\tぴよぴよえもじ\t\n")
        let result = try candidateResult(forReading: "ぴよぴよえもじ", isSuggest: false, fixtureURL: fixture)
        XCTAssertEqual(result.candidates.map(\.text).filter { $0 == "✅" }.count, 1)
    }

    // MARK: - ZWJ / VS16の保持

    /// ZWJシーケンスと異体字セレクタは正規化されずにバイト列のまま保持される
    func testZWJSequencePreservedByteForByte() throws {
        let fixture = try validFixtureURL()
        let cases: [(reading: String, emoji: String, scalar: UInt32)] = [
            (Self.zwjReading, Self.zwjEmoji, 0x200D),
            ("にっこりほほえみ", Self.vs16Emoji, 0xFE0F),
        ]
        for testCase in cases {
            let result = try candidateResult(forReading: testCase.reading, isSuggest: false, fixtureURL: fixture)
            let match = result.candidates.map(\.text).first { $0 == testCase.emoji }
            XCTAssertNotNil(match, "\(testCase.emoji) missing: \(result.candidates.map(\.text))")
            XCTAssertTrue(match?.unicodeScalars.contains(Unicode.Scalar(testCase.scalar)!) ?? false)
            XCTAssertEqual(match, testCase.emoji)
        }
    }

    // MARK: - ライブテキストは不変

    /// 絵文字の注入はliveTextとliveTextIndexを変更しない
    func testLiveTextUnchangedByEmojiInjection() throws {
        let fixture = try validFixtureURL()
        let baseline = try candidateResult(
            forReading: Self.sentinelReading, isSuggest: false, fixtureURL: fixture, extendedEmoji: false)
        let injected = try candidateResult(
            forReading: Self.sentinelReading, isSuggest: false, fixtureURL: fixture, extendedEmoji: true)
        XCTAssertEqual(injected.liveText, baseline.liveText)
        XCTAssertEqual(injected.liveTextIndex, baseline.liveTextIndex)
    }

    // MARK: - 接頭辞確定

    /// 絵文字候補の確定は一致した読みだけを消費し、未確定の接尾辞は学習せずに残す
    ///
    /// ひらがなとローマ字の入力、組成全体とカーソル手前の接頭辞の4通りを同じ規則で扱う
    func testPrefixCompletionClearsComposingForEmoji() throws {
        let suffix = "きょう"
        let scenarios: [(name: String, run: () throws -> Void)] = [
            ("ひらがなの完全一致", {
                let state = try self.makeState(fixtureURL: self.validFixtureURL())
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                for character in Self.sentinelReading {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
                let index = try self.emojiIndex(state, word: Self.sentinelEmoji)
                XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
                XCTAssertEqual(state.composingText.value.toHiragana(), "")
                XCTAssertFalse(state.learningDataNeedsCommit)
            }),
            ("ひらがなの接尾辞", {
                let state = try self.makeState(fixtureURL: self.validFixtureURL())
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                for character in Self.sentinelReading + suffix {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.moveCursor(offset: -suffix.count).status, .success)
                let response = state.getCandidates(is_suggest: false)
                XCTAssertEqual(response.status, .success)
                guard case .candidates(let result)? = response.payload else {
                    return XCTFail("Expected candidates response")
                }
                let index = try self.emojiIndex(state, word: Self.sentinelEmoji)
                XCTAssertEqual(result.candidates[index].subHiragana, suffix)
                XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
                XCTAssertEqual(state.composingText.value.toHiragana(), suffix)
                XCTAssertFalse(state.learningDataNeedsCommit)
            }),
            ("ローマ字の完全一致", {
                let state = try self.makeState(fixtureURL: self.validFixtureURL())
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                for character in "baree" {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.composingText.value.toHiragana(), Self.zwjReading)
                XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
                let index = try self.emojiIndex(state, word: Self.zwjEmoji)
                XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
                XCTAssertEqual(state.composingText.value.toHiragana(), "")
            }),
            ("ローマ字の接尾辞", {
                let state = try self.makeState(fixtureURL: self.validFixtureURL())
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                for character in "bareekyou" {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.composingText.value.toHiragana(), Self.zwjReading + suffix)
                XCTAssertEqual(state.moveCursor(offset: -suffix.count).status, .success)
                let response = state.getCandidates(is_suggest: false)
                XCTAssertEqual(response.status, .success)
                guard case .candidates(let result)? = response.payload else {
                    return XCTFail("Expected candidates response")
                }
                let index = try self.emojiIndex(state, word: Self.zwjEmoji)
                XCTAssertEqual(result.candidates[index].subHiragana, suffix)
                XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
                XCTAssertEqual(state.composingText.value.toHiragana(), suffix)
                XCTAssertEqual(state.composingText.value.input.count, "kyou".count)

                for character in "ni" {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.composingText.value.toHiragana(), suffix + "に")
            }),
        ]
        for scenario in scenarios {
            try scenario.run()
        }
    }

    // MARK: - 非学習動作

    /// 絵文字候補は学習の注釈を持たず、削除件数0で確定しても学習しない
    func testEmojiCandidatesAreNotLearned() throws {
        let state = try makeState(fixtureURL: validFixtureURL())
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in Self.sentinelReading {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        let response = state.getCandidates(is_suggest: false)
        XCTAssertEqual(response.status, .success)
        guard case .candidates(let result)? = response.payload else {
            return XCTFail("Expected candidates response")
        }
        let index = try emojiIndex(state, word: Self.sentinelEmoji)
        XCTAssertFalse(result.candidates[index].hasLearningEntry_p)

        let deleteResponse = state.deleteCandidateLearningData(candidateIndex: index)
        XCTAssertEqual(deleteResponse.status, .success)
        XCTAssertEqual(deleteResponse.deleteCandidateLearningDataResult.deletedCount, 0)
        XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
        XCTAssertFalse(state.learningDataNeedsCommit)
        XCTAssertEqual(state.deleteCandidateLearningData(candidateIndex: index).status, .failed)
    }

    // MARK: - 欠落・不正時のフォールバック

    /// 辞書の欠落と読み取れない内容では、絵文字を注入せず通常変換を続ける
    func testMissingAssetFallsBackToNormalConversion() throws {
        let missing = try XCTUnwrap(temporaryDirectory).appendingPathComponent("does-not-exist.txt")
        for fixture in [missing, try writeFixture("this is not\ta valid emoji file\u{0}\u{FF}\n")] {
            XCTAssertNil(EmojiCandidateProvider(dictionaryURL: fixture))
            let result = try candidateResult(
                forReading: Self.sentinelReading, isSuggest: false, fixtureURL: fixture)
            XCTAssertFalse(result.candidates.map(\.text).contains(Self.sentinelEmoji))
        }
    }

    /// 不正な行は読み飛ばされ、より後ろの有効な行は候補に残る
    func testMalformedLineIsSkippedAndLaterEntriesStayAvailable() throws {
        let contents = [
            "\(Self.vs16Emoji)\tにっこりほほえみ\t",
            "column-count-mismatch",
            "\tからのべーす\t",
            "🙃\t\t",
            "\(Self.sentinelEmoji)\t\(Self.sentinelReading)\t",
        ].joined(separator: "\n") + "\n"
        let fixture = try writeFixture(contents)
        let provider = try XCTUnwrap(EmojiCandidateProvider(dictionaryURL: fixture))
        XCTAssertTrue(provider.emojiCandidates(for: Self.sentinelReading).contains { $0.text == Self.sentinelEmoji })
        XCTAssertTrue(provider.emojiCandidates(for: "からのべーす").isEmpty, "malformed line leaked")
        let result = try candidateResult(forReading: Self.sentinelReading, isSuggest: false, fixtureURL: fixture)
        XCTAssertTrue(
            result.candidates.map(\.text).contains(Self.sentinelEmoji),
            "emoji after malformed line missing: \(result.candidates.map(\.text))")
    }
}
