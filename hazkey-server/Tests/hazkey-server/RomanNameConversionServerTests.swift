import Foundation
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// ローマ字のまま打った英字の名前の変換を、実際の接続セッションで検証する
///
/// 候補の消費数は写しから元の組成へ直すため、確定後に残る読みが欠けたり重複したりしないことを重点的に確かめる
final class RomanNameConversionServerTests: HazkeyTestCase {
    override var sandboxEnvironmentOverrides: [String: String] {
        ["HAZKEY_ROMAN_NAMES": Self.packageRoot.appendingPathComponent("NameDictionary/names.tsv").path]
    }

    override func prepareSandbox() throws {
        // 列は読み、表記、コメント、品詞、完全一致の順 (user_dictionary.tsvの形式)
        try """
            hazkey\tHazkey\t\tnoun
            sh\tSH\t\tnoun
            pu\tme@example.com\t\tnoun\texact
            MyChan\tmy@example.com\t\tnoun\texact

            """.write(
            to: temporaryDirectory.appendingPathComponent("config/hazkey-community/user_dictionary.tsv"),
            atomically: true, encoding: .utf8)
    }

    /// ニューラル変換を使用できる状態の接続セッションを作る
    ///
    /// モデルを指定しないため、変換はニューラル変換なしで行い、日本語と重なる綴りは辞書の点数で判定する
    private func makeState(typing romaji: String = "", enabled: Bool = true) -> HazkeyServerState {
        let state = HazkeyServerState()
        state.serverConfig.zenzaiAvailable = true
        state.serverConfig.zenzaiModelPath = nil
        state.serverConfig.currentProfile.zenzaiEnable = true
        state.serverConfig.currentProfile.useRomanNameConversion = enabled
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        type(romaji, into: state)
        return state
    }

