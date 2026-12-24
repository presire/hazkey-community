import XCTest
import KanaKanjiConverterModule

@testable import hazkey_server

/// 候補の固定と解除の統合テスト (upstream ad714fe / #357を拡張)
///
/// モデルを読み込まずに固定の状態のみを検証する
/// 固定した表記が続きの変換で保たれるかは、実モデルが必要なため対象外とする
///
/// 環境の辞書がライブ予測結果を生成するかどうかに依存しないよう、
/// 予測候補は`currentCandidateList`へ合成的に注入する
final class AcceptPredictionTests: HazkeyTestCase {
    private func makePredictionCandidate(text: String, ruby: String, count: Int? = nil) -> Candidate {
        Candidate(
            text: text,
            value: 0,
            composingCount: .surfaceCount(count ?? text.count),
            lastMid: MIDData.一般.mid,
            data: [
                .init(word: text, ruby: ruby, cid: CIDData.固有名詞.cid, mid: MIDData.一般.mid, value: 0)
            ]
        )
    }

    private func makeStateWithInput(_ reading: String) throws -> HazkeyServerState {
        let state = HazkeyServerState()
        state.serverConfig.zenzaiAvailable = true
        state.serverConfig.zenzaiModelPath = nil
        state.serverConfig.currentProfile.zenzaiEnable = true
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in reading {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        XCTAssertEqual(state.getCandidates(is_suggest: true).status, .success)
        return state
    }

    func testAcceptPredictionGrowsComposingTextWithoutCommitting() throws {
        let state = try makeStateWithInput("よろし")

        // 入力済みのruby（"よろし" + "くおねがいします") を拡張する
        // 合成予測候補を注入する
        state.currentCandidateList?.append(
            .fromConverter(
                makePredictionCandidate(text: "よろしくお願いします", ruby: "ヨロシクオネガイシマス")))
        let predictionIndex = try XCTUnwrap(state.currentCandidateList?.indices.last)

        XCTAssertEqual(state.acceptPrediction(candidateIndex: predictionIndex).status, .success)

        // 組成を受入候補のruby全体まで拡張し、候補リストを無効化する
        // この時点で候補インデックスは古くなっている
        XCTAssertEqual(
            state.composingText.value.convertTarget.toHiragana(), "よろしくおねがいします")
        XCTAssertNil(state.currentCandidateList)
    }

    private func pin(_ text: String, ruby: String, in state: HazkeyServerState) -> Hazkey_ResponseEnvelope {
        state.currentCandidateList = [.fromConverter(makePredictionCandidate(text: text, ruby: ruby))]
        return state.acceptPrediction(candidateIndex: 0)
    }

    private func type(_ text: String, into state: HazkeyServerState) {
        for character in text {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
    }

    private func reportedPin(_ state: HazkeyServerState) -> String {
        state.getHiraganaWithCursor().textWithCursor.pinnedText
    }

    func testPinsCandidateWithinReadingAndKeepsItWhileTyping() throws {
        let state = try makeStateWithInput("かいぎしつ")
        let response = pin("会議", ruby: "カイギ", in: state)
        XCTAssertEqual(response.status, .success)
        XCTAssertEqual(response.acceptPredictionResult.outcome, .pinned)
        XCTAssertEqual(state.composingText.value.convertTarget, "かいぎしつ")
        XCTAssertEqual(reportedPin(state), "会議")

        type("で", into: state)
        XCTAssertEqual(state.getCandidates(is_suggest: true).status, .success)
        XCTAssertEqual(reportedPin(state), "会議")

        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(state), "")
        XCTAssertEqual(state.composingText.value.convertTarget, "かいぎしつで")
    }

    /// 続きの部分候補が、入力中は候補数の上限内で今の候補の後ろに付き、確定後は残りの変換へ続くことを検証する
    func testAddsPartialCandidatesOfRemainingReadingAfterPin() throws {
        let state = try makeStateWithInput("かいぎしつ")
        // 固定を変換に反映させるため、存在しないモデルを指定して辞書の変換へ切り替える
        state.serverConfig.zenzaiModelPath = URL(fileURLWithPath: "/nonexistent/pinned-partial.gguf")
        state.serverConfig.currentProfile.numSuggestions = 3
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)

        let suggested = state.getCandidates(is_suggest: true).candidates
        XCTAssertLessThanOrEqual(suggested.candidates.count, 3)
        XCTAssertEqual(suggested.liveText, "会議室")

        type("で", into: state)
        let converted = state.getCandidates(is_suggest: false).candidates.candidates
        XCTAssertTrue(converted.allSatisfy { $0.text.hasPrefix("会議") }, "\(converted.map(\.text))")
        let partial = try XCTUnwrap(converted.firstIndex { $0.text == "会議質" && $0.subHiragana == "で" })
        let whole = try XCTUnwrap(converted.firstIndex { $0.subHiragana.isEmpty })
        XCTAssertLessThan(whole, partial)

        XCTAssertEqual(state.completePrefix(candidateIndex: partial).status, .success)
        XCTAssertEqual(state.composingText.value.convertTarget, "で")
        XCTAssertEqual(reportedPin(state), "")
    }

