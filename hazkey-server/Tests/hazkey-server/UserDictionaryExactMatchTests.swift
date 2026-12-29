import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// ユーザ辞書の完全一致 (TSVの5列目 [exact]) の候補への差し込みを、実際の接続セッションで検証する
///
/// 完全一致の語は変換エンジンへ注入せず、読み全体が一致したときだけ候補の先頭へ差し込む
final class UserDictionaryExactMatchTests: HazkeyTestCase {
    /// 辞書へ登録した時点の[さきおとつい]の日付表記
    private var dateAtSetup = ""

    override func prepareSandbox() throws {
        dateAtSetup = Self.registeredDate
        // 列は読み、表記、コメント、品詞、一致方法の順 (user_dictionary.tsvの形式)
        let tsv = temporaryDirectory.appendingPathComponent(
            "config/hazkey-community/user_dictionary.tsv")
        try """
            さきおとつい\t\(dateAtSetup)\t\tnoun\texact
            ばん\t版\t\tnoun\texact
            ばんこく\t版\t\tnoun
            ばんぐみ\t番組表\t\tnoun
            かん\t完全一致語\t\tnoun\texact
            かんだ\t通常登録語\t\tnoun
            じゅう\t10\t\tnoun\texact

            """.write(to: tsv, atomically: true, encoding: .utf8)
    }

    /// 完全一致で登録する[さきおとつい]の日付表記 (相対日付の合成経路との重複確認用)
    private static var registeredDate: String {
        let trigger = RelativeDateProvider.triggers.first { $0.reading == "さきおとつい" }!
        return RelativeDateProvider.generateDateStrings(for: trigger)[0]
    }

    /// 予測候補を表示する設定で、新しい組成を開始した接続を作成する
    ///
    /// - Parameter numSuggestions: サジェストの最大件数
    /// - Returns: 組成を開始済みの接続の状態
    private func makeState(numSuggestions: Int32 = 10) -> HazkeyServerState {
        let state = HazkeyServerState()
        state.serverConfig.currentProfile.zenzaiEnable = false
        state.serverConfig.currentProfile.numSuggestions = numSuggestions
        state.serverConfig.currentProfile.numCandidatesPerPage = 10
        // 2文字の読みでもlive textを返す設定にする
        state.serverConfig.currentProfile.autoConvertMinChars = 2
        state.serverConfig.currentProfile.suggestionListMode =
            .suggestionListShowPredictiveResults
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        return state
    }