    private func type(_ romaji: String, into state: HazkeyServerState) {
        for character in romaji {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
    }

    private func candidates(_ state: HazkeyServerState, isSuggest: Bool = false) -> Hazkey_Commands_CandidatesResult {
        let response = state.getCandidates(is_suggest: isSuggest)
        XCTAssertEqual(response.status, .success, response.errorMessage)
        return response.candidates
    }

    /// 名前はライブ変換と[Space]の変換の1番目に出る
    func testNamesAppearInLiveTextAndFirstCandidate() {
        for (romaji, expected) in [
            ("kyouhagithubwotukau", "今日はGitHubを使う"), ("nihonlinux", "日本Linux"),
            ("githubyoutube", "GitHubYouTube"), ("esp32", "ESP32"), ("usb3.0", "USB3.0"), ("yahoo", "Yahoo"),
            ("hazkeywotukau", "Hazkeyを使う"), ("yahoowotukau", "Yahooを使う"), ("risc-v", "RISC-V"), ("kyouhawi-fiwotukau", "今日はWi-Fiを使う"),
            ("cdnohouga", "CDの方が"), ("cdnwotukau", "CDNを使う"),
        ] {
            let state = makeState(typing: romaji)
            XCTAssertEqual(candidates(state, isSuggest: true).liveText, expected, romaji)
            XCTAssertEqual(candidates(state).candidates.first?.text, expected, romaji)
        }
    }

    /// 日本語の読みや別の英単語の途中は変換せず、機能が無効の場合と同じ候補になる
    func testOverlappingTextIsUnchanged() {
        for romaji in [
            "yaruzoomoikkiri", "kafedorama", "trust", "online", "watashiha",
        ] {
            XCTAssertEqual(
                candidates(makeState(typing: romaji)), candidates(makeState(typing: romaji, enabled: false)), romaji)
        }
    }

    /// ニューラル変換が無効の場合は、設定が有効でも一覧とユーザ辞書の綴りを変換しない
    func testDisabledNeuralConversionKeepsCandidates() {
        for romaji in ["kyouhagithubwotukau", "hazkeywotukau"] {
            for isSuggest in [true, false] {
                let results = [true, false].map { enabled in
                    let state = makeState(typing: romaji, enabled: enabled)
                    state.serverConfig.currentProfile.zenzaiEnable = false
                    return candidates(state, isSuggest: isSuggest)
                }
                XCTAssertEqual(results[0], results[1], "\(romaji) \(isSuggest)")
            }
        }
    }

    /// モデルの読み込みに失敗した場合は、設定が有効でも名前を変換しない
    func testModelLoadFailureKeepsCandidates() {
        let model = URL(fileURLWithPath: "/nonexistent/roman-name.gguf")
        for isSuggest in [true, false] {
            let results = [true, false].map { enabled in
                let state = makeState(typing: "kyou", enabled: enabled)
                state.serverConfig.zenzaiModelPath = model
                // 読み込みの失敗は、最初の変換の後に分かる
                _ = candidates(state)
                let status = state.converter.zenzStatus
                XCTAssertTrue(status.hasPrefix("load \(model.absoluteString) "), status)
                XCTAssertTrue(state.shared.zenzaiModelLoadFailed)
                type("hagithubwotukau", into: state)
                return candidates(state, isSuggest: isSuggest)
            }
            XCTAssertEqual(results[0], results[1], "\(isSuggest)")
        }
    }

    /// 日本語の語と同じ綴りは日本語を優先し、名前を2番目に出す
    func testHomophoneKeepsJapaneseFirst() {
        let state = makeState(typing: "kimitoau")
        XCTAssertEqual(candidates(state, isSuggest: true).liveText, "君と会う")
        XCTAssertEqual(candidates(state).candidates.prefix(2).map(\.text), ["君と会う", "Kimiと会う"])
    }

    /// [完全一致]を付けた英字の読みの語は、打鍵の全体が読みと一致した時の[Space]の変換のみに出す
    func testExactMatchSpellingAppearsOnlyForWholeReading() {
        let words = ["me@example.com", "my@example.com"]
        func assertAbsent(_ result: Hazkey_Commands_CandidatesResult, _ context: String) {
            for text in [result.liveText] + result.candidates.map(\.text) {
                XCTAssertFalse(words.contains(where: text.contains), "\(context) \(text)")
            }
        }
        /// 1打鍵ごとの入力中の要求に表記が無いことを確かめながら打つ
        func typingState(_ romaji: String) -> HazkeyServerState {
            let state = makeState()
            for character in romaji {
                type(String(character), into: state)
                assertAbsent(candidates(state, isSuggest: true), "\(romaji) \(state.composingText.value.toHiragana())")
            }
            return state
        }

        // 大文字を含む読みと、末尾が[n]の打鍵を含む
        for (romaji, word) in zip(["pu", "mychan"], words) {
            let state = typingState(romaji)
            XCTAssertEqual(candidates(state).candidates.first?.text, word, romaji)
            let reading = state.composingText.value.toHiragana()
            let commit = state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: word)
            XCTAssertEqual(commit.status, .success, "\(romaji) \(commit.errorMessage)")
            XCTAssertTrue(commit.commitCompositionResult.isFullCommit, romaji)
            let undo = state.undoLastCommit(expectedCommittedText: word, restoreLiveConversion: false)
            XCTAssertEqual(undo.status, .success, "\(romaji) \(undo.errorMessage)")
            XCTAssertEqual(state.composingText.value.toHiragana(), reading, romaji)
        }
        for romaji in ["purinta", "kyouhapurin"] {
            assertAbsent(candidates(typingState(romaji)), romaji)
        }
        assertAbsent(candidates(makeState(typing: "pu", enabled: false)), "disabled")
    }

    /// [Backspace]で欠けた綴りは変換せず、打ち直すと変換する
    func testDeletionReturnsToReading() {
        let state = makeState(typing: "github")
        XCTAssertEqual(state.deleteLeft().status, .success)
        XCTAssertFalse(candidates(state, isSuggest: true).liveText.contains("GitHub"))
        type("b", into: state)
        XCTAssertEqual(candidates(state).candidates.first?.text, "GitHub")
    }

    /// 途中へ戻って編集し、元の読みに戻した場合も、最初から打った場合と同じ変換になる
    func testEditingInsideReadingKeepsConversion() {
        for (romaji, cursor, expected) in [
            // 名前の途中と直後 ([nwo]の途中)
            ("githubwotukau", -5, "GitHubを使う"), ("pythonwotukau", -4, "Pythonを使う"),
            // 名前にしない語 ([kafedorama]の[fedora]) の途中
            ("kafedoramawomiru", -4, "カフェドラマを見る"),
        ] {
            let state = makeState(typing: romaji)
            let reading = state.composingText.value.toHiragana()
            XCTAssertEqual(state.moveCursor(offset: cursor).status, .success)
            type("ka", into: state)
            XCTAssertEqual(state.deleteLeft().status, .success)
            XCTAssertEqual(state.moveCursor(offset: -cursor).status, .success)
            XCTAssertEqual(state.composingText.value.toHiragana(), reading, romaji)
            XCTAssertEqual(candidates(state).candidates.first?.text, expected, romaji)
        }
    }

