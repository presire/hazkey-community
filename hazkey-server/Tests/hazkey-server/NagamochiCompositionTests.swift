import Foundation
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// 実モデルなしで訂正履歴の記録先を作り、記録する内容を受け取る
///
/// 変換は偽のモデルを読み込まないよう、ニューラル変換を無効にして行い、確定と記録の間のみ有効にする
final class NagamochiRecorderStub {
    private(set) var batches: [NagamochiComposition.Batch] = []
    private let shared: HazkeySharedResources

    init(_ shared: HazkeySharedResources, directory: URL) throws {
        self.shared = shared
        let model = directory.appendingPathComponent("fake-model.gguf")
        try Data("fake".utf8).write(to: model)
        shared.serverConfig.zenzaiAvailable = true
        shared.serverConfig.zenzaiModelPath = model
        shared.nagamochiHistoryRecorder = { [weak self] batch, _ in
            self?.batches.append(batch)
            return true
        }
    }

    func setZenzaiEnabled(_ enabled: Bool) {
        shared.serverConfig.currentProfile.zenzaiEnable = enabled
    }

    /// 記録した内容を1件ずつ文字列にする
    var records: [[String]] {
        batches.map { batch in
            batch.records.map {
                switch $0 {
                case .confirmation(let surface): "確定:\(surface)"
                case .correction(let reading, let surface): "訂正:\(reading)>\(surface)"
                }
            }
        }
    }
}

/// 変換エンジンの候補を模した候補を作る
func syntheticCandidate(
    _ text: String, _ ruby: String, count: Int, metadata: DicdataElementMetadata = .empty
) -> Candidate {
    Candidate(
        text: text, value: 0, composingCount: .surfaceCount(count), lastMid: MIDData.一般.mid,
        data: [
            .init(
                word: text, ruby: ruby, cid: CIDData.一般名詞.cid, mid: MIDData.一般.mid, value: 0,
                metadata: metadata)
        ])
}

final class NagamochiCompositionTests: HazkeyTestCase {
    private func makeComposition(original: NagamochiComposition.Original? = nil) -> NagamochiComposition {
        .init(
            destination: .init(
                memoryDirectory: temporaryDirectory, modelURL: temporaryDirectory, historyGeneration: 0),
            options: HazkeyServerConfig().genBaseConvertRequestOptions(), original: original)
    }

    private func records(_ batch: NagamochiComposition.Batch) -> [String] {
        batch.records.map {
            switch $0 {
            case .confirmation(let surface): "確定:\(surface)"
            case .correction(let reading, let surface): "訂正:\(reading)>\(surface)"
            }
        }
    }

    // MARK: 記録する内容のまとめ方

    func testPartialCorrectionBecomesSingleCorrectionWithChangedTerms() {
        let unchanged = ZenzaiCheckpointTerm(reading: "てんき", surface: "天気")
        let changed = ZenzaiCheckpointTerm(reading: "きょうは", surface: "京は")
        var composition = makeComposition(
            original: .init(reading: "きょうはてんき", surface: "今日は天気", terms: [unchanged]))
        composition.append(
            .init(reading: "きょうは", surface: "京は", correctionReading: "キョウハ", terms: [changed]),
            explicitSelection: true)
        composition.append(.init(reading: "てんき", surface: "天気", terms: [unchanged]), explicitSelection: true)

        let batch = composition.batch()
        XCTAssertEqual(records(batch), ["訂正:きょうはてんき>京は天気"])
        XCTAssertEqual(batch.correctionTerms, [0: [changed]])
    }

    func testUnchangedPartsAreNotRecorded() {
        var composition = makeComposition(
            original: .init(reading: "きょうはてんき", surface: "今日は天気", terms: []))
        composition.append(.init(reading: "きょうは", surface: "今日は"), explicitSelection: true)
        composition.append(.init(reading: "てんき", surface: "天気"), explicitSelection: true)

        XCTAssertTrue(composition.batch().records.isEmpty)
    }

    func testExcludedPartPreventsJoiningAndKeepsCorrectionIndex() {
        let term = ZenzaiCheckpointTerm(reading: "てんき", surface: "転機")
        var composition = makeComposition()
        composition.append(.init(reading: "きょうは", surface: "今日は"), explicitSelection: false)
        composition.append(nil, explicitSelection: false)
        composition.append(
            .init(reading: "てんき", surface: "転機", correctionReading: "テンキ", terms: [term]),
            explicitSelection: true)

        let batch = composition.batch()
        XCTAssertEqual(records(batch), ["確定:今日は", "訂正:テンキ>転機"])
        XCTAssertEqual(batch.correctionTerms, [1: [term]])
    }

    /// 仮名・漢字を含まない表記、改行、モデルの制御文字、長すぎる表記は記録しない
    func testUnrecordableSurfacesAreExcluded() {
        let tooLong = String(repeating: "あ", count: ZenzaiCheckpointTerm.maxTextLength + 1)
        for surface in ["abc", "123", "！？", "😀", "\n", "今日は\n晴れ", "あ\u{EE00}", tooLong] {
            var composition = makeComposition()
            composition.append(
                .init(reading: "よみ", surface: surface, correctionReading: "ヨミ"), explicitSelection: true)
            XCTAssertTrue(composition.batch().records.isEmpty, surface)
        }
    }