    /// ローマ字を1文字ずつ入力する
    private func type(_ romaji: String, into state: HazkeyServerState) {
        for character in romaji {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
    }

    /// 候補を要求し、結果を取り出す
    private func requestCandidates(
        state: HazkeyServerState, isSuggest: Bool
    ) -> Hazkey_Commands_CandidatesResult? {
        let response = state.getCandidates(is_suggest: isSuggest)
        XCTAssertEqual(response.status, .success)
        guard case .candidates(let result)? = response.payload else {
            XCTFail("Expected candidates response")
            return nil
        }
        return result
    }

    /// 末尾の[n]を確定した読みに完全一致の語がある場合は固定できず、入力の状態を変えない
    func testPinningTrailingNWithExactWordFailsWithoutSideEffects() throws {
        func makePinnableState() -> HazkeyServerState {
            let state = makeState()
            state.serverConfig.zenzaiAvailable = true
            state.serverConfig.zenzaiModelPath = nil
            state.serverConfig.currentProfile.zenzaiEnable = true
            type("kan", into: state)
            return state
        }
        let state = makePinnableState()
        let suggested = try XCTUnwrap(requestCandidates(state: state, isSuggest: true))
        XCTAssertGreaterThanOrEqual(suggested.liveTextIndex, 0)
        let composing = state.composingText.value

        let response = state.acceptPrediction(candidateIndex: Int(suggested.liveTextIndex))
        XCTAssertEqual(response.acceptPredictionResult.outcome, .notPinnable)
        XCTAssertEqual(state.composingText.value, composing)
        XCTAssertEqual(state.currentCandidateList?.map(\.surfaceText), suggested.candidates.map(\.text))

        let untouched = makePinnableState()
        for s in [state, untouched] { type("a", into: s) }
        XCTAssertEqual(
            requestCandidates(state: state, isSuggest: true),
            requestCandidates(state: untouched, isSuggest: true))
    }

    /// サジェストでも通常の変換でも、完全一致の語が先頭に1回だけ出てライブ変換の文字列になる
    ///
    /// 同じ表記の語を別の読み ([ばんこく]) の予測候補として持っていても重複せず、サジェストは設定した件数を超えない
    func testExactWordIsFirstOnceAndBecomesLiveText() throws {
        for isSuggest in [true, false] {
            let state = makeState(numSuggestions: 3)
            type("bann", into: state)
            let result = try XCTUnwrap(requestCandidates(state: state, isSuggest: isSuggest))
            let texts = result.candidates.map(\.text)
            XCTAssertEqual(texts.first, "版", "isSuggest=\(isSuggest): \(texts)")
            XCTAssertEqual(texts.filter { $0 == "版" }.count, 1, "isSuggest=\(isSuggest): \(texts)")
            XCTAssertEqual(Set(texts).count, texts.count, "isSuggest=\(isSuggest): \(texts)")
            XCTAssertEqual(result.liveText, "版", "isSuggest=\(isSuggest)")
            XCTAssertEqual(result.liveTextIndex, 0, "isSuggest=\(isSuggest)")
            if isSuggest {
                XCTAssertLessThanOrEqual(texts.count, 3, "\(texts)")
            }
        }
    }

    /// 完全一致の語は読み全体が一致したときだけ出て、読みの途中や、より長い読みの部分区間には出ない
    ///
    /// 同じ状況で通常の語は出ることを対照として確かめる
    func testExactWordIsShownOnlyForWholeReading() throws {
        let state = makeState()
        type("ka", into: state)
        let partial = try XCTUnwrap(requestCandidates(state: state, isSuggest: true)).candidates.map(\.text)
        XCTAssertFalse(partial.contains("完全一致語"), "\(partial)")
        XCTAssertTrue(partial.contains("通常登録語"), "normal word is the control: \(partial)")

        type("nn", into: state)
        let whole = try XCTUnwrap(requestCandidates(state: state, isSuggest: true)).candidates.map(\.text)
        XCTAssertEqual(whole.first, "完全一致語", "\(whole)")

        type("dano", into: state)
        for isSuggest in [true, false] {
            let longer = try XCTUnwrap(requestCandidates(state: state, isSuggest: isSuggest)).candidates.map(\.text)
            XCTAssertFalse(longer.contains { $0.contains("完全一致語") }, "isSuggest=\(isSuggest): \(longer)")
            XCTAssertTrue(longer.contains { $0.contains("通常登録語") }, "isSuggest=\(isSuggest): \(longer)")
        }
    }

    /// 完全一致の語は変換エンジンへ注入せず、通常の語だけを注入する
    func testExactWordIsNotInjectedIntoConverter() throws {
        let dictionary = UserDictionary()
        XCTAssertTrue(dictionary.reloadIfNeeded(force: true))
        let words = dictionary.toDicdataElements().map(\.word)
        XCTAssertFalse(words.contains("完全一致語"), "\(words)")
        XCTAssertTrue(words.contains("通常登録語"), "\(words)")
        XCTAssertEqual(dictionary.exactMatchWords(reading: "かん"), ["完全一致語"])
    }

    /// 完全一致の語がかな数字のアンカーと同じ表記でも、派生する字形を1回ずつ出す
    func testExactWordSharingNumberAnchorKeepsKanaNumberGlyphs() throws {
        let state = makeState()
        type("juu", into: state)
        let texts = try XCTUnwrap(requestCandidates(state: state, isSuggest: false)).candidates.map(\.text)
        XCTAssertEqual(texts.first, "10", "\(texts)")
        XCTAssertEqual(texts.filter { $0 == "10" }.count, 1, "\(texts)")
        for glyph in KanaNumberProvider.generateCandidates(forDecimalDigits: "10") {
            XCTAssertEqual(texts.filter { $0 == glyph }.count, 1, "\(glyph): \(texts)")
        }
    }

    /// 同じ読みの完全一致の語は重複を除いてファイル順に並べ、上限の件数を超える分を読み飛ばす
    func testExactMatchIndexDeduplicatesAndCapsWordsPerReading() {
        let limit = UserDictionary.maxExactMatchWordsPerReading
        let entries = (0..<(limit + 5)).flatMap { i in
            Array(repeating: UserDictionaryEntry(
                reading: "おなじ", word: "語\(i)", comment: "", exactMatch: true), count: 2)
        }
        let words = UserDictionary.buildExactMatchIndex(entries)["オナジ"] ?? []
        XCTAssertEqual(words, (0..<limit).map { "語\($0)" })

        // 件数が上限未満でも、表記のUTF-8の合計が上限を超える語は読み飛ばす
        let longWord = String(repeating: "あ", count: UserDictionary.maxExactMatchBytesPerReading / 3 / 2)
        let longEntries = ["一", "二", "三"].map {
            UserDictionaryEntry(reading: "ながい", word: $0 + longWord, comment: "", exactMatch: true)
        }
        XCTAssertEqual(UserDictionary.buildExactMatchIndex(longEntries)["ナガイ"]?.count, 1)
    }

    /// 完全一致の語と同じ日付表記を、相対日付の合成経路でも二重に出さず、他の書式は残す
    func testExactWordSharingSynthesizedDateIsShownOnce() throws {
        let state = makeState()
        type("sakiototui", into: state)
        let texts = try XCTUnwrap(requestCandidates(state: state, isSuggest: false)).candidates.map(\.text)
        // 登録から判定までの間に日付が変わると期待値が食い違うため、判定しない
        guard Self.registeredDate == dateAtSetup else { throw XCTSkip("Date changed during the test") }
        XCTAssertEqual(texts.first, dateAtSetup, "\(texts)")
        let trigger = try XCTUnwrap(RelativeDateProvider.triggers.first { $0.reading == "さきおとつい" })
        for dateStr in RelativeDateProvider.generateDateStrings(for: trigger) + [dateAtSetup] {
            XCTAssertEqual(texts.filter { $0 == dateStr }.count, 1, "\(dateStr): \(texts)")
        }
    }

    /// 末尾のnが確定していない [kan] では、サジェストに出るがライブ変換の文字列は置き換えない
    ///
    /// [Space]での変換では先頭に出る
    func testTrailingRomanShowsExactWordWithoutReplacingLiveText() throws {
        let state = makeState()
        type("kan", into: state)
        let suggest = try XCTUnwrap(requestCandidates(state: state, isSuggest: true))
        XCTAssertTrue(suggest.candidates.map(\.text).contains("完全一致語"), "\(suggest.candidates.map(\.text))")
        XCTAssertNotEqual(suggest.liveText, "完全一致語")

        let converted = try XCTUnwrap(requestCandidates(state: state, isSuggest: false))
        XCTAssertEqual(converted.candidates.map(\.text).first, "完全一致語", "\(converted.candidates.map(\.text))")
    }

    /// ライブ変換の確定で完全一致の語を全確定でき、学習せず、確定取消で読みへ戻る
    func testLiveCommitOfExactWordDoesNotLearnAndCanBeUndone() throws {
        let state = makeState()
        type("bann", into: state)
        _ = try XCTUnwrap(requestCandidates(state: state, isSuggest: true))
        state.learningDataNeedsCommit = false

        let commit = state.commitComposition(kind: .commitLive, candidateIndex: 0, committedText: "版")
        XCTAssertEqual(commit.status, .success, commit.errorMessage)
        XCTAssertTrue(state.composingText.value.isEmpty)
        XCTAssertFalse(state.learningDataNeedsCommit)

        let undo = state.undoLastCommit(expectedCommittedText: "版", restoreLiveConversion: false)
        XCTAssertEqual(undo.status, .success, undo.errorMessage)
        XCTAssertEqual(undo.undoLastCommitResult.hiraganaWithCursor.beforeCursosr, "ばん")
        XCTAssertFalse(state.learningDataNeedsCommit)

        // 確定取消をせず保留中の確定を精算しても学習しない
        let settled = makeState()
        type("bann", into: settled)
        _ = try XCTUnwrap(requestCandidates(state: settled, isSuggest: true))
        settled.learningDataNeedsCommit = false
        XCTAssertEqual(
            settled.commitComposition(kind: .commitLive, candidateIndex: 0, committedText: "版").status,
            .success)
        settled.settlePendingCommit()
        XCTAssertFalse(settled.learningDataNeedsCommit)
    }

    /// 文節境界を移動して読みの先頭だけを変換するとき、完全一致の語の確定は右側の読みを残す
    func testClauseBoundaryCommitKeepsRightSideReading() throws {
        let state = makeState()
        type("kannmo", into: state)
        let adjusted = state.adjustClauseBoundary(offset: -1)
        XCTAssertEqual(adjusted.status, .success)
        let texts = adjusted.clauseBoundaryResult.candidates.candidates.map(\.text)
        XCTAssertEqual(texts.first, "完全一致語", "\(texts)")
        let index = 0
        XCTAssertEqual(adjusted.clauseBoundaryResult.candidates.candidates[index].subHiragana, "も")

        let commit = state.commitComposition(
            kind: .commitCandidate, candidateIndex: index, committedText: "完全一致語")
        XCTAssertEqual(commit.status, .success, commit.errorMessage)
        XCTAssertFalse(commit.commitCompositionResult.isFullCommit)
        XCTAssertEqual(state.composingText.value.toHiragana(), "も")
    }
}