    func testRejectsUnpinnableCandidatesWithReason() throws {
        let state = try makeStateWithInput("かいぎ")
        XCTAssertEqual(
            pin("ｶｲｷﾞ", ruby: "カイギ", in: state).acceptPredictionResult.outcome, .notPinnable)
        XCTAssertEqual(
            pin("機械", ruby: "キカイ", in: state).acceptPredictionResult.outcome, .notPinnable)
        state.currentCandidateList = [.fromEmoji(word: "🎉", composingCount: .surfaceCount(3))]
        XCTAssertEqual(
            state.acceptPrediction(candidateIndex: 0).acceptPredictionResult.outcome, .notPinnable)

        state.serverConfig.currentProfile.zenzaiEnable = false
        let disabled = pin("会議", ruby: "カイギ", in: state)
        XCTAssertEqual(disabled.status, .failed)
        XCTAssertEqual(disabled.acceptPredictionResult.outcome, .neuralConversionDisabled)
        XCTAssertNotNil(state.currentCandidateList)
    }

    func testEditingPinnedReadingReleasesPinWithoutRevival() throws {
        let state = try makeStateWithInput("かいぎ")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
        XCTAssertEqual(state.deleteLeft().status, .success)
        type("ぎ", into: state)
        XCTAssertEqual(state.composingText.value.convertTarget, "かいぎ")
        XCTAssertEqual(reportedPin(state), "")
    }

