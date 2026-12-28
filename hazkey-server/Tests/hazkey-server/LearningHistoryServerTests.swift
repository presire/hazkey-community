import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftProtobuf
import XCTest

@testable import hazkey_server

final class LearningHistoryServerTests: XCTestCase {
    /// XDGの各ディレクトリを一時ディレクトリへ向けて実行する (利用者の設定・学習データ・モデルを読まない)
    private func withTemporaryXDG<T>(_ body: (URL) throws -> T) throws -> T {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(
            "hazkey-learning-history-server-tests-\(UUID().uuidString)", isDirectory: true)
        let directories = ["XDG_CONFIG_HOME": "config", "XDG_STATE_HOME": "state", "XDG_DATA_HOME": "data"]
        let original = ProcessInfo.processInfo.environment
        defer {
            for name in directories.keys {
                if let value = original[name] {
                    setenv(name, value, 1)
                } else {
                    unsetenv(name)
                }
            }
            try? FileManager.default.removeItem(at: root)
        }
        for (name, component) in directories {
            let directory = root.appendingPathComponent(component, isDirectory: true)
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            setenv(name, directory.path, 1)
        }
        return try body(root)
    }

    private func makeState(memoryURL: URL) -> HazkeyServerState {
        let state = HazkeyServerState()
        let sharedURL = memoryURL.deletingLastPathComponent().appendingPathComponent(
            "shared", isDirectory: true)
        try? FileManager.default.createDirectory(at: memoryURL, withIntermediateDirectories: true)
        try? FileManager.default.createDirectory(at: sharedURL, withIntermediateDirectories: true)
        let options = ConvertRequestOptions(
            N_best: 1,
            requireJapanesePrediction: .disabled,
            requireEnglishPrediction: .disabled,
            keyboardLanguage: .none,
            learningType: .inputAndOutput,
            maxMemoryCount: 64,
            memoryDirectoryURL: memoryURL,
            sharedContainerURL: sharedURL,
            textReplacer: .empty,
            specialCandidateProviders: [],
            zenzaiMode: .off,
            typoCorrectionMode: .disabled,
            metadata: nil
        )
        let composingText = ComposingText(
            convertTargetCursorPosition: 1,
            input: [.init(character: "ア", inputStyle: .direct)],
            convertTarget: "ア"
        )
        _ = state.converter.requestCandidates(composingText, options: options)
        return state
    }

    private func seed(_ elements: [DicdataElement], in state: HazkeyServerState) {
        for element in elements {
            state.converter.updateLearningData(
                .init(
                    text: element.word,
                    value: element.value(),
                    composingCount: .inputCount(1),
                    lastMid: element.mid,
                    data: [element]
                )
            )
            state.converter.stopComposition()
        }
        XCTAssertNoThrow(try state.converter.commitUpdateLearningData())
    }

    private func send(
        _ request: Hazkey_RequestEnvelope,
        to state: HazkeyServerState
    ) throws -> Hazkey_ResponseEnvelope {
        let bytes = try request.serializedData()
        return try Hazkey_ResponseEnvelope(serializedBytes: ProtocolHandler(state: state).processProto(data: bytes))
    }

    private func historyRequest(query: String, offset: UInt32 = 0, limit: UInt32 = 20)
        -> Hazkey_RequestEnvelope
    {
        Hazkey_RequestEnvelope.with {
            $0.getLearningHistory = Hazkey_Config_GetLearningHistory.with {
                $0.query = query
                $0.offset = offset
                $0.limit = limit
            }
        }
    }

    private func deleteRequest(_ entries: [Hazkey_Config_LearningEntryKey]) -> Hazkey_RequestEnvelope {
        Hazkey_RequestEnvelope.with {
            $0.deleteLearningEntries = Hazkey_Config_DeleteLearningEntries.with {
                $0.entries = entries
            }
        }
    }