    // MARK: 組成の終了と所属

    /// 「きょうはいいてんき」を変換し、先頭の「きょうは」を「今日は」から「京は」へ訂正して部分確定する
    private func commitCorrectedPrefix(in state: HazkeyServerState, stub: NagamochiRecorderStub) {
        stub.setZenzaiEnabled(false)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in "きょうはいいてんき" {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
        state.currentCandidateList = [.fromConverter(syntheticCandidate("京は", "キョウハ", count: 4))]
        state.nagamochiTopCandidates = ["キョウハ": syntheticCandidate("今日は", "キョウハ", count: 4)]
        stub.setZenzaiEnabled(true)
        XCTAssertEqual(
            state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: "京は").status, .success)
    }

    private func makeState() throws -> (HazkeySharedResources, HazkeyServerState, NagamochiRecorderStub) {
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        let stub = try NagamochiRecorderStub(shared, directory: temporaryDirectory)
        stub.setZenzaiEnabled(false)
        return (shared, HazkeyServerState(shared: shared), stub)
    }

    func testClosingConnectionRecordsPartialCommit() throws {
        let (_, state, stub) = try makeState()
        commitCorrectedPrefix(in: state, stub: stub)
        XCTAssertTrue(stub.batches.isEmpty)

        state.close()
        XCTAssertEqual(stub.records, [["訂正:キョウハ>京は"]])
    }

    func testShutdownRecordsPartialCommitOfAllConnections() throws {
        let (shared, state, stub) = try makeState()
        defer { state.close() }
        commitCorrectedPrefix(in: state, stub: stub)

        shared.recordAllNagamochiCompositions()
        XCTAssertEqual(stub.records, [["訂正:キョウハ>京は"]])
    }

    /// 記録先に関わる設定の変更は旧い設定で記録し、その他の保存は部分確定の列を保つ
    func testConfigChangeRecordsOnlyWhenDestinationChanges() throws {
        let (shared, state, stub) = try makeState()
        defer { state.close() }
        commitCorrectedPrefix(in: state, stub: stub)

        var profile = shared.serverConfig.currentProfile
        profile.autoConvertMode = .autoConvertAlways
        shared.serverConfig.onBeforeSaveConfig?(profile)
        XCTAssertTrue(stub.batches.isEmpty)
        XCTAssertNotNil(state.nagamochiComposition)

        profile.stopStoreNewHistory = true
        shared.serverConfig.onBeforeSaveConfig?(profile)
        XCTAssertEqual(stub.records, [["訂正:キョウハ>京は"]])
        XCTAssertNil(state.nagamochiComposition)
    }

    /// 訂正履歴の設定を無効にする前の確定は記録し、無効にした後の確定は記録しない
    func testNothingIsRecordedAfterCorrectionHistoryIsDisabled() throws {
        let (shared, state, stub) = try makeState()
        defer { state.close() }
        commitCorrectedPrefix(in: state, stub: stub)

        var profile = shared.serverConfig.currentProfile
        profile.nagamochiCorrectionHistory = false
        shared.serverConfig.onBeforeSaveConfig?(profile)
        XCTAssertEqual(stub.records, [["訂正:キョウハ>京は"]])

        shared.serverConfig.currentProfile = profile
        commitCorrectedPrefix(in: state, stub: stub)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        XCTAssertEqual(stub.batches.count, 1)
    }

    /// 消去の前に確定した部分と全確定は、消去の後で記録されない
    func testCommitsBeforeErasingHistoryAreNotRecordedAfterwards() throws {
        let (shared, state, stub) = try makeState()
        defer { state.close() }
        commitCorrectedPrefix(in: state, stub: stub)
        _ = try shared.forgetLearningSurfaces([("きょうは", "京は")])
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)

        commitCorrectedPrefix(in: state, stub: stub)
        XCTAssertEqual(state.clearProfileLearningData().status, .success)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)

        XCTAssertTrue(stub.batches.isEmpty)
    }

    func testNothingIsRecordedWhenLearningIsNotUpdated() throws {
        let (shared, state, stub) = try makeState()
        defer { state.close() }
        for learningType in [LearningType.onlyOutput, .nothing] {
            shared.baseConvertRequestOptions.learningType = learningType
            commitCorrectedPrefix(in: state, stub: stub)
            XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        }
        XCTAssertTrue(stub.batches.isEmpty)
    }

    /// 変換せずに確定した内容は、同じ組成の訂正とまとめる場合のみ記録する
    func testRawCommitIsRecordedOnlyWithCorrection() throws {
        let (_, state, stub) = try makeState()
        defer { state.close() }
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in "てすと" {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        stub.setZenzaiEnabled(true)
        XCTAssertEqual(
            state.commitComposition(kind: .commitRaw, candidateIndex: -1, committedText: "てすと").status, .success)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        XCTAssertTrue(stub.batches.isEmpty)

        commitCorrectedPrefix(in: state, stub: stub)
        XCTAssertEqual(
            state.commitComposition(kind: .commitRaw, candidateIndex: -1, committedText: "いいてんき").status, .success)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        XCTAssertEqual(stub.records, [["訂正:きょうはいいてんき>京はいいてんき"]])
    }
}