    func testUnpinRemovesOneStageAtATime() throws {
        let state = try makeStateWithInput("かいぎしつ")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
        XCTAssertEqual(pin("会議室", ruby: "カイギシツ", in: state).status, .success)
        XCTAssertEqual(reportedPin(state), "会議室")

        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(state), "会議")
        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(state), "")
        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(state.composingText.value.convertTarget, "かいぎしつ")
    }

    func testDeletingIntoLaterStageReturnsToEarlierStageWithoutRevival() throws {
        let state = try makeStateWithInput("かいぎしつ")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
        XCTAssertEqual(pin("会議室", ruby: "カイギシツ", in: state).status, .success)
        XCTAssertEqual(state.deleteLeft().status, .success)
        XCTAssertEqual(reportedPin(state), "会議")
        type("つ", into: state)
        XCTAssertEqual(state.composingText.value.convertTarget, "かいぎしつ")
        XCTAssertEqual(reportedPin(state), "会議")
    }

    func testClauseBoundaryReleasesOnlyStagesBeyondBoundary() throws {
        let state = try makeStateWithInput("かいぎしつ")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
        XCTAssertEqual(pin("会議室", ruby: "カイギシツ", in: state).status, .success)
        XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
        XCTAssertEqual(reportedPin(state), "会議")
        XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
        XCTAssertEqual(reportedPin(state), "会議")
        XCTAssertEqual(state.adjustClauseBoundary(offset: -1).status, .success)
        XCTAssertEqual(reportedPin(state), "")
    }

    func testDisablingNeuralConversionReleasesPinWithoutRevival() throws {
        let state = try makeStateWithInput("かいぎ")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
        state.serverConfig.currentProfile.zenzaiEnable = false
        XCTAssertEqual(reportedPin(state), "")
        XCTAssertEqual(state.getCandidates(is_suggest: true).status, .success)
        state.serverConfig.currentProfile.zenzaiEnable = true
        XCTAssertEqual(reportedPin(state), "")
    }

    func testPartialCommitReleasesAllStagesAndUndoOfFullCommitKeepsThem() throws {
        let partial = try makeStateWithInput("かいかい")
        XCTAssertEqual(pin("会", ruby: "カイ", in: partial).status, .success)
        XCTAssertEqual(pin("会会", ruby: "カイカイ", in: partial).status, .success)
        partial.currentCandidateList = [
            .fromConverter(makePredictionCandidate(text: "会", ruby: "カイ", count: 2))
        ]
        XCTAssertEqual(partial.completePrefix(candidateIndex: 0).status, .success)
        XCTAssertEqual(partial.composingText.value.convertTarget, "かい")
        XCTAssertEqual(reportedPin(partial), "")

        let full = try makeStateWithInput("かいぎしつ")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: full).status, .success)
        XCTAssertEqual(pin("会議室", ruby: "カイギシツ", in: full).status, .success)
        let commit = full.commitComposition(kind: .commitRaw, candidateIndex: -1, committedText: "会議室")
        XCTAssertTrue(commit.commitCompositionResult.isFullCommit)
        XCTAssertEqual(
            full.undoLastCommit(expectedCommittedText: "会議室", restoreLiveConversion: false).status, .success)
        XCTAssertEqual(reportedPin(full), "会議室")
        XCTAssertEqual(full.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(full), "会議")
    }

    /// サジェストのライブ変換の候補の位置を返す
    private func liveIndex(of state: HazkeyServerState) throws -> (Int, String) {
        let suggested = state.getCandidates(is_suggest: true).candidates
        let index = Int(suggested.liveTextIndex)
        XCTAssertGreaterThanOrEqual(index, 0, "live conversion candidate is missing")
        return (try XCTUnwrap(index >= 0 ? index : nil), suggested.liveText)
    }

    func testPinningLiveCandidateResolvesTrailingN() throws {
        let state = try makeStateWithInput("かいけn")
        XCTAssertEqual(state.composingText.value.toHiragana(), "かいけn")
        let (index, _) = try liveIndex(of: state)

        let response = state.acceptPrediction(candidateIndex: index)
        XCTAssertEqual(response.status, .success)
        XCTAssertEqual(response.acceptPredictionResult.outcome, .pinned)
        XCTAssertEqual(state.composingText.value.toHiragana(), "かいけん")
        XCTAssertNil(state.currentCandidateList)
        let resolved = try makeStateWithInput("かいけん")
        XCTAssertEqual(reportedPin(state), try liveIndex(of: resolved).1)
    }

    func testPinningLiveCandidateWithTrailingNExtendsExistingPin() throws {
        let state = try makeStateWithInput("かいぎ")
        // 固定を変換に反映させるため、存在しないモデルを指定して辞書の変換へ切り替える
        state.serverConfig.zenzaiModelPath = URL(fileURLWithPath: "/nonexistent/pinned-n.gguf")
        XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
        type("かいけn", into: state)
        let (index, _) = try liveIndex(of: state)

        XCTAssertEqual(state.acceptPrediction(candidateIndex: index).status, .success)
        XCTAssertEqual(state.composingText.value.toHiragana(), "かいぎかいけん")
        XCTAssertTrue(reportedPin(state).hasPrefix("会議"), reportedPin(state))
        XCTAssertNotEqual(reportedPin(state), "会議")
        XCTAssertEqual(state.unpinCandidate().status, .success)
        XCTAssertEqual(reportedPin(state), "会議")
    }

    func testRejectsPendingRomanInputOtherThanLiveTrailingN() throws {
        // 末尾が他の打ちかけのローマ字の場合
        let s = try makeStateWithInput("かいs")
        let (index, _) = try liveIndex(of: s)
        XCTAssertEqual(s.acceptPrediction(candidateIndex: index).acceptPredictionResult.outcome, .notPinnable)
        XCTAssertEqual(s.composingText.value.toHiragana(), "かいs")

        // ライブ変換以外の[n]を含む候補を選択した場合
        let n = try makeStateWithInput("かいけn")
        // 既定の件数では、ライブ変換以外の[n]を含む候補が一覧に入らない
        n.serverConfig.currentProfile.numSuggestions = 10
        let (live, _) = try liveIndex(of: n)
        let others = try XCTUnwrap(n.currentCandidateList).enumerated().filter { offset, entry in
            guard offset != live, case .fromConverter(let candidate) = entry else { return false }
            return candidate.data.map(\.ruby).joined().contains("n")
        }
        XCTAssertFalse(others.isEmpty, "no other candidate keeps the pending n")
        for (offset, _) in others {
            XCTAssertEqual(
                n.acceptPrediction(candidateIndex: offset).acceptPredictionResult.outcome, .notPinnable)
            XCTAssertEqual(n.composingText.value.toHiragana(), "かいけn")
        }
    }

    func testRestoresStateWhenResolvedLiveCandidateIsUnavailable() throws {
        func makePinnedState() throws -> HazkeyServerState {
            let state = try makeStateWithInput("かいぎ")
            // 固定を変換に反映させるため、存在しないモデルを指定して辞書の変換へ切り替える
            state.serverConfig.zenzaiModelPath = URL(fileURLWithPath: "/nonexistent/pinned-n.gguf")
            XCTAssertEqual(pin("会議", ruby: "カイギ", in: state).status, .success)
            type("かいけn", into: state)
            return state
        }
        let state = try makePinnedState()
        let (index, _) = try liveIndex(of: state)
        let composing = state.composingText.value
        let candidates = try XCTUnwrap(state.currentCandidateList).map(\.surfaceText)
        let mode = state.serverConfig.currentProfile.autoConvertMode
        state.serverConfig.currentProfile.autoConvertMode = .autoConvertDisabled

        let response = state.acceptPrediction(candidateIndex: index)
        XCTAssertEqual(response.status, .failed)
        XCTAssertEqual(response.acceptPredictionResult.outcome, .notPinnable)
        XCTAssertEqual(state.composingText.value, composing)
        XCTAssertEqual(state.currentCandidateList?.map(\.surfaceText), candidates)
        XCTAssertEqual(reportedPin(state), "会議")

        // 続きの入力は、固定に失敗していない場合と同じ結果になる
        state.serverConfig.currentProfile.autoConvertMode = mode
        let untouched = try makePinnedState()
        for s in [state, untouched] { type("a", into: s) }
        XCTAssertEqual(
            state.getCandidates(is_suggest: true).candidates,
            untouched.getCandidates(is_suggest: true).candidates)
    }

    func testRestoresStateWhenSeparatorExceedsInputLimit() throws {
        let state = try makeStateWithInput("かいけn")
        // 先頭を表示されない入力要素で上限まで埋める
        let input = state.composingText.value.input
        var filled = ComposingText()
        filled.insertAtCursorPosition(
            Array(
                repeating: .init(piece: .compositionSeparator, inputStyle: .direct),
                count: HazkeyServerState.maxComposingInputElements - input.count) + input)
        XCTAssertEqual(filled.input.count, HazkeyServerState.maxComposingInputElements)
        XCTAssertEqual(filled.toHiragana(), "かいけn")
        state.composingText.value = filled
        let (index, _) = try liveIndex(of: state)
        let candidates = try XCTUnwrap(state.currentCandidateList).map(\.surfaceText)

        let response = state.acceptPrediction(candidateIndex: index)
        XCTAssertEqual(response.status, .failed)
        XCTAssertTrue(response.errorMessage.contains("inputs"), response.errorMessage)
        XCTAssertEqual(state.composingText.value, filled)
        XCTAssertEqual(state.currentCandidateList?.map(\.surfaceText), candidates)
    }

    func testPinnedCompositionIgnoresMinimumLengthForLiveConversion() throws {
        let state = try makeStateWithInput("かい")
        state.serverConfig.currentProfile.autoConvertMode = .autoConvertForMultipleChars
        state.serverConfig.currentProfile.autoConvertMinChars = 5
        XCTAssertEqual(state.getCandidates(is_suggest: true).candidates.liveText, "")
        XCTAssertEqual(pin("会", ruby: "カイ", in: state).status, .success)
        XCTAssertNotEqual(state.getCandidates(is_suggest: true).candidates.liveText, "")
    }

    func testAcceptPredictionRejectsUnknownIndex() throws {
        let state = try makeStateWithInput("よろし")
        XCTAssertEqual(state.acceptPrediction(candidateIndex: 9999).status, .failed)
    }
}