    private func key(for element: DicdataElement) -> Hazkey_Config_LearningEntryKey {
        Hazkey_Config_LearningEntryKey.with {
            $0.reading = element.ruby
            $0.word = element.word
            $0.lcid = UInt32(element.lcid)
            $0.rcid = UInt32(element.rcid)
        }
    }

    func testDeletionLimitRejectsBeforeLookupAndAcceptsGuiPageSize() throws {
        try withIsolatedServerEnvironment { _ in
            let state = HazkeyServerState()
            defer { state.close() }
            var lookups = 0
            state.shared.learningSurfaceKeyLookup = { _ in lookups += 1; return [] }
            let key = Hazkey_Config_LearningEntryKey.with {
                $0.reading = "カナ"
                $0.word = "仮名"
            }
            let oversized = Array(repeating: key, count: HazkeySharedResources.learningDeletionLimit + 1)
            let response = try send(deleteRequest(oversized), to: state)
            XCTAssertEqual(response.status, .failed)
            XCTAssertFalse(response.errorMessage.isEmpty)
            XCTAssertEqual(lookups, 0)
            XCTAssertThrowsError(try state.shared.forgetLearningEntries(
                oversized.map { (reading: $0.reading, word: $0.word, lcid: $0.lcid, rcid: $0.rcid) }))
            XCTAssertEqual(lookups, 0)
            let page = try send(deleteRequest(Array(repeating: key, count: 200)), to: state)
            XCTAssertEqual(page.status, .success)
            XCTAssertGreaterThan(lookups, 0)
        }
    }

    func testPartialDeletionFailureInvalidatesEveryLiveSessionAndPropagatesError() throws {
        try withIsolatedServerEnvironment { root in
            let memoryURL = root.appendingPathComponent("memory")
            let first = makeState(memoryURL: memoryURL)
            let second = HazkeyServerState(shared: first.shared)
            defer { first.close(); second.close() }
            let target = DicdataElement(word: "回帰専用候補乙", ruby: "キリン", lcid: 1285, rcid: 1285, mid: 501, value: -1)
            let survivor = DicdataElement(word: "保持専用候補甲", ruby: "ホジ", lcid: 1285, rcid: 1285, mid: 501, value: -1)
            seed([target, survivor], in: first)
            var options = first.baseConvertRequestOptions
            options.memoryDirectoryURL = memoryURL
            options.learningType = .inputAndOutput
            options.maxMemoryCount = 64
            options.zenzaiMode = .off
            options.requireJapanesePrediction = .disabled
            options.requireEnglishPrediction = .disabled
            options.typoCorrectionMode = .disabled
            let text = ComposingText(convertTargetCursorPosition: 3,
                input: target.ruby.map { .init(character: $0, inputStyle: .direct) }, convertTarget: target.ruby)
            func candidates(_ state: HazkeyServerState) throws -> [String] {
                try state.converter.withSession(state.conversionSessionID) {
                    state.converter.requestCandidates(text, options: options).mainResults.map(\.text)
                }
            }
            XCTAssertTrue(try candidates(first).contains(target.word))
            XCTAssertTrue(try candidates(second).contains(target.word))
            var attempts = 0
            first.shared.learningEntryDeleter = { reading, word, lcid, rcid in
                attempts += 1
                if attempts == 2 { throw POSIXError(.EIO) }
                try first.converter.forgetLearningMemory(reading: reading, word: word, lcid: lcid, rcid: rcid)
            }
            defer { first.shared.learningEntryDeleter = nil }
            let response = try send(deleteRequest([key(for: target), key(for: survivor)]), to: first)
            XCTAssertEqual(attempts, 2)
            XCTAssertEqual(response.status, .failed)
            XCTAssertFalse(response.errorMessage.isEmpty)
            let persisted = try first.shared.allLearningMemoryEntries().map { $0.data.word }
            XCTAssertFalse(persisted.contains(target.word))
            XCTAssertTrue(persisted.contains(survivor.word))
            XCTAssertFalse(try candidates(first).contains(target.word))
            XCTAssertFalse(try candidates(second).contains(target.word))
        }
    }