    /// どの候補を確定しても、残る読みが候補の示す残りと一致し、確定取消で変換した時の読みへ戻る
    ///
    /// かなの途中 ([きゃ]の[き]) で切れる候補と、末尾が[n]の入力を含む
    func testCommittingAnyCandidateKeepsRemainingReading() {
        for romaji in ["githubkya", "githubwoyoutube", "nihonlinuxban"] {
            // [Space]の変換は、末尾の未確定の[n]を[ん]に確定する
            let converted = makeState(typing: romaji, enabled: false)
            _ = candidates(converted)
            let reading = converted.composingText.value.toHiragana()
            for (index, candidate) in candidates(makeState(typing: romaji)).candidates.enumerated() {
                let state = makeState(typing: romaji)
                let texts = candidates(state).candidates
                XCTAssertEqual(texts[index].text, candidate.text)
                let context = "\(romaji) \(candidate.text)"
                let commit = state.commitComposition(
                    kind: .commitCandidate, candidateIndex: index, committedText: candidate.text)
                XCTAssertEqual(commit.status, .success, "\(context) \(commit.errorMessage)")
                XCTAssertEqual(state.composingText.value.toHiragana(), candidate.subHiragana, context)
                XCTAssertTrue(reading.hasSuffix(candidate.subHiragana), context)
                guard commit.commitCompositionResult.isFullCommit else { continue }
                let undo = state.undoLastCommit(expectedCommittedText: candidate.text, restoreLiveConversion: false)
                XCTAssertEqual(undo.status, .success, "\(context) \(undo.errorMessage)")
                XCTAssertEqual(state.composingText.value.toHiragana(), reading, context)
            }
        }
    }

    /// 日本語とも読める綴りが名前になった場合も、日本語の読みを途中まで確定できる
    func testJapanesePartialCandidatesRemainWhenNameIsChosen() throws {
        let state = makeState(typing: "asanofiramento")
        let list = candidates(state).candidates
        XCTAssertEqual(list.first?.text, "ASAのフィラメント")
        let index = try XCTUnwrap(list.firstIndex { $0.text == "朝" }, "\(list.map(\.text))")
        XCTAssertEqual(list[index].subHiragana, "のふぃらめんと")
        let commit = state.commitComposition(kind: .commitCandidate, candidateIndex: index, committedText: "朝")
        XCTAssertEqual(commit.status, .success, commit.errorMessage)
        XCTAssertEqual(state.composingText.value.toHiragana(), "のふぃらめんと")
    }

    /// 変換エンジンの辞書に無い名前で始まる場合も、名前を途中で切らずに先頭の文節と名前のみを確定できる。
    /// 助詞で始まる語が辞書で1語の場合も、助詞までを確定できる
    func testNameAtHeadOffersLeadingClause() throws {
        for (typed, text, remaining) in [
            ("atmelsyanoatmegamaikon", "Atmel社の", "あtめがまいこん"),
            ("atmelsyanoatmegamaikon", "Atmel", "しゃのあtめがまいこん"),
            ("atmelnoseihin", "Atmelの", "せいひん"),
            ("githubnosettei", "GitHubの", "せってい"),
            ("githubnope-ji", "GitHubの", "ぺーじ"),
            ("githubwotukau", "GitHubを", "つかう"),
            ("githubdenosiyou", "GitHubでの", "しよう"),
            ("githubnogoriyou", "GitHubの", "ごりよう"),
            ("githubdehanakugitlab", "GitHubではなく", "ぎtぁb"),
        ] {
            let state = makeState(typing: typed)
            let list = candidates(state).candidates
            let index = try XCTUnwrap(list.firstIndex { $0.text == text }, "\(list.map(\.text))")
            XCTAssertEqual(list[index].subHiragana, remaining)
            let commit = state.commitComposition(kind: .commitCandidate, candidateIndex: index, committedText: text)
            XCTAssertEqual(commit.status, .success, commit.errorMessage)
            XCTAssertEqual(state.composingText.value.toHiragana(), remaining)
        }
    }

