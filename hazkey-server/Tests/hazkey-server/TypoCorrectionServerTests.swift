import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// 実サーバ状態を通してタイポ訂正候補を端から端まで検証する統合テスト
///
/// 実際のHazkeyServerStateに対してローマ字かな入力を1文字ずつ投入し 訂正候補のフラグ付け
/// 打鍵時の時間予算 学習と削除 訂正用セッションの確保 preeditとライブ変換の安定性を確認する
final class TypoCorrectionServerTests: HazkeyTestCase {
    /// 補助辞書を使わずに候補を生成するため 実在しない辞書パスを指す
    override var sandboxEnvironmentOverrides: [String: String] {
        [
            "HAZKEY_ADDRESS_DICTIONARY": "/nonexistent/hazkey-address-dictionary",
            "HAZKEY_ENGINEERING_DICTIONARY": "/nonexistent/hazkey-engineering-dictionary",
        ]
    }

    /// 指定した読みを入力済みの実サーバ状態を作り タイポ訂正の設定を適用する
    ///
    /// 最初の冷えた変換は時間予算を超えることがあるため 通常変換を1回実行して温める
    private func makeState(reading: String, enabled: Bool = true) throws -> HazkeyServerState {
        let state = HazkeyServerState(emojiDictionaryURL: nil)
        state.serverConfig.currentProfile.zenzaiEnable = false
        state.serverConfig.currentProfile.useTypoCorrection = enabled
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in reading {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
        return state
    }

    /// 指定したモードで候補を生成し 候補結果を取り出す
    private func candidates(_ state: HazkeyServerState, suggest: Bool) throws -> Hazkey_Commands_CandidatesResult {
        let response = state.getCandidates(is_suggest: suggest)
        XCTAssertEqual(response.status, .success)
        guard case .candidates(let result)? = response.payload else {
            XCTFail("Expected candidates response")
            return .init()
        }
        return result
    }

    /// 最初のタイポ訂正候補の位置を返す
    private func correctionIndex(
        _ result: Hazkey_Commands_CandidatesResult, file: StaticString = #filePath, line: UInt = #line
    ) -> Int? {
        guard let index = result.candidates.firstIndex(where: \.isTypoCorrection) else {
            XCTFail("No typo correction candidate: \(result.candidates.map(\.text))", file: file, line: line)
            return nil
        }
        return index
    }

    /// 別の接続で読みを入力し 指定した表記の候補を確定して学習させる
    private func learn(_ word: String, romaji: String, shared: HazkeySharedResources) throws {
        let learner = HazkeyServerState(shared: shared)
        defer { learner.close() }
        XCTAssertEqual(learner.createComposingTextInstanse().status, .success)
        for character in romaji {
            XCTAssertEqual(learner.inputChar(inputString: String(character)).status, .success)
        }
        let result = try candidates(learner, suggest: false)
        let index = try XCTUnwrap(
            result.candidates.firstIndex { $0.text == word && $0.subHiragana.isEmpty },
            "\(result.candidates.map(\.text))")
        XCTAssertEqual(learner.completePrefix(candidateIndex: index).status, .success)
    }

    /// タイポ訂正候補がサジェストと通常変換の両モードで最良候補の直後に並ぶことを検証する
    func testCorrectionCandidateFollowsBestCandidateInSuggestAndNormalModes() throws {
        let state = try makeState(reading: "shipppaishita")
        defer { state.close() }

        for suggest in [true, false] {
            let result = try candidates(state, suggest: suggest)
            let index = try XCTUnwrap(correctionIndex(result))
            XCTAssertEqual(index, 1)
            XCTAssertEqual(result.candidates[index].text, "失敗した")
            XCTAssertTrue(result.candidates[index].isTypoCorrection)
        }
    }

    /// 必須のタイポ形状ごとに 最高スコアの訂正が最良候補の直後に提示されることを検証する
    func testBestScoringCorrectionIsOfferedForEachRequiredTypo() throws {
        let cases = [
            ("shippppai", "失敗"), ("su--pa-", "スーパー"), ("su-----pa-", "スーパー"),
            ("arigtou", "ありがとう"), ("argatou", "ありがとう"),
            ("arigatpu", "ありがとう"), ("sayonsra", "さよなら"), ("shitsumkn", "質問"),
            ("kinyoubi", "金曜日"), ("konyaku", "婚約"), ("hanyou", "汎用"),
        ]
        for (romaji, expected) in cases {
            let state = try makeState(reading: romaji)
            defer { state.close() }

            let result = try candidates(state, suggest: false)
            let index = try XCTUnwrap(correctionIndex(result), romaji)
            XCTAssertEqual(index, 1, romaji)
            XCTAssertEqual(result.candidates[index].text, expected, romaji)
        }
    }

    /// 先頭のローマ字に対して 通過する母音補完が全て提示されることを検証する
    func testLeadingRomajiOffersEveryPassingVowelInsertion() throws {
        let cases = [("tkubetsu", "特別"), ("mchigaeru", "見違える"), ("mchigaeru", "間違える")]
        for (romaji, expected) in cases {
            let state = try makeState(reading: romaji)
            defer { state.close() }

            let result = try candidates(state, suggest: false)
            let corrections = result.candidates.filter(\.isTypoCorrection).map(\.text)
            XCTAssertTrue(corrections.contains(expected), "\(romaji): \(corrections)")
            XCTAssertEqual(try XCTUnwrap(correctionIndex(result)), 1, romaji)
        }
    }

    /// 文節境界の調整後も打鍵時の時間予算を無視して接頭辞の訂正を提示することを検証する
    ///
    /// 入力中のサジェストだけが時間予算に従い 通常変換と境界調整は常に訂正を評価する
    func testClauseBoundaryAdjustmentIgnoresTheTypingTimeBudget() throws {
        let scenarios: [(name: String, run: () throws -> Void)] = [
            ("抜けた母音", {
                let typing = try self.makeState(reading: "matgaeru")
                defer { typing.close() }
                for suggest in [true, false] {
                    let result = try self.candidates(typing, suggest: suggest)
                    let corrections = result.candidates.filter(\.isTypoCorrection).map(\.text)
                    XCTAssertTrue(corrections.contains("間違える"), "suggest=\(suggest): \(corrections)")
                    XCTAssertLessThanOrEqual(corrections.count, TypoCorrector.maxVariants)
                }

                let withSuffix = try self.makeState(reading: "matgaeruneko")
                defer { withSuffix.close() }
                let movedLeft = withSuffix.adjustClauseBoundary(offset: -2).clauseBoundaryResult.candidates
                let movedRight = withSuffix.adjustClauseBoundary(offset: 1).clauseBoundaryResult.candidates
                let correction = try XCTUnwrap(
                    movedLeft.candidates.first { $0.isTypoCorrection && $0.text == "間違える" },
                    "\(movedLeft.candidates.map(\.text))")
                XCTAssertEqual(correction.subHiragana, "ねこ")
                XCTAssertTrue(movedRight.candidates.contains(where: \.isTypoCorrection))
            }),
            ("予算0でも境界調整", {
                let state = try self.makeState(reading: "mchigaeruneko")
                defer { state.close() }
                state.typoTimeBudget = .zero
                state.typoEvaluationBudget = .zero
                XCTAssertFalse(
                    try self.candidates(state, suggest: true).candidates.contains(where: \.isTypoCorrection))
                XCTAssertTrue(
                    try self.candidates(state, suggest: false).candidates.contains(where: \.isTypoCorrection))

                let moved = state.adjustClauseBoundary(offset: -2)
                XCTAssertEqual(moved.status, .success)
                let result = moved.clauseBoundaryResult.candidates
                let correction = try XCTUnwrap(
                    result.candidates.first { $0.isTypoCorrection && $0.text == "見違える" },
                    "\(result.candidates.map(\.text))")
                XCTAssertEqual(correction.subHiragana, "ねこ")
                XCTAssertEqual(moved.clauseBoundaryResult.hiragana, "mちがえるねこ")

                let movedRight = state.adjustClauseBoundary(offset: 1)
                XCTAssertTrue(
                    movedRight.clauseBoundaryResult.candidates.candidates.contains(where: \.isTypoCorrection))
            }),
            ("組成の途中のカーソル", {
                let state = try self.makeState(reading: "shippppaineko")
                defer { state.close() }
                let original = state.composingText.value.convertTarget.toHiragana()
                XCTAssertEqual(original, "しっっっぱいねこ")
                let moved = state.adjustClauseBoundary(offset: -2)
                XCTAssertEqual(moved.status, .success)
                XCTAssertEqual(moved.clauseBoundaryResult.hiragana, original)
                let cursorBeforeSelection = state.getHiraganaWithCursor().textWithCursor

                let result = moved.clauseBoundaryResult.candidates
                let index = try XCTUnwrap(self.correctionIndex(result))
                XCTAssertEqual(result.candidates[index].text, "失敗")
                XCTAssertEqual(result.candidates[index].subHiragana, "ねこ")
                XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), original)
                XCTAssertEqual(state.getHiraganaWithCursor().textWithCursor, cursorBeforeSelection)

                XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
                XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "ねこ")
                XCTAssertFalse(try self.candidates(state, suggest: false).candidates.isEmpty)
                XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "ねこ")
            }),
            ("境界の往復", {
                let state = try self.makeState(reading: "shippppaineko")
                defer { state.close() }
                XCTAssertEqual(state.adjustClauseBoundary(offset: -3).status, .success)

                let movedRight = state.adjustClauseBoundary(offset: 1)
                XCTAssertEqual(movedRight.status, .success)
                let result = movedRight.clauseBoundaryResult.candidates
                let index = try XCTUnwrap(self.correctionIndex(result))
                XCTAssertEqual(result.candidates[index].text, "失敗")
                XCTAssertEqual(result.candidates[index].subHiragana, "ねこ")
                XCTAssertEqual(movedRight.clauseBoundaryResult.hiragana, "しっっっぱいねこ")
            }),
            ("接尾辞だけのタイポ", {
                let state = try self.makeState(reading: "nekoshippppai")
                defer { state.close() }

                let result = state.adjustClauseBoundary(offset: -6)
                XCTAssertEqual(result.status, .success)
                XCTAssertEqual(result.clauseBoundaryResult.hiragana, "ねこしっっっぱい")
                XCTAssertFalse(
                    result.clauseBoundaryResult.candidates.candidates.contains(where: \.isTypoCorrection))
            }),
            ("重なる連打の境界調整", {
                let state = try self.makeState(reading: "chaxyaxyaxtuxtuxtutodesu")
                defer { state.close() }
                XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "ちゃゃゃっっっとです")

                let moved = state.adjustClauseBoundary(offset: -2)
                XCTAssertEqual(moved.status, .success)
                let result = moved.clauseBoundaryResult.candidates
                let index = try XCTUnwrap(
                    result.candidates.firstIndex { $0.isTypoCorrection && $0.text == "チャット" },
                    "\(result.candidates.map(\.text))")
                XCTAssertEqual(result.candidates[index].subHiragana, "です")
                XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
                XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "です")

                let roundTrip = try self.makeState(reading: "chaxyaxyatttto")
                defer { roundTrip.close() }
                XCTAssertEqual(roundTrip.adjustClauseBoundary(offset: -1).status, .success)
                let movedRight = roundTrip.adjustClauseBoundary(offset: 1)
                XCTAssertTrue(
                    movedRight.clauseBoundaryResult.candidates.candidates.contains {
                        $0.isTypoCorrection && $0.text == "チャット"
                    },
                    "\(movedRight.clauseBoundaryResult.candidates.candidates.map(\.text))")
            }),
            ("ん の打ち忘れ", {
                let state = try self.makeState(reading: "kinyoubidesu")
                defer { state.close() }
                XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "きにょうびです")

                let result = state.adjustClauseBoundary(offset: -2).clauseBoundaryResult.candidates
                let correction = try XCTUnwrap(
                    result.candidates.first { $0.isTypoCorrection && $0.text == "金曜日" },
                    "\(result.candidates.map(\.text))")
                XCTAssertEqual(correction.subHiragana, "です")
            }),
            ("事前の変換なしの境界調整", {
                let state = HazkeyServerState(emojiDictionaryURL: nil)
                defer { state.close() }
                state.serverConfig.currentProfile.zenzaiEnable = false
                state.serverConfig.currentProfile.useTypoCorrection = true
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                for character in "shitsumkn" {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.composingText.value.toHiragana(), "しつmkn")

                let atEnd = state.adjustClauseBoundary(offset: 1)
                XCTAssertEqual(atEnd.status, .success)
                XCTAssertEqual(atEnd.clauseBoundaryResult.hiragana, "しつmkん")
                XCTAssertTrue(
                    atEnd.clauseBoundaryResult.candidates.candidates.contains {
                        $0.isTypoCorrection && $0.text == "質問"
                    },
                    "\(atEnd.clauseBoundaryResult.candidates.candidates.map(\.text))")

                XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
                let backToEnd = state.adjustClauseBoundary(offset: 1)
                XCTAssertTrue(
                    backToEnd.clauseBoundaryResult.candidates.candidates.contains {
                        $0.isTypoCorrection && $0.text == "質問"
                    },
                    "\(backToEnd.clauseBoundaryResult.candidates.candidates.map(\.text))")
            }),
            ("先頭文節の確定後", {
                let state = try self.makeState(reading: "kyouhashipppai")
                defer { state.close() }
                let moved = state.adjustClauseBoundary(offset: -5)
                XCTAssertEqual(moved.status, .success)
                let firstClauseIndex = try XCTUnwrap(
                    moved.clauseBoundaryResult.candidates.candidates.firstIndex { $0.text == "今日は" },
                    "\(moved.clauseBoundaryResult.candidates.candidates.map(\.text))")

                XCTAssertEqual(state.completePrefix(candidateIndex: firstClauseIndex).status, .success)
                XCTAssertEqual(state.composingText.value.toHiragana(), "しっっぱい")
                state.typoTimeBudget = .zero
                state.typoEvaluationBudget = .zero
                let remaining = try self.candidates(state, suggest: false)
                let correction = try XCTUnwrap(
                    remaining.candidates.first { $0.isTypoCorrection && $0.text == "失敗" },
                    "\(remaining.candidates.map(\.text))")
                XCTAssertEqual(correction.subHiragana, "")
            }),
            ("複数回の境界移動", {
                let state = try self.makeState(reading: "shitsumonnnnndesu")
                defer { state.close() }

                XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
                XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
                XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
                let landed = state.adjustClauseBoundary(offset: 1)
                XCTAssertEqual(landed.status, .success)
                let correction = try XCTUnwrap(
                    landed.clauseBoundaryResult.candidates.candidates.first {
                        $0.isTypoCorrection && $0.text == "質問"
                    },
                    "\(landed.clauseBoundaryResult.candidates.candidates.map(\.text))")
                XCTAssertEqual(correction.subHiragana, "です")
            }),
            ("末尾の残留ローマ字", {
                let cases: [(romaji: String, expected: String)] = [
                    ("shippaishit", "失敗した"),
                    ("arigatp", "ありがと"),
                    ("nihong", "日本"),
                ]
                for (romaji, expected) in cases {
                    let state = HazkeyServerState(emojiDictionaryURL: nil)
                    defer { state.close() }
                    state.serverConfig.currentProfile.zenzaiEnable = false
                    state.serverConfig.currentProfile.useTypoCorrection = true
                    XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                    for character in romaji {
                        XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                    }

                    let suggestResult = try self.candidates(state, suggest: true)
                    let normalResult = try self.candidates(state, suggest: false)
                    XCTAssertFalse(
                        suggestResult.candidates.contains(where: \.isTypoCorrection),
                        "\(romaji) suggest: \(suggestResult.candidates.map(\.text))")
                    XCTAssertTrue(
                        normalResult.candidates.contains { $0.isTypoCorrection && $0.text == expected },
                        "\(romaji) normal: \(normalResult.candidates.map(\.text))")
                }
            }),
        ]
        for scenario in scenarios {
            try scenario.run()
        }

        let trailingCases: [(romaji: String, offset: Int, expected: String, suffix: String)] = [
            ("arigatpdesu", -2, "ありがと", "です"),
            ("ohaypgozaimasu", -5, "おはよ", "ございます"),
            ("nihongha", -1, "日本", "は"),
            ("nihonsdesu", -2, "日本", "です"),
            ("arigatgozaimasu", -5, "ありがと", "ございます"),
        ]
        for testCase in trailingCases {
            let state = try makeState(reading: testCase.romaji)
            defer { state.close() }
            let moved = state.adjustClauseBoundary(offset: testCase.offset)
            XCTAssertEqual(moved.status, .success, testCase.romaji)
            let result = moved.clauseBoundaryResult.candidates
            let correction = try XCTUnwrap(
                result.candidates.first { $0.isTypoCorrection && $0.text == testCase.expected },
                "\(testCase.romaji): \(result.candidates.map { "\($0.text)(typo=\($0.isTypoCorrection),sub=\($0.subHiragana))" })")
            XCTAssertEqual(correction.subHiragana, testCase.suffix, testCase.romaji)
        }
    }

    /// 訂正候補が組成テキストとライブ変換の表記を書き換えないことを検証する
    func testCorrectionCandidateDoesNotRewritePreeditOrLiveText() throws {
        let state = try makeState(reading: "shipppaishita")
        let baseline = try self.makeState(reading: "shipppaishita", enabled: false)
        defer { state.close() }
        defer { baseline.close() }

        let result = try candidates(state, suggest: true)
        let baselineResult = try candidates(baseline, suggest: true)
        XCTAssertEqual(result.candidates[try XCTUnwrap(correctionIndex(result))].text, "失敗した")
        XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "しっっぱいした")
        let cursorText = state.getHiraganaWithCursor().textWithCursor
        XCTAssertEqual(cursorText.beforeCursosr + cursorText.onCursor + cursorText.afterCursor, "しっっぱいした")
        XCTAssertEqual(result.liveText, baselineResult.liveText)
    }

    /// 設定OFFの状態とトリガーの無い入力では訂正が提示されないことを検証する
    func testDisabledSettingAndTriggerlessInputDoNotOfferCorrection() throws {
        let disabled = try makeState(reading: "shipppaishita", enabled: false)
        let ordinary = try makeState(reading: "henkansuru")
        defer { disabled.close(); ordinary.close() }

        XCTAssertFalse(try candidates(disabled, suggest: true).candidates.contains(where: \.isTypoCorrection))
        XCTAssertFalse(try candidates(ordinary, suggest: true).candidates.contains(where: \.isTypoCorrection))
    }

    /// トリガーの無い母音の入れ替わりが、通常変換・文節境界の調整・サジェストで訂正されることを検証する
    ///
    /// サジェストでは末尾の1箇所だけを試し、打鍵途中の正しい語 (会議を試合 の途中) には訂正を出さない
    ///
    /// ごさしゅう は学習の無い辞書順で「ごサ終」が先頭になるため、入れ替わりを戻した「ください」の部分だけを照合する
    func testVowelTranspositionIsOfferedInConversionAndSuggestions() throws {
        let cases = [
            ("yorosikuonegiasimasu", "よろしくお願いします"),
            ("gosasyuukudasia", "ください"),
        ]
        for (romaji, expectedSuffix) in cases {
            let state = try makeState(reading: romaji)
            defer { state.close() }

            let result = try candidates(state, suggest: false)
            let index = try XCTUnwrap(correctionIndex(result), romaji)
            XCTAssertEqual(index, 1, romaji)
            XCTAssertTrue(result.candidates[index].text.hasSuffix(expectedSuffix), romaji)
        }

        // 打鍵時の時間予算による省略で結果が揺れないよう、サジェストの予算は十分に長くする
        for (romaji, expected) in [("sitekudasia", "してください"), ("kaigiwosia", nil)] {
            let typing = try makeState(reading: romaji)
            defer { typing.close() }
            typing.typoTimeBudget = .seconds(10)
            typing.typoEvaluationBudget = .seconds(10)
            let corrections = try candidates(typing, suggest: true).candidates.filter(\.isTypoCorrection).map(\.text)
            XCTAssertEqual(corrections, expected.map { [$0] } ?? [], romaji)
        }

        // 文節境界を右端から左へ動かしても、区切った前側の読みで入れ替わりを訂正する
        let state = try makeState(reading: "onegiasimasuneko")
        defer { state.close() }
        let moved = state.adjustClauseBoundary(offset: -2)
        XCTAssertEqual(moved.status, .success)
        let result = moved.clauseBoundaryResult.candidates
        let correction = try XCTUnwrap(
            result.candidates.first { $0.isTypoCorrection && $0.text == "お願いします" },
            "\(result.candidates.map(\.text))")
        XCTAssertEqual(correction.subHiragana, "ねこ")
    }

    /// サジェストの押し出しがライブ候補の同一性を保つことを検証する
    ///
    /// サジェスト枠が1件のときはライブ候補だけでは訂正を挿入せず 通常変換では提示する
    func testSuggestionPushoutPreservesLiveCandidateIdentity() throws {
        for limit in [5, 1] {
            let state = try makeState(reading: "shipppaishita")
            let baseline = try self.makeState(reading: "shipppaishita", enabled: false)
            defer { state.close() }
            defer { baseline.close() }
            let mode: Hazkey_Config_Profile.SuggestionListMode =
                limit == 5 ? .suggestionListShowPredictiveResults : .suggestionListShowNormalResults
            for shared in [state, baseline] {
                shared.serverConfig.currentProfile.numSuggestions = Int32(limit)
                shared.serverConfig.currentProfile.suggestionListMode = mode
            }

            let before = try candidates(baseline, suggest: true)
            let result = try candidates(state, suggest: true)
            XCTAssertEqual(before.candidates.count, limit)
            XCTAssertEqual(result.candidates.count, limit)
            XCTAssertEqual(result.liveText, before.liveText)

            if limit == 1 {
                XCTAssertFalse(result.candidates.contains(where: \.isTypoCorrection))
                XCTAssertEqual(result.candidates.map(\.text), before.candidates.map(\.text))
                XCTAssertEqual(result.liveTextIndex, before.liveTextIndex)
                let normal = try candidates(state, suggest: false)
                XCTAssertEqual(normal.candidates[try XCTUnwrap(correctionIndex(normal))].text, "失敗した")
                continue
            }

            XCTAssertNotNil(correctionIndex(result))
            let liveIndex = Int(result.liveTextIndex)
            XCTAssertGreaterThanOrEqual(liveIndex, 0)
            let serverCandidates = try XCTUnwrap(state.currentCandidateList)
            if liveIndex < result.candidates.count {
                XCTAssertEqual(result.candidates[liveIndex].text, result.liveText)
            } else {
                // サジェストの枠が埋まっている場合 ライブ候補はサーバ側の候補リストにだけ残る
                XCTAssertEqual(serverCandidates.count, liveIndex + 1)
                guard case .fromConverter(let liveCandidate) = serverCandidates[liveIndex] else {
                    return XCTFail("server-only live candidate missing from the server list")
                }
                XCTAssertEqual(liveCandidate.text, result.liveText)
            }
            XCTAssertEqual(state.completePrefix(candidateIndex: liveIndex).status, .success)
            XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "")
        }
    }

    /// 複数箇所の連打縮約の訂正がまとめて提示されることを検証する
    func testMultiRunCorrectionsAreOfferedTogether() throws {
        let cases = [
            ("yatttta---man", "ヤッターマン"),
            ("konnnnnnnixyaxyaku", "こんにゃく"),
            ("su--pa---", "スーパー"),
        ]
        for (romaji, expected) in cases {
            let state = try makeState(reading: romaji)
            defer { state.close() }

            let result = try candidates(state, suggest: false)
            let index = try XCTUnwrap(correctionIndex(result), romaji)
            XCTAssertEqual(result.candidates[index].text, expected, romaji)
            XCTAssertTrue(result.candidates[index].isTypoCorrection, romaji)
        }
    }

    /// 訂正候補の確定が訂正後の読みを学習し その学習エントリを削除できることを検証する
    func testCorrectionSelectionLearnsCorrectedReadingAndCanBeDeleted() throws {
        let state = try makeState(reading: "shipppaishita")
        defer { state.close() }
        let result = try candidates(state, suggest: false)
        let index = try XCTUnwrap(correctionIndex(result))

        XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
        XCTAssertTrue(state.composingText.value.convertTarget.isEmpty)
        XCTAssertTrue(state.learningDataNeedsCommit)
        XCTAssertEqual(state.saveLearningData().status, .success)
        let corrected = try state.listLearningEntries(query: "シッパイシタ", offset: 0, limit: 200)
        XCTAssertTrue(corrected.entries.contains { $0.word == "失敗した" })

        let deleteState = HazkeyServerState(shared: state.shared)
        defer { deleteState.close() }
        deleteState.serverConfig.currentProfile.zenzaiEnable = false
        XCTAssertEqual(deleteState.createComposingTextInstanse().status, .success)
        for character in "shipppaishita" {
            XCTAssertEqual(deleteState.inputChar(inputString: String(character)).status, .success)
        }
        let retry = try candidates(deleteState, suggest: false)
        let deletion = deleteState.deleteCandidateLearningData(
            candidateIndex: try XCTUnwrap(correctionIndex(retry)))
        XCTAssertEqual(deletion.status, .success)
        XCTAssertGreaterThan(deletion.deleteCandidateLearningDataResult.deletedCount, 0)
    }

    /// サジェストでは 訂正用セッションが訂正案のある入力に対してだけ確保されることを検証する
    ///
    /// henkansuru にはトリガーも母音の入れ替わりの箇所も無いため 訂正用セッションを確保しない
    func testSuggestionsAllocateCorrectionSessionsOnlyWhenVariantsExist() throws {
        let disabled = try makeState(reading: "shipppaishita", enabled: false)
        defer { disabled.close() }
        let triggerless = try makeState(reading: "henkansuru")
        defer { triggerless.close() }
        let triggered = try makeState(reading: "shipppaishita")

        _ = try candidates(disabled, suggest: true)
        _ = try candidates(triggerless, suggest: true)
        _ = try candidates(triggered, suggest: true)
        XCTAssertEqual(disabled.typoCorrectionSessionCount, 0)
        XCTAssertEqual(triggerless.typoCorrectionSessionCount, 0)
        XCTAssertGreaterThan(triggered.typoCorrectionSessionCount, 0)
        triggered.close()
        XCTAssertEqual(triggered.typoCorrectionSessionCount, 0)
    }

    /// 新しい組成の開始と学習履歴の全消去で訂正用セッションの変換結果も破棄されることを検証する
    func testNewCompositionDiscardsCachedCorrectionLattices() throws {
        // 新しい組成の直後はラティスが冷えて主変換が時間予算を超え得るため 予算は十分に長くする
        let state = try makeState(reading: "shipppaishita")
        defer { state.close() }
        state.typoTimeBudget = .seconds(10)
        state.typoEvaluationBudget = .seconds(10)
        let before = try candidates(state, suggest: false)
        let beforeIndex = try XCTUnwrap(correctionIndex(before))
        XCTAssertEqual(before.candidates[beforeIndex].text, "失敗した")

        try learn("シッパイシタ", romaji: "shippaishita", shared: state.shared)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in "shipppaishita" {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        let after = try candidates(state, suggest: false)
        let afterIndex = try XCTUnwrap(correctionIndex(after))
        XCTAssertEqual(after.candidates[afterIndex].text, "シッパイシタ")

        XCTAssertEqual(state.clearProfileLearningData().status, .success)
        let cleared = try candidates(state, suggest: false)
        let clearedIndex = try XCTUnwrap(correctionIndex(cleared))
        XCTAssertEqual(cleared.candidates[clearedIndex].text, "失敗した")
    }

    /// 打鍵時サジェストの訂正案の評価が時間予算で打ち切られることを検証する
    ///
    /// 1件目を評価した後で予算に達した場合は評価した範囲の訂正だけを提示し
    /// 通常変換は予算を無視する
    func testTypingTimeCorrectionStopsEvaluatingWhenTheEvaluationBudgetIsExhausted() throws {
        let state = try makeState(reading: "shipppaishita", enabled: false)
        defer { state.close() }
        state.serverConfig.currentProfile.useTypoCorrection = true
        state.typoTimeBudget = .seconds(10)
        state.typoEvaluationBudget = .zero

        let exhausted = try candidates(state, suggest: true)
        XCTAssertFalse(exhausted.candidates.contains(where: \.isTypoCorrection))
        XCTAssertEqual(state.typoCorrectionSessionCount, 0)

        let explicitConversion = try candidates(state, suggest: false)
        XCTAssertNotNil(correctionIndex(explicitConversion))

        state.typoEvaluationBudget = .seconds(10)
        XCTAssertNotNil(correctionIndex(try candidates(state, suggest: true)))

        // 評価の途中で予算に達した場合は 評価済みの訂正案だけを提示する
        let midway = try self.makeState(reading: "shipppaishita", enabled: false)
        defer { midway.close() }
        let reading = midway.composingText.value.toHiragana()
        let variants = TypoCorrector.variants(
            of: midway.composingText.value, triggers: TypoCorrector.triggers(in: reading))
        XCTAssertGreaterThanOrEqual(variants.count, 2)
        XCTAssertEqual(variants.first?.reading, "しっぱいした")
        midway.serverConfig.currentProfile.useTypoCorrection = true
        midway.typoTimeBudget = .seconds(10)
        midway.typoEvaluationBudget = .milliseconds(500)
        let origin = ContinuousClock.now
        var elapsed: [Duration] = [.zero, .zero, .seconds(1)]
        midway.typoClock = { origin + (elapsed.count > 1 ? elapsed.removeFirst() : elapsed[0]) }

        let midwayResult = try candidates(midway, suggest: true)
        XCTAssertEqual(midway.typoCorrectionSessionCount, 1)
        XCTAssertEqual(midwayResult.candidates.filter(\.isTypoCorrection).map(\.text), ["失敗した"])
    }

    /// 重なった複数の連打がまとめて訂正され 部分的な訂正が提示されないことを検証する
    func testOverlappingRunsOfferCompleteCorrectionOnly() throws {
        for romaji in ["chaxyaxyaxtuxtuxtuto", "chaxyaxyatttto", "chalyalyaltultultuto"] {
            let state = try makeState(reading: romaji)
            defer { state.close() }
            XCTAssertEqual(state.composingText.value.convertTarget.toHiragana(), "ちゃゃゃっっっと", romaji)

            for suggest in [true, false] {
                let result = try candidates(state, suggest: suggest)
                let corrections = result.candidates.filter(\.isTypoCorrection).map(\.text)
                let index = try XCTUnwrap(correctionIndex(result), "\(romaji) suggest=\(suggest)")
                XCTAssertEqual(index, 1, "\(romaji) suggest=\(suggest)")
                XCTAssertEqual(result.candidates[index].text, "チャット", "\(romaji) suggest=\(suggest)")
                XCTAssertFalse(
                    corrections.contains { $0.contains("ゃ") || $0.contains("っ") || $0.contains("ャャ") || $0.contains("ッッ") },
                    "\(romaji) suggest=\(suggest): \(corrections)")
            }
        }
    }

    /// 最良の訂正より大きく劣る訂正が雑音として並ばないことを検証する
    func testFarWeakerCorrectionsAreNotOffered() throws {
        let state = try makeState(reading: "sayonsra")
        defer { state.close() }
        XCTAssertEqual(
            try candidates(state, suggest: false).candidates.filter(\.isTypoCorrection).map(\.text),
            ["さよなら"])
    }

    /// 正しい語である にゅ にょ の読みには ん を補う訂正が提示されないことを検証する
    func testValidNyaReadingsDoNotOfferMissingNCorrection() throws {
        for romaji in ["kinyuu", "kanyuu", "shinyou", "konnyaku", "nyuuryoku"] {
            let state = try makeState(reading: romaji)
            defer { state.close() }
            let result = try candidates(state, suggest: false)
            XCTAssertFalse(
                result.candidates.contains(where: \.isTypoCorrection),
                "\(romaji): \(result.candidates.filter(\.isTypoCorrection).map(\.text))")
        }
    }

    /// 部分読みの通常候補と同じ表記でも 読み全体を覆う訂正候補が重複排除で消えないことを検証する
    func testPartialReadingCandidateDoesNotSuppressFullReadingTypoCorrection() throws {
        let cases: [(romaji: String, offset: Int, expected: String, suffix: String)] = [
            ("shitsumonnnnndesu", -2, "質問", "です"),
            ("ko-hi--wo", -1, "コーヒー", "を"),
            ("nihonsdesu", -2, "日本", "です"),
        ]
        for testCase in cases {
            let state = try makeState(reading: testCase.romaji)
            defer { state.close() }
            let moved = state.adjustClauseBoundary(offset: testCase.offset)
            XCTAssertEqual(moved.status, .success, testCase.romaji)
            let result = moved.clauseBoundaryResult.candidates
            XCTAssertTrue(
                result.candidates.contains {
                    !$0.isTypoCorrection && $0.text == testCase.expected && $0.subHiragana != testCase.suffix
                },
                "\(testCase.romaji): expected a partial-reading non-typo candidate for \(testCase.expected)")
            let correction = try XCTUnwrap(
                result.candidates.first { $0.isTypoCorrection && $0.text == testCase.expected },
                "\(testCase.romaji): \(result.candidates.map { "\($0.text)(typo=\($0.isTypoCorrection),sub=\($0.subHiragana))" })")
            XCTAssertEqual(correction.subHiragana, testCase.suffix, testCase.romaji)
        }
    }
}