    /// 読みの部分一致・ひらがなとカタカナの相互一致・表記の部分一致で絞り込む
    func testHistoryFiltersByReadingAndWord() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))
            let entries: [DicdataElement] = [
                DicdataElement(word: "漢字", ruby: "カンジ", lcid: 10, rcid: 11, mid: 1, value: -5),
                DicdataElement(word: "仮名", ruby: "カナ", lcid: 12, rcid: 13, mid: 1, value: -5),
                DicdataElement(word: "切符", ruby: "キリン", lcid: 14, rcid: 15, mid: 1, value: -5),
                DicdataElement(word: "東京都", ruby: "トウキョウト", lcid: 16, rcid: 17, mid: 1, value: -5),
                DicdataElement(word: "京都府", ruby: "キョウトフ", lcid: 18, rcid: 19, mid: 1, value: -5),
            ]
            seed(entries, in: state)

            let rows: [(query: String, expected: [String])] = [
                ("ンジ", ["漢字"]),
                ("きりん", ["切符"]),
                ("キリン", ["切符"]),
                ("京都府", ["京都府"]),
            ]
            for row in rows {
                let response = try send(historyRequest(query: row.query), to: state)
                let result = response.getLearningHistoryResult
                XCTAssertEqual(response.status, .success, row.query)
                XCTAssertEqual(result.entries.map(\.word), row.expected, row.query)
                XCTAssertEqual(result.totalCount, UInt32(0) + UInt32(row.expected.count), row.query)
            }
            XCTAssertTrue(learningHistoryMatches(query: "キリン", reading: "きりん", word: "切符"))
        }
    }

    func testHistoryReturnsEmptyResultForNoMatch() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))
            seed([.init(word: "漢字", ruby: "カンジ", lcid: 10, rcid: 11, mid: 1, value: -5)], in: state)

            let response = try send(historyRequest(query: "不存在"), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertTrue(response.getLearningHistoryResult.entries.isEmpty)
            XCTAssertEqual(response.getLearningHistoryResult.totalCount, 0)
        }
    }

    func testInitialHistoryDoesNotRequireCandidateRequest() throws {
        try withTemporaryXDG { _ in
            let response = try send(historyRequest(query: ""), to: HazkeyServerState())

            XCTAssertEqual(response.status, .success)
            XCTAssertTrue(response.getLearningHistoryResult.entries.isEmpty)
            XCTAssertEqual(response.getLearningHistoryResult.totalCount, 0)
        }
    }

    func testHistoryPaginatesFilteredEntriesAndPreservesTotalCount() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))
            let elements = (0 ..< 7).map {
                DicdataElement(word: "候補\($0)", ruby: "コウホ\($0)", lcid: 10 + $0, rcid: 20 + $0, mid: 1, value: -5)
            }
            seed(elements, in: state)

            let response = try send(historyRequest(query: "候補", offset: 2, limit: 3), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.getLearningHistoryResult.entries.count, 3)
            XCTAssertEqual(response.getLearningHistoryResult.totalCount, 7)
            XCTAssertEqual(response.getLearningHistoryResult.entries.map(\.word), ["候補2", "候補3", "候補4"])
        }
    }

    func testGetLearningHistoryClampsLimitToServerMaximum() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))
            let elements = (0 ..< 210).map {
                DicdataElement(word: "候補\($0)", ruby: "コウホ\($0)", lcid: 10, rcid: 11, mid: 1, value: -5)
            }
            seed(elements, in: state)

            let response = try send(historyRequest(query: "", offset: 0, limit: 10000), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.getLearningHistoryResult.entries.count, 200)
            XCTAssertEqual(response.getLearningHistoryResult.totalCount, 210)
        }
    }

    func testDeleteRemovesEntryAndPersistsForFreshState() throws {
        try withTemporaryXDG { root in
            let memoryURL = root.appendingPathComponent("memory", isDirectory: true)
            let target = DicdataElement(word: "削除", ruby: "サクジョ", lcid: 10, rcid: 11, mid: 1, value: -5)
            let survivor = DicdataElement(word: "保持", ruby: "ホジ", lcid: 12, rcid: 13, mid: 1, value: -5)
            let state = makeState(memoryURL: memoryURL)
            seed([target, survivor], in: state)

            let deletion = try send(deleteRequest([key(for: target)]), to: state)
            let freshState = makeState(memoryURL: memoryURL)
            let listing = try send(historyRequest(query: ""), to: freshState)

            XCTAssertEqual(deletion.status, .success)
            XCTAssertEqual(deletion.deleteLearningEntriesResult.deletedCount, 1)
            XCTAssertEqual(listing.status, .success)
            XCTAssertEqual(listing.getLearningHistoryResult.entries.map(\.word), [survivor.word])
        }
    }

    func testDeleteInProfileDirectoryLeavesSharedDirectoryUnchanged() throws {
        try withTemporaryXDG { root in
            var profile = Hazkey_Config_Profile()
            profile.profileID = "separated"
            profile.useProfileIndependentHistory = true
            let sharedURL = HazkeyServerConfig.memoryDirectory(
                for: Hazkey_Config_Profile(), stateDirectory: root)
            let profileURL = HazkeyServerConfig.memoryDirectory(for: profile, stateDirectory: root)
            let sharedEntry = DicdataElement(word: "共有", ruby: "キョウユウ", lcid: 10, rcid: 11, mid: 1, value: -5)
            let profileEntry = DicdataElement(word: "分離", ruby: "ブンリ", lcid: 12, rcid: 13, mid: 1, value: -5)
            let sharedState = makeState(memoryURL: sharedURL)
            let profileState = makeState(memoryURL: profileURL)
            seed([sharedEntry], in: sharedState)
            seed([profileEntry], in: profileState)

            let deletion = try send(deleteRequest([key(for: profileEntry)]), to: profileState)
            let sharedListing = try send(historyRequest(query: ""), to: sharedState)

            XCTAssertEqual(deletion.status, .success)
            XCTAssertEqual(sharedListing.status, .success)
            XCTAssertEqual(sharedListing.getLearningHistoryResult.entries.map(\.word), [sharedEntry.word])
        }
    }

    // MARK: 表記キーのマージ (読み + 単語ごとに1行)

    /// 同じ (reading, word) でCIDが異なる行は、たとえば1回の確定における
    /// 文節バイグラムと文字列全体のエントリを、countを合算した1つの履歴行へマージする
    func testHistoryMergesCidVariantsIntoSingleSurfaceRow() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))
            seed([
                .init(word: "気円", ruby: "キエン", lcid: 10, rcid: 11, mid: 1, value: -5),
                .init(word: "気円", ruby: "キエン", lcid: 20, rcid: 21, mid: 1, value: -5),
                .init(word: "別語", ruby: "ベツゴ", lcid: 30, rcid: 31, mid: 1, value: -5),
            ], in: state)

            let response = try send(historyRequest(query: "キエン"), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.getLearningHistoryResult.entries.count, 1)
            XCTAssertEqual(response.getLearningHistoryResult.totalCount, 1)
            XCTAssertEqual(response.getLearningHistoryResult.entries.first?.word, "気円")
            XCTAssertEqual(response.getLearningHistoryResult.entries.first?.count, 2)
        }
    }

    /// マージ済みの行を削除すると、要求キーにCIDがなくても (ダイアログはマージ済み行を送る)、
    /// その表記のすべてのCIDバリアントを削除する
    func testDeleteSurfaceRemovesAllCidVariants() throws {
        try withTemporaryXDG { root in
            let memoryURL = root.appendingPathComponent("memory", isDirectory: true)
            let variant1 = DicdataElement(word: "気円", ruby: "キエン", lcid: 10, rcid: 11, mid: 1, value: -5)
            let variant2 = DicdataElement(word: "気円", ruby: "キエン", lcid: 20, rcid: 21, mid: 1, value: -5)
            let survivor = DicdataElement(word: "保持", ruby: "ホジ", lcid: 12, rcid: 13, mid: 1, value: -5)
            let state = makeState(memoryURL: memoryURL)
            seed([variant1, variant2, survivor], in: state)
            let surfaceKey = Hazkey_Config_LearningEntryKey.with {
                $0.reading = "キエン"
                $0.word = "気円"
            }

            let deletion = try send(deleteRequest([surfaceKey]), to: state)
            let deletedListing = try send(historyRequest(query: "キエン"), to: state)
            let survivorListing = try send(historyRequest(query: "ホジ"), to: state)

            XCTAssertEqual(deletion.status, .success)
            XCTAssertEqual(deletion.deleteLearningEntriesResult.deletedCount, 2)
            XCTAssertEqual(deletedListing.getLearningHistoryResult.totalCount, 0)
            XCTAssertEqual(survivorListing.getLearningHistoryResult.totalCount, 1)
        }
    }

    func testInvalidOffsetReturnsFailedStatusWithoutCrashing() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))

            let response = try send(historyRequest(query: "", offset: UInt32.max), to: state)

            XCTAssertEqual(response.status, .failed)
        }
    }

    /// 保存済みエントリがない表記はスキップする
    /// 削除は表記キー単位のベストエフォートであり、未知またはすでに削除済みの行は、バッチ全体を失敗させず、削除件数0の成功を返す
    func testUnknownSurfaceDeleteReturnsSuccessWithZeroCount() throws {
        try withTemporaryXDG { root in
            let state = makeState(memoryURL: root.appendingPathComponent("memory", isDirectory: true))
            let unknown = DicdataElement(word: "未知", ruby: "ミチ", lcid: 10, rcid: 11, mid: 1, value: -5)

            let response = try send(deleteRequest([key(for: unknown)]), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.deleteLearningEntriesResult.deletedCount, 0)
        }
    }

    // MARK: DeleteCandidateLearningData

    private func getCandidatesRequest(isSuggest: Bool) -> Hazkey_RequestEnvelope {
        Hazkey_RequestEnvelope.with {
            $0.getCandidates = Hazkey_Commands_GetCandidates.with { $0.isSuggest = isSuggest }
        }
    }

    private func deleteCandidateRequest(index: Int32) -> Hazkey_RequestEnvelope {
        Hazkey_RequestEnvelope.with {
            $0.deleteCandidateLearningData = Hazkey_Commands_DeleteCandidateLearningData.with {
                $0.index = index
            }
        }
    }

    private func makeInputState(_ reading: String) throws -> HazkeyServerState {
        let state = HazkeyServerState()
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in reading {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        return state
    }

    private func appendSyntheticCandidate(
        _ state: HazkeyServerState, word: String, ruby: String
    ) throws -> Int32 {
        state.currentCandidateList?.append(
            .fromConverter(
                Candidate(
                    text: word,
                    value: 0,
                    composingCount: .surfaceCount(ruby.count),
                    lastMid: MIDData.一般.mid,
                    data: [
                        .init(
                            word: word, ruby: ruby, cid: CIDData.固有名詞.cid,
                            mid: MIDData.一般.mid, value: 0)
                    ]
                )))
        return Int32(try XCTUnwrap(state.currentCandidateList?.indices.last))
    }

    // MARK: Nagamochiの訂正履歴

    private func nagamochiHistoryDirectory(_ memoryURL: URL) -> URL {
        memoryURL.appendingPathComponent("nagamochi-history-v2/model/backend", isDirectory: true)
    }

    /// 指定した語の訂正と、別の語の訂正を1件ずつ含む訂正履歴を作る (モデルとバックエンドのディレクトリ名は試験用の仮の値)
    private func writeNagamochiHistory(memoryURL: URL, reading: String, word: String) throws {
        let checkpoints = nagamochiHistoryDirectory(memoryURL).appendingPathComponent("checkpoints", isDirectory: true)
        try? FileManager.default.removeItem(at: nagamochiHistoryDirectory(memoryURL))
        try FileManager.default.createDirectory(at: checkpoints, withIntermediateDirectories: true)
        try Data("state".utf8).write(to: nagamochiHistoryDirectory(memoryURL).appendingPathComponent("state.bin"))
        let entries = [(reading, word), ("ノコル", "残る")].enumerated().map { offset, key -> [String: Any] in
            [
                "key": ["reading": key.0, "surface": key.1], "id": offset + 1, "position": offset + 1, "size": 1,
                "digest": Data(count: 32), "bigrams": [Int](), "lastAccess": offset + 1,
            ]
        }
        try PropertyListSerialization.data(fromPropertyList: ["entries": entries], format: .binary, options: 0)
            .write(to: checkpoints.appendingPathComponent("index-v1.plist"))
    }

    private func hasNagamochiHistory(memoryURL: URL) -> Bool {
        FileManager.default.fileExists(atPath: nagamochiHistoryDirectory(memoryURL).appendingPathComponent("state.bin").path)
    }

    /// 語の削除の後で積み直す訂正の表記
    private func pendingNagamochiCorrections(memoryURL: URL) throws -> [String] {
        struct Index: Decodable {
            struct Entry: Decodable {
                struct Key: Decodable { let surface: String }
                let key: Key
            }
            let entries: [Entry]
        }
        let data = try Data(contentsOf: nagamochiHistoryDirectory(memoryURL).appendingPathComponent("pending-v1.plist"))
        return try PropertyListDecoder().decode(Index.self, from: data).entries.map(\.key.surface)
    }

    /// 学習データの3つの削除経路は、学習データが無い語でも、その語を含む訂正のみを消す
    func testLearningDeletionPathsForgetNagamochiCorrections() throws {
        try withTemporaryXDG { _ in
            let state = try makeInputState("みらぼご")
            defer { state.close() }
            let memoryURL = state.serverConfig.memoryDirectory()

            // 入力履歴ダイアログの削除 (学習データなし)
            try writeNagamochiHistory(memoryURL: memoryURL, reading: "ミチ", word: "未知")
            let unknown = DicdataElement(word: "未知", ruby: "ミチ", lcid: 10, rcid: 11, mid: 1, value: -5)
            XCTAssertEqual(try send(deleteRequest([key(for: unknown)]), to: state).deleteLearningEntriesResult.deletedCount, 0)
            XCTAssertFalse(hasNagamochiHistory(memoryURL: memoryURL))
            XCTAssertEqual(try pendingNagamochiCorrections(memoryURL: memoryURL), ["残る"])

            // 候補の学習データ削除 (学習データなし)
            try writeNagamochiHistory(memoryURL: memoryURL, reading: "ミラボゴ", word: "未学習語")
            XCTAssertEqual(try send(getCandidatesRequest(isSuggest: false), to: state).status, .success)
            let index = try appendSyntheticCandidate(state, word: "未学習語", ruby: "ミラボゴ")
            XCTAssertEqual(try send(deleteCandidateRequest(index: index), to: state).status, .success)
            XCTAssertFalse(hasNagamochiHistory(memoryURL: memoryURL))
            XCTAssertEqual(try pendingNagamochiCorrections(memoryURL: memoryURL), ["残る"])

            // 品詞IDを指定した削除
            try writeNagamochiHistory(memoryURL: memoryURL, reading: "サクジョ", word: "削除")
            let learned = DicdataElement(word: "削除", ruby: "サクジョ", lcid: 10, rcid: 11, mid: 1, value: -5)
            seed([learned], in: state)
            XCTAssertEqual(
                try state.shared.forgetLearningEntries([(reading: "サクジョ", word: "削除", lcid: 10, rcid: 11)]), 1)
            XCTAssertFalse(hasNagamochiHistory(memoryURL: memoryURL))
            XCTAssertEqual(try pendingNagamochiCorrections(memoryURL: memoryURL), ["残る"])

            // 訂正に含まれない語の削除では、訂正履歴を変えない
            try writeNagamochiHistory(memoryURL: memoryURL, reading: "ミチ", word: "道")
            XCTAssertEqual(try state.shared.forgetLearningSurfaces([(reading: "ミチ", word: "未知")]), 0)
            XCTAssertTrue(hasNagamochiHistory(memoryURL: memoryURL))
        }
    }

    /// 件数の上限を超えた削除要求は、訂正履歴を残したまま失敗する
    func testRejectedDeletionKeepsNagamochiHistory() throws {
        try withTemporaryXDG { _ in
            let state = HazkeyServerState()
            defer { state.close() }
            let memoryURL = state.serverConfig.memoryDirectory()
            try writeNagamochiHistory(memoryURL: memoryURL, reading: "ミチ", word: "未知")
            let matches = (0...HazkeySharedResources.resolvedLearningDeletionLimit).map {
                PersistedLearningMemoryKey(reading: "ミチ", word: "未知", lcid: $0, rcid: 0)
            }
            state.shared.learningSurfaceKeyLookup = { _ in matches }

            XCTAssertThrowsError(try state.shared.forgetLearningSurfaces([(reading: "ミチ", word: "未知")]))
            XCTAssertTrue(hasNagamochiHistory(memoryURL: memoryURL))

            // 保留中の確定を解決した後の照会が失敗しても、訂正履歴は残る
            var lookups = 0
            state.shared.learningSurfaceKeyLookup = { _ in
                lookups += 1
                if lookups > 1 { throw CocoaError(.fileReadUnknown) }
                return [matches[0]]
            }
            XCTAssertThrowsError(try state.shared.forgetLearningSurfaces([(reading: "ミチ", word: "未知")]))
            XCTAssertEqual(lookups, 2)
            XCTAssertTrue(hasNagamochiHistory(memoryURL: memoryURL))

            // 品詞ID違いが多い候補も、訂正履歴のみを失わずに全て削除する
            state.shared.learningSurfaceKeyLookup = { _ in Array(matches.prefix(201)) }
            // 学習の削除に失敗しても、訂正履歴のみを失わない
            state.shared.learningEntryDeleter = { _, _, _, _ in throw CocoaError(.fileWriteUnknown) }
            XCTAssertThrowsError(try state.shared.forgetLearning(
                of: [(readings: ["ミチ"], word: "未知")], unprotecting: [(reading: "ミチ", word: "未知")]))
            XCTAssertTrue(hasNagamochiHistory(memoryURL: memoryURL))
            var deleted = 0
            state.shared.learningEntryDeleter = { _, _, _, _ in deleted += 1 }
            XCTAssertEqual(try state.shared.forgetLearning(
                of: [(readings: ["ミチ"], word: "未知")], unprotecting: [(reading: "ミチ", word: "未知")]), 201)
            XCTAssertEqual(deleted, 201)
            XCTAssertFalse(hasNagamochiHistory(memoryURL: memoryURL))
        }
    }

    /// すべての入力履歴の削除は、共有とプロファイル別のどちらの学習ディレクトリでも訂正履歴を消す
    func testClearAllHistoryRemovesNagamochiHistoryInBothProfileModes() throws {
        for independent in [false, true] {
            try withTemporaryXDG { _ in
                let state = HazkeyServerState()
                defer { state.close() }
                state.serverConfig.currentProfile.profileID = "profile"
                state.serverConfig.currentProfile.useProfileIndependentHistory = independent
                let memoryURL = state.serverConfig.memoryDirectory()
                try writeNagamochiHistory(memoryURL: memoryURL, reading: "ミチ", word: "未知")

                XCTAssertEqual(state.clearProfileLearningData().status, .success)

                XCTAssertFalse(hasNagamochiHistory(memoryURL: memoryURL))
            }
        }
    }

    /// 1回の要求で同じ (reading, word)組の保存済みCIDバリアントをすべて削除する
    /// 再構築後のその単語の候補には学習注釈が付かず、学習メモリにもエントリが残らない
    func testDeleteCandidateLearningDataDeletesAllVariantEntriesAndPersists() throws {
        try withTemporaryXDG { _ in
            let state = try makeInputState("てすとてきご")
            let variant1 = DicdataElement(
                word: "テスト的語", ruby: "テストテキゴ", lcid: 10, rcid: 11, mid: 1, value: -5)
            let variant2 = DicdataElement(
                word: "テスト的語", ruby: "テストテキゴ", lcid: 20, rcid: 21, mid: 1, value: -5)
            seed([variant1, variant2], in: state)
            XCTAssertEqual(try send(getCandidatesRequest(isSuggest: false), to: state).status, .success)

            // エンジンがシステム辞書から架空語を候補に出すかは不定のため、
            // seedした学習に裏付けられた候補を人工的に注入する (AcceptPredictionTestsのパターン)
            let index = try appendSyntheticCandidate(state, word: "テスト的語", ruby: "テストテキゴ")

            let response = try send(deleteCandidateRequest(index: index), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.deleteCandidateLearningDataResult.deletedCount, 2)
            let rebuiltMatches = response.deleteCandidateLearningDataResult.candidates.candidates
                .filter { $0.text == "テスト的語" }
            // 新しい再構築がZenzaiの有無を問わずその単語を再生成する場合でも、再構築候補に学習注釈が付いてはならない
            XCTAssertTrue(rebuiltMatches.allSatisfy { !$0.hasLearningEntry_p })
            XCTAssertEqual(response.deleteCandidateLearningDataResult.hiragana, "てすとてきご")

            let listing = try send(historyRequest(query: "テスト"), to: state)
            XCTAssertEqual(listing.getLearningHistoryResult.totalCount, 0)
        }
    }

    /// 一致する学習エントリがない候補は、「削除件数0」を通常の成功結果として返す
    func testDeleteCandidateLearningDataOnUnlearnedCandidateReturnsZero() throws {
        try withTemporaryXDG { _ in
            let state = try makeInputState("みらぼご")
            XCTAssertEqual(try send(getCandidatesRequest(isSuggest: false), to: state).status, .success)
            let index = try appendSyntheticCandidate(state, word: "未学習語", ruby: "ミラボゴ")

            let response = try send(deleteCandidateRequest(index: index), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.deleteCandidateLearningDataResult.deletedCount, 0)
        }
    }

    func testDeleteCandidateLearningDataRejectsInvalidIndex() throws {
        try withTemporaryXDG { _ in
            let state = try makeInputState("あ")
            XCTAssertEqual(try send(getCandidatesRequest(isSuggest: false), to: state).status, .success)

            let response = try send(deleteCandidateRequest(index: 9999), to: state)

            XCTAssertEqual(response.status, .failed)
        }
    }

    /// converter由来でない候補 (日付provider等) には学習の裏付けがないため、エラーではなく「削除件数0」を返す
    func testDeleteCandidateLearningDataOnNonConverterCandidateReturnsZero() throws {
        try withTemporaryXDG { _ in
            let state = try makeInputState("きょう")
            XCTAssertEqual(try send(getCandidatesRequest(isSuggest: false), to: state).status, .success)
            state.currentCandidateList?.append(
                .fromDateProvider(word: "2026年9月8日", composingCount: .surfaceCount(0)))
            let index = Int32(try XCTUnwrap(state.currentCandidateList?.indices.last))

            let response = try send(deleteCandidateRequest(index: index), to: state)

            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.deleteCandidateLearningDataResult.deletedCount, 0)
        }
    }
}