    /// 文節の境界をかなの途中へ移しても、確定後に右側の読みが残る
    func testClauseBoundaryInsideKanaKeepsRemainingReading() throws {
        let state = makeState(typing: "githubkya")
        let adjusted = state.adjustClauseBoundary(offset: -1)
        XCTAssertEqual(adjusted.status, .success, adjusted.errorMessage)
        let list = adjusted.clauseBoundaryResult.candidates.candidates
        let index = try XCTUnwrap(list.firstIndex { $0.text == "GitHubき" }, "\(list.map(\.text))")
        XCTAssertEqual(list[index].subHiragana, "ゃ")
        let commit = state.commitComposition(kind: .commitCandidate, candidateIndex: index, committedText: "GitHubき")
        XCTAssertEqual(commit.status, .success, commit.errorMessage)
        XCTAssertEqual(state.composingText.value.toHiragana(), "ゃ")
    }

    /// 名前を含む候補の確定は学習しない
    func testNameCandidateIsNotLearned() {
        let state = makeState(typing: "githubwotukau")
        let text = candidates(state).candidates[0].text
        state.learningDataNeedsCommit = false
        XCTAssertEqual(
            state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: text).status, .success)
        state.settlePendingCommit()
        XCTAssertFalse(state.learningDataNeedsCommit)
    }

    /// 誤字訂正を有効にして[Space]で変換し、訂正候補の位置と表記と名前を含むかどうかを返す
    ///
    /// [Space]の変換は誤字訂正の時間予算を使用しないため、結果は時刻に依存しない
    private func typoCorrections(_ state: HazkeyServerState) -> [(index: Int, text: String, containsName: Bool)] {
        state.serverConfig.currentProfile.useTypoCorrection = true
        _ = candidates(state)
        return (state.currentCandidateList ?? []).enumerated().compactMap { index, entry in
            guard case .fromTypoCorrection(let candidate, _, _, let containsName) = entry else { return nil }
            return (index, candidate.text, containsName)
        }
    }

    /// 名前の後の打ち間違いは、名前を保った訂正候補を先頭候補の直後に出す
    func testTypoAfterNameOffersCorrectionWithName() throws {
        let corrections = typoCorrections(makeState(typing: "githubwotkau"))
        let first = try XCTUnwrap(corrections.first, "訂正候補が無い")
        XCTAssertEqual(first.index, 1)
        XCTAssertEqual(first.text, "GitHubを使う", "\(corrections)")
        XCTAssertTrue(first.containsName)
    }

    /// 訂正した読みが日本語とも名前とも読める場合は、両方の訂正候補を出す
    func testTypoCorrectionOffersBothNameAndJapanese() {
        let corrections = typoCorrections(makeState(typing: "suicawotkau"))
        XCTAssertTrue(corrections.contains { $0.text == "Suicaを使う" && $0.containsName }, "\(corrections)")
        XCTAssertTrue(
            corrections.contains { $0.text.hasSuffix("を使う") && !$0.text.contains("Suica") && !$0.containsName },
            "\(corrections)")
    }

    /// 打ち間違いで偶然に名前の綴りができた場合は、日本語の訂正候補を出し、正しく打った名前には訂正候補を出さない
    func testNameMadeByTypoOffersJapaneseCorrection() {
        let corrections = typoCorrections(makeState(typing: "gohantekitounismaseta"))
        XCTAssertTrue(corrections.contains { $0.text.hasSuffix("済ませた") && !$0.containsName }, "\(corrections)")
        XCTAssertTrue(typoCorrections(makeState(typing: "smawotukau")).isEmpty)
    }

    /// 名前の変換が無効の場合は、訂正候補に名前を出さない
    func testTypoCorrectionWithoutNameConversionHasNoName() {
        let corrections = typoCorrections(makeState(typing: "suicawotkau", enabled: false))
        XCTAssertFalse(corrections.isEmpty)
        XCTAssertFalse(corrections.contains { $0.containsName || $0.text.contains("Suica") }, "\(corrections)")
    }

    /// 名前を含む訂正候補の確定は学習しない
    func testTypoCorrectionWithNameIsNotLearned() throws {
        let state = makeState(typing: "githubwotkau")
        let correction = try XCTUnwrap(typoCorrections(state).first { $0.containsName })
        state.learningDataNeedsCommit = false
        XCTAssertEqual(
            state.commitComposition(
                kind: .commitCandidate, candidateIndex: correction.index, committedText: correction.text
            ).status, .success)
        state.settlePendingCommit()
        XCTAssertFalse(state.learningDataNeedsCommit)
    }

    /// 固定中の表記を返す
    private func reportedPin(_ state: HazkeyServerState) -> String {
        state.getHiraganaWithCursor().textWithCursor.pinnedText
    }

    /// ライブ変換の候補を固定し、固定する前のライブ変換の表記を返す
    @discardableResult
    private func pinLiveCandidate(_ state: HazkeyServerState) -> String {
        let suggested = candidates(state, isSuggest: true)
        let response = state.acceptPrediction(candidateIndex: Int(suggested.liveTextIndex))
        XCTAssertEqual(response.status, .success, "\(suggested.liveText) \(response.errorMessage)")
        XCTAssertEqual(response.acceptPredictionResult.outcome, .pinned, suggested.liveText)
        return suggested.liveText
    }

    /// 組成の入力要素と読みが、固定せずに同じ打鍵をした場合と等しいことを検証する
    ///
    /// [afterConversion]がtrueの場合は、[Space]の変換で末尾に区切りが入った組成と比較する
    private func assertSameComposition(
        _ state: HazkeyServerState, typing romaji: String, afterConversion: Bool = false
    ) {
        let reference = makeState(typing: romaji)
        if afterConversion { _ = candidates(reference) }
        let expected = reference.composingText.value
        // 入力テーブルの名前は接続セッションごとに異なるため、打鍵と直接入力かどうかを比較する
        func keys(_ text: ComposingText) -> [String] {
            text.input.map { "\($0.piece) \($0.inputStyle == .direct)" }
        }
        XCTAssertEqual(keys(state.composingText.value), keys(expected), romaji)
        XCTAssertEqual(state.composingText.value.convertTarget, expected.convertTarget, romaji)
    }

    /// 名前を含む候補を固定すると名前は英字のまま残り、続きに打った名前も変換する
    func testPinningNameCandidateKeepsPinAndConvertsFollowingName() {
        let state = makeState(typing: "cadencenoorcadde")
        let pinned = pinLiveCandidate(state)
        XCTAssertEqual(state.composingText.value.toHiragana(), "CadenceのOrCADで")
        XCTAssertEqual(reportedPin(state), pinned)

        type("pspicewotukau", into: state)
        let tail = makeState(typing: "pspicewotukau").composingText.value.toHiragana()
        XCTAssertEqual(state.composingText.value.toHiragana(), "CadenceのOrCADで" + tail)
        XCTAssertEqual(reportedPin(state), pinned)
        let live = candidates(state, isSuggest: true).liveText
        XCTAssertTrue(live.hasSuffix("PSpiceを使う"), live)
    }

    /// 2回固定して1段ずつ解除すると、後の段の名前から順に打鍵へ戻る ([nihonlinux]は名前の前に区切りが入る)
    func testUnpinRestoresPinnedNamesOneStageAtATime() {
        let state = makeState(typing: "githubwotukau")
        let first = pinLiveCandidate(state)
        let firstReading = state.composingText.value.toHiragana()
        type("nihonlinux", into: state)
        let second = pinLiveCandidate(state)
        XCTAssertEqual(state.composingText.value.toHiragana(), firstReading + "にほんLinux")
        XCTAssertEqual(reportedPin(state), second)

        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(state), first)
        XCTAssertEqual(
            state.composingText.value.toHiragana(),
            firstReading + makeState(typing: "nihonlinux").composingText.value.toHiragana())
        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(state), "")
        assertSameComposition(state, typing: "githubwotukaunihonlinux")
    }

    /// 先頭の文節だけの候補を固定すると、範囲外の名前は打鍵のまま残る
    func testPinningLeadingClauseKeepsFollowingNameAsTyped() throws {
        let typed = "githubdehanakugitlab"
        let state = makeState(typing: typed)
        let list = candidates(state).candidates
        let index = try XCTUnwrap(list.firstIndex { $0.text == "GitHubではなく" }, "\(list.map(\.text))")
        XCTAssertEqual(state.acceptPrediction(candidateIndex: index).status, .success)
        XCTAssertEqual(state.composingText.value.toHiragana(), "GitHubではなく" + list[index].subHiragana)
        XCTAssertEqual(reportedPin(state), "GitHubではなく")
        let live = candidates(state, isSuggest: true).liveText
        XCTAssertTrue(live.hasSuffix("GitLab"), live)

        XCTAssertEqual(state.unpinCandidate().status, .success)
        assertSameComposition(state, typing: typed, afterConversion: true)
    }

    /// 名前の末尾の[n]はそのまま固定し、名前の後の確定前の[n]は[ん]に確定して固定する
    func testPinningNameCandidateWithTrailingN() {
        let python = makeState(typing: "python")
        XCTAssertTrue(python.composingText.value.toHiragana().hasSuffix("n"))
        pinLiveCandidate(python)
        XCTAssertEqual(python.composingText.value.toHiragana(), "Python")
        XCTAssertEqual(reportedPin(python), "Python")
        XCTAssertEqual(python.unpinCandidate().status, .success)
        assertSameComposition(python, typing: "python")

        let state = makeState(typing: "githubnohon")
        XCTAssertTrue(state.composingText.value.toHiragana().hasSuffix("n"))
        pinLiveCandidate(state)
        XCTAssertEqual(state.composingText.value.toHiragana(), "GitHubのほん")
        XCTAssertEqual(
            reportedPin(state), candidates(makeState(typing: "githubnohonn"), isSuggest: true).liveText)
    }

    /// 固定した名前を含む確定は学習せず、確定取消で戻った固定を解除すると元の打鍵へ戻る
    func testPinnedNameCommitIsNotLearnedAndUndoRestoresKeys() {
        let typed = "githubwotukau"
        /// 固定した後の[Space]の変換の1番目を確定し、確定した表記を返す
        func commitPinned(_ state: HazkeyServerState) -> String {
            let text = candidates(state).candidates.first?.text ?? ""
            // 名前の候補ではなく通常の変換の候補のため、固定の記録が無ければ学習する
            if case .fromConverter? = state.currentCandidateList?.first {} else {
                XCTFail("通常の変換の候補ではない \(text)")
            }
            state.learningDataNeedsCommit = false
            let commit = state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: text)
            XCTAssertEqual(commit.status, .success, commit.errorMessage)
            XCTAssertTrue(commit.commitCompositionResult.isFullCommit)
            return text
        }
        let state = makeState(typing: typed)
        let pinned = pinLiveCandidate(state)
        let text = commitPinned(state)
        let undo = state.undoLastCommit(expectedCommittedText: text, restoreLiveConversion: false)
        XCTAssertEqual(undo.status, .success, undo.errorMessage)
        XCTAssertEqual(reportedPin(state), pinned)

        // 確定取消の後の確定も学習しない
        _ = commitPinned(state)
        state.settlePendingCommit()
        XCTAssertFalse(state.learningDataNeedsCommit)

        let unpinned = makeState(typing: typed)
        pinLiveCandidate(unpinned)
        let second = commitPinned(unpinned)
        XCTAssertEqual(
            unpinned.undoLastCommit(expectedCommittedText: second, restoreLiveConversion: false).status, .success)
        XCTAssertEqual(unpinned.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(unpinned), "")
        assertSameComposition(unpinned, typing: typed, afterConversion: true)
    }

    /// 固定した名前が部分確定や[BackSpace]で組成から無くなった後の確定は学習する
    func testCommitAfterPinnedNameIsGoneIsLearned() throws {
        func assertLearnsNextCommit(_ state: HazkeyServerState, line: UInt = #line) {
            let text = candidates(state).candidates.first?.text ?? ""
            state.learningDataNeedsCommit = false
            XCTAssertEqual(
                state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: text).status,
                .success, line: line)
            state.settlePendingCommit()
            XCTAssertTrue(state.learningDataNeedsCommit, text, line: line)
        }
        let committed = makeState(typing: "githubwotukau")
        pinLiveCandidate(committed)
        type("kyouhaharedesu", into: committed)
        let list = candidates(committed).candidates
        let index = try XCTUnwrap(
            list.firstIndex { $0.text.hasPrefix("GitHub") && !$0.subHiragana.isEmpty },
            "\(list.map { "\($0.text)/\($0.subHiragana)" })")
        XCTAssertEqual(
            committed.commitComposition(
                kind: .commitCandidate, candidateIndex: index, committedText: list[index].text
            ).status, .success)
        XCTAssertFalse(committed.composingText.value.isEmpty)
        assertLearnsNextCommit(committed)

        let deleted = makeState(typing: "kyouhagithub")
        pinLiveCandidate(deleted)
        for _ in "GitHub" { _ = deleted.deleteLeft() }
        XCTAssertEqual(deleted.composingText.value.toHiragana(), "きょうは")
        assertLearnsNextCommit(deleted)
    }
}
