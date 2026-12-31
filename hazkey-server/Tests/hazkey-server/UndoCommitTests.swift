import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftProtobuf
import XCTest

@testable import hazkey_server

final class UndoCommitTests: XCTestCase {
    private let envVars = ["XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "XDG_STATE_HOME", "HAZKEY_DICTIONARY"]
    private var savedEnv: [String: String?] = [:]
    private var tempRoot: URL?

    override func setUpWithError() throws {
        let root = try TestTempRoot.make()
        for dir in ["data", "config/hazkey-community", "cache", "runtime", "state"] {
            try FileManager.default.createDirectory(at: root.appendingPathComponent(dir), withIntermediateDirectories: true)
        }
        let dictPath = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("azooKey_dictionary_storage/Dictionary", isDirectory: true)
        let map = [
            "XDG_DATA_HOME": root.appendingPathComponent("data").path,
            "XDG_CONFIG_HOME": root.appendingPathComponent("config").path,
            "XDG_CACHE_HOME": root.appendingPathComponent("cache").path,
            "XDG_RUNTIME_DIR": root.appendingPathComponent("runtime").path,
            "XDG_STATE_HOME": root.appendingPathComponent("state").path,
            "HAZKEY_DICTIONARY": dictPath.path,
        ]
        for key in envVars {
            savedEnv[key] = ProcessInfo.processInfo.environment[key]
            setenv(key, map[key]!, 1)
        }
        tempRoot = root
    }

    override func tearDownWithError() throws {
        for key in envVars {
            if let value = savedEnv[key] ?? nil { setenv(key, value, 1) } else { unsetenv(key) }
        }
        if let tempRoot { try? FileManager.default.removeItem(at: tempRoot) }
    }

    private func send(_ req: Hazkey_RequestEnvelope, to state: HazkeyServerState) throws -> Hazkey_ResponseEnvelope {
        try Hazkey_ResponseEnvelope(
            serializedBytes: ProtocolHandler(state: state).processProto(data: req.serializedData()))
    }

    private func makeShared() -> HazkeySharedResources {
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        shared.serverConfig.currentProfile.zenzaiEnable = false
        return shared
    }

    private func typeAndConvert(_ hiragana: String, in state: HazkeyServerState) throws -> Hazkey_Commands_CandidatesResult {
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for ch in hiragana { XCTAssertEqual(state.inputChar(inputString: String(ch)).status, .success) }
        let res = state.getCandidates(is_suggest: false)
        XCTAssertEqual(res.status, .success)
        return res.candidates
    }

    private func learningCount(reading: String, word: String, in shared: HazkeySharedResources) throws -> Int {
        let entries = try shared.allLearningMemoryEntries()
        return entries
            .filter { katakanaNormalized($0.data.ruby) == katakanaNormalized(reading) && $0.data.word == word }
            .reduce(0) { $0 + Int($1.count) }
    }

    func testFullCommitUndoRestoresStateWithoutLearningAndKeepsExistingLearning() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }

        // 既存学習を1件作成・保存しておく
        let preCands = try typeAndConvert("かんじ", in: state)
        let preWord = try XCTUnwrap(preCands.candidates.first?.text)
        XCTAssertEqual(state.completePrefix(candidateIndex: 0).status, .success)
        XCTAssertEqual(state.saveLearningData().status, .success)
        XCTAssertGreaterThan(try learningCount(reading: "かんじ", word: preWord, in: shared), 0)

        // 新たな語を全確定した直後は未学習で、確定取消すると読みとカーソルが復元され、誤変換も学習されない
        let cands = try typeAndConvert("てんき", in: state)
        let idx = try XCTUnwrap(cands.candidates.indices.first { cands.candidates[$0].subHiragana.isEmpty })
        let word = cands.candidates[idx].text
        let commitRes = try send(.with {
            $0.commitComposition = .with {
                $0.kind = .commitCandidate; $0.candidateIndex = Int32(idx); $0.committedText = word
            }
        }, to: state)
        XCTAssertEqual(commitRes.status, .success)
        XCTAssertTrue(commitRes.commitCompositionResult.isFullCommit)

        // getHiraganaWithCursorとsetContextは保留を解決しない
        XCTAssertEqual(state.getHiraganaWithCursor().status, .success)
        XCTAssertEqual(state.setContext(surroundingText: word, anchorIndex: word.unicodeScalars.count).status, .success)
        // 不一致の文字列での確定取消は拒否され、保留を維持する
        XCTAssertEqual(state.undoLastCommit(expectedCommittedText: "別文字", restoreLiveConversion: false).status, .failed)

        let undoRes = try send(.with {
            $0.undoLastCommit = .with { $0.expectedCommittedText = word; $0.restoreLiveConversion = false }
        }, to: state)
        XCTAssertEqual(undoRes.status, .success)
        let ur = undoRes.undoLastCommitResult
        XCTAssertEqual(ur.hiraganaWithCursor.beforeCursosr, "てんき")
        XCTAssertEqual(ur.restoredInputMode, .normal)
        XCTAssertEqual(ur.deleteCodePoints, Int32(word.unicodeScalars.count))
        XCTAssertEqual(state.saveLearningData().status, .success)
        XCTAssertEqual(try learningCount(reading: "てんき", word: word, in: shared), 0)
        XCTAssertGreaterThan(try learningCount(reading: "かんじ", word: preWord, in: shared), 0)

        // 直接入力サブモードの COMMIT_RAW は確定でかなへ戻り、確定取消で半角・全角の入力モードごと復元される
        let directModes: [(Hazkey_Commands_CurrentInputModeInfo.InputMode, String)] = [
            (.direct, "abc"), (.fullwidthDirect, "ａｂｃ"),
        ]
        for (mode, text) in directModes {
            XCTAssertEqual(state.createComposingTextInstanse().status, .success)
            state.inputMode = mode
            for ch in "abc" { XCTAssertEqual(state.inputChar(inputString: String(ch)).status, .success) }
            XCTAssertEqual(state.moveCursor(offset: -1).status, .success)
            XCTAssertEqual(state.commitComposition(kind: .commitRaw, candidateIndex: -1, committedText: text).status, .success)
            XCTAssertEqual(state.inputMode, .normal)
            let rawUndo = state.undoLastCommit(expectedCommittedText: text, restoreLiveConversion: false)
            XCTAssertEqual(rawUndo.status, .success)
            XCTAssertEqual(rawUndo.undoLastCommitResult.restoredInputMode, mode)
            XCTAssertEqual(state.inputMode, mode)
            XCTAssertEqual(rawUndo.undoLastCommitResult.hiraganaWithCursor.beforeCursosr, String(text.prefix(2)))
            XCTAssertEqual(rawUndo.undoLastCommitResult.hiraganaWithCursor.onCursor, String(text.suffix(1)))
        }
    }

    func testPendingCommitLearnsExactlyOnceOnNextActionAndSave() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }

        let cands = try typeAndConvert("にほんご", in: state)
        let idx = try XCTUnwrap(cands.candidates.indices.first { cands.candidates[$0].subHiragana.isEmpty })
        let word = cands.candidates[idx].text
        XCTAssertEqual(state.commitComposition(kind: .commitCandidate, candidateIndex: idx, committedText: word).status, .success)

        // 次の入力で1回だけ解決され、続くnewComposingTextとsaveLearningDataで二重に学習しない
        XCTAssertEqual(state.inputChar(inputString: "あ").status, .success)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        XCTAssertEqual(state.saveLearningData().status, .success)
        XCTAssertEqual(try learningCount(reading: "にほんご", word: word, in: shared), 1)
        // 解決後は確定取消できない
        XCTAssertEqual(state.undoLastCommit(expectedCommittedText: word, restoreLiveConversion: false).status, .failed)
    }

    private func makeRecordingState() throws -> (HazkeySharedResources, HazkeyServerState, NagamochiRecorderStub) {
        let shared = makeShared()
        let stub = try NagamochiRecorderStub(shared, directory: XCTUnwrap(tempRoot))
        return (shared, HazkeyServerState(shared: shared), stub)
    }

    /// 「かんじ」を変換して、指定した候補を先頭候補「漢字」のある状態で確定する
    private func commitKanji(
        _ entry: DisplayedCandidate, kind: Hazkey_Commands_CommitKind, word: String,
        in state: HazkeyServerState, stub: NagamochiRecorderStub,
        request: (input: ComposingText, options: ConvertRequestOptions)? = nil
    ) throws {
        // 実辞書の順位に左右されないよう、変換せずに入力して候補を差し替える
        stub.setZenzaiEnabled(true)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in "かんじ" { XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success) }
        state.currentCandidateList = [entry]
        state.nagamochiTopCandidates = ["カンジ": syntheticCandidate("漢字", "カンジ", count: 3)]
        state.nagamochiCandidateRequest = request
        XCTAssertEqual(state.commitComposition(kind: kind, candidateIndex: 0, committedText: word).status, .success)
    }

    /// 先頭以外を選んだ確定のみを訂正として記録し、先頭候補の選択とライブ変換表示の確定は記録しない
    func testOnlyExplicitSelectionOfNonTopCandidateIsRecorded() throws {
        let (_, state, stub) = try makeRecordingState()
        defer { state.close() }
        let other = syntheticCandidate("感じ", "カンジ", count: 3)

        try commitKanji(.fromConverter(other), kind: .commitCandidate, word: "感じ", in: state, stub: stub)
        try commitKanji(
            .fromConverter(syntheticCandidate("漢字", "カンジ", count: 3)), kind: .commitCandidate, word: "漢字",
            in: state, stub: stub)
        try commitKanji(.fromConverter(other), kind: .commitLive, word: "感じ", in: state, stub: stub)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)

        XCTAssertEqual(stub.records, [["訂正:カンジ>感じ"]])
    }

    /// ユーザ辞書と誤字訂正の候補は訂正として記録しない
    func testUserDictionaryAndTypoCandidatesAreNotRecordedAsCorrections() throws {
        let (_, state, stub) = try makeRecordingState()
        defer { state.close() }

        try commitKanji(
            .fromConverter(syntheticCandidate("患児", "カンジ", count: 3, metadata: .isFromUserDictionary)),
            kind: .commitCandidate, word: "患児", in: state, stub: stub)
        try commitKanji(
            .fromTypoCorrection(
                candidate: syntheticCandidate("感じ", "カンジ", count: 3), correctedReading: "かんじ",
                originalPrefixCount: 3, containsName: false),
            kind: .commitCandidate, word: "感じ", in: state, stub: stub)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)

        XCTAssertTrue(stub.batches.isEmpty)
    }

    /// 日付等の特殊変換が作った表記は、変換エンジンの候補でも記録しない
    func testSpecialConversionSurfaceIsNotRecorded() throws {
        struct FixedProvider: SpecialCandidateProvider {
            func provideCandidates(
                converter: KanaKanjiConverter, inputData: ComposingText, options: ConvertRequestOptions
            ) -> [Candidate] {
                [syntheticCandidate("感じ", "カンジ", count: 3)]
            }
        }
        let (shared, state, stub) = try makeRecordingState()
        defer { state.close() }
        var options = shared.serverConfig.genBaseConvertRequestOptions()
        options.specialCandidateProviders = [FixedProvider()]

        for (surface, expected) in [("感じ", 0), ("幹事", 1)] {
            try commitKanji(
                .fromConverter(syntheticCandidate(surface, "カンジ", count: 3)), kind: .commitCandidate, word: surface,
                in: state, stub: stub, request: (ComposingText(), options))
            XCTAssertEqual(state.createComposingTextInstanse().status, .success)
            XCTAssertEqual(stub.batches.count, expected, surface)
        }
    }

    /// 確定取消と破棄は、保留中の全確定の部分のみを捨てる
    func testUndoAndDiscardDropPendingNagamochiPart() throws {
        let (_, state, stub) = try makeRecordingState()
        defer { state.close() }
        let other = syntheticCandidate("感じ", "カンジ", count: 3)

        try commitKanji(.fromConverter(other), kind: .commitCandidate, word: "感じ", in: state, stub: stub)
        XCTAssertEqual(state.undoLastCommit(expectedCommittedText: "感じ", restoreLiveConversion: false).status, .success)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        try commitKanji(.fromConverter(other), kind: .commitCandidate, word: "感じ", in: state, stub: stub)
        state.discardPendingCommit()
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)

        XCTAssertTrue(stub.batches.isEmpty)
    }

    /// 部分確定の後の全確定を取り消しても、部分確定の内容は残り、再確定と合わせて一度のみ記録する
    func testPartialCommitAndRecommitAfterUndoAreRecordedOnce() throws {
        let (_, state, stub) = try makeRecordingState()
        defer { state.close() }

        func commitRemaining(_ surface: String) {
            stub.setZenzaiEnabled(false)
            XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
            state.currentCandidateList = [.fromConverter(syntheticCandidate(surface, "イイテンキ", count: 5))]
            stub.setZenzaiEnabled(true)
            XCTAssertEqual(
                state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: surface).status,
                .success)
        }

        _ = try typeAndConvert("きょうはいいてんき", in: state)
        state.currentCandidateList = [.fromConverter(syntheticCandidate("京は", "キョウハ", count: 4))]
        state.nagamochiTopCandidates = ["キョウハ": syntheticCandidate("今日は", "キョウハ", count: 4)]
        stub.setZenzaiEnabled(true)
        XCTAssertEqual(
            state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: "京は").status, .success)
        commitRemaining("いい転機")
        XCTAssertEqual(
            state.undoLastCommit(expectedCommittedText: "いい転機", restoreLiveConversion: false).status, .success)
        commitRemaining("いい天気")
        XCTAssertTrue(stub.batches.isEmpty)
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)

        XCTAssertEqual(stub.records, [["訂正:きょうはいいてんき>京はいい天気"]])
    }

    func testPartialCommitThenFullCommitUndoRestoresOnlyRemainingReading() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }

        let cands1 = try typeAndConvert("きょうはいいてんき", in: state)
        let partialIdx = try XCTUnwrap(cands1.candidates.indices.first { !cands1.candidates[$0].subHiragana.isEmpty })
        let remaining = cands1.candidates[partialIdx].subHiragana
        let partialRes = state.commitComposition(
            kind: .commitCandidate, candidateIndex: partialIdx, committedText: cands1.candidates[partialIdx].text)
        XCTAssertEqual(partialRes.status, .success)
        XCTAssertFalse(partialRes.commitCompositionResult.isFullCommit)

        // 残りを全確定して確定取消すると、残りの読みだけが復元される
        let cands2 = state.getCandidates(is_suggest: false).candidates
        let fullIdx = try XCTUnwrap(cands2.candidates.indices.first { cands2.candidates[$0].subHiragana.isEmpty })
        let fullWord = cands2.candidates[fullIdx].text
        let fullRes = state.commitComposition(kind: .commitCandidate, candidateIndex: fullIdx, committedText: fullWord)
        XCTAssertTrue(fullRes.commitCompositionResult.isFullCommit)

        let undoRes = state.undoLastCommit(expectedCommittedText: fullWord, restoreLiveConversion: false)
        XCTAssertEqual(undoRes.status, .success)
        let restored = undoRes.undoLastCommitResult.hiraganaWithCursor
        XCTAssertEqual(restored.beforeCursosr + restored.onCursor + restored.afterCursor, remaining)
    }

    func testCrossConnectionConfigDeleteAndClearSettleOrDiscardPendingCommit() throws {
        let shared = makeShared()
        let stateA = HazkeyServerState(shared: shared)
        let stateB = HazkeyServerState(shared: shared)
        defer { stateA.close(); stateB.close() }

        // 1. 接続Aの保留中に接続BがdeleteLearningEntriesを呼ぶと、検索の前に解決され、削除した学習が復活しない
        let c1 = try typeAndConvert("さくぶん", in: stateA)
        let i1 = try XCTUnwrap(c1.candidates.indices.first { c1.candidates[$0].subHiragana.isEmpty })
        let w1 = c1.candidates[i1].text
        XCTAssertEqual(stateA.commitComposition(kind: .commitCandidate, candidateIndex: i1, committedText: w1).status, .success)
        let deleted = try stateB.forgetLearningSurfaces([("さくぶん", w1)])
        XCTAssertGreaterThan(deleted, 0)
        XCTAssertEqual(stateA.saveLearningData().status, .success)
        XCTAssertEqual(try learningCount(reading: "さくぶん", word: w1, in: shared), 0)

        // 2. 接続Aの保留中に接続BがtoggleZenzaiを呼ぶと、接続Aの保留が解決される
        let c2 = try typeAndConvert("でんしゃ", in: stateA)
        let i2 = try XCTUnwrap(c2.candidates.indices.first { c2.candidates[$0].subHiragana.isEmpty })
        let w2 = c2.candidates[i2].text
        XCTAssertEqual(stateA.commitComposition(kind: .commitCandidate, candidateIndex: i2, committedText: w2).status, .success)
        XCTAssertEqual(stateB.serverConfig.toggleZenzai().status, .success)
        XCTAssertEqual(stateA.undoLastCommit(expectedCommittedText: w2, restoreLiveConversion: false).status, .failed)

        // 3. 接続Aの保留中に接続BがclearAllHistoryを呼ぶと、学習せずに破棄され、保存後も残らない
        let c3 = try typeAndConvert("としょかん", in: stateA)
        let i3 = try XCTUnwrap(c3.candidates.indices.first { c3.candidates[$0].subHiragana.isEmpty })
        let w3 = c3.candidates[i3].text
        XCTAssertEqual(stateA.commitComposition(kind: .commitCandidate, candidateIndex: i3, committedText: w3).status, .success)
        XCTAssertEqual(stateB.clearProfileLearningData().status, .success)
        XCTAssertEqual(stateA.saveLearningData().status, .success)
        XCTAssertEqual(try learningCount(reading: "としょかん", word: w3, in: shared), 0)

        // 4. 接続Aの保留中に接続BがsetConfigで別プロファイルへ切り替えると、新しいプロファイルへ混入しない
        var p1 = shared.serverConfig.currentProfile
        p1.profileID = "prof-a"; p1.useProfileIndependentHistory = true; p1.zenzaiEnable = false
        XCTAssertEqual(stateB.serverConfig.setCurrentConfig([], [p1], state: stateB).status, .success)
        let c4 = try typeAndConvert("たいよう", in: stateA)
        let i4 = try XCTUnwrap(c4.candidates.indices.first { c4.candidates[$0].subHiragana.isEmpty })
        let w4 = c4.candidates[i4].text
        XCTAssertEqual(stateA.commitComposition(kind: .commitCandidate, candidateIndex: i4, committedText: w4).status, .success)
        var p2 = p1; p2.profileID = "prof-b"
        XCTAssertEqual(stateB.serverConfig.setCurrentConfig([], [p2], state: stateB).status, .success)
        XCTAssertEqual(stateA.saveLearningData().status, .success)
        XCTAssertEqual(try learningCount(reading: "たいよう", word: w4, in: shared), 0)
    }

    private func connectUnixSocket(_ path: String) throws -> Int32 {
        let fd = socket(AF_UNIX, Int32(SOCK_STREAM.rawValue | SOCK_CLOEXEC.rawValue), 0)
        guard fd >= 0 else { throw POSIXError(.EIO) }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        path.withCString { src in
            withUnsafeMutableBytes(of: &addr.sun_path) { dst in
                if let base = dst.baseAddress {
                    _ = strncpy(base.assumingMemoryBound(to: CChar.self), src, dst.count - 1)
                }
            }
        }
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard rc == 0 else { close(fd); throw POSIXError(.ECONNREFUSED) }
        return fd
    }

    private func sendFramed(_ req: Hazkey_RequestEnvelope, over fd: Int32) throws {
        let body = try req.serializedData()
        var len = UInt32(body.count).bigEndian
        let frame = withUnsafeBytes(of: &len) { Data($0) } + body
        try frame.withUnsafeBytes { raw in
            var sent = 0
            while sent < raw.count {
                let n = Glibc.send(fd, raw.baseAddress!.advanced(by: sent), raw.count - sent, Int32(MSG_NOSIGNAL))
                guard n > 0 else { throw POSIXError(.EPIPE) }
                sent += n
            }
        }
    }

    private func readFramed(from fd: Int32) throws -> Hazkey_ResponseEnvelope {
        func readExact(_ count: Int) throws -> Data {
            var buf = Data(count: count)
            try buf.withUnsafeMutableBytes { raw in
                var got = 0
                while got < count {
                    let n = recv(fd, raw.baseAddress!.advanced(by: got), count - got, 0)
                    guard n > 0 else { throw POSIXError(.EIO) }
                    got += n
                }
            }
            return buf
        }
        let header = try readExact(4)
        let len = Int(header.withUnsafeBytes { $0.loadUnaligned(as: UInt32.self).bigEndian })
        return try Hazkey_ResponseEnvelope(serializedBytes: readExact(len))
    }

    private final class ForwardingServerDelegate: SocketManagerDelegate {
        let server: HazkeyServer
        var connectedFds: [Int32] = []
        init(_ server: HazkeyServer) { self.server = server }
        func socketManager(_ manager: SocketManager, didReceiveData data: Data, from clientFd: Int32) -> Data {
            server.socketManager(manager, didReceiveData: data, from: clientFd)
        }
        func socketManager(_ manager: SocketManager, clientDidConnect clientFd: Int32) {
            connectedFds.append(clientFd)
            server.socketManager(manager, clientDidConnect: clientFd)
        }
        func socketManager(_ manager: SocketManager, clientDidDisconnect clientFd: Int32) {
            server.socketManager(manager, clientDidDisconnect: clientFd)
        }
        func socketManager(_ manager: SocketManager, canReclaimIdleClient clientFd: Int32) -> Bool {
            server.socketManager(manager, canReclaimIdleClient: clientFd)
        }
        var hasIdleWork: Bool { server.hasIdleWork }
        func socketManagerDidBecomeIdle() { server.socketManagerDidBecomeIdle() }
    }

    func testOtherClientDisconnectOnRealSocketsPreservesPendingCommitUndo() throws {
        let server = HazkeyServer()
        let shared = makeShared()
        server.shared = shared
        let sockPath = try XCTUnwrap(tempRoot).appendingPathComponent("runtime/disconnect-test.sock").path
        let manager = SocketManager(socketPath: sockPath)
        try manager.setupSocket()
        defer { manager.closeSocket() }
        let delegate = ForwardingServerDelegate(server)
        manager.delegate = delegate

        let fdA = try connectUnixSocket(sockPath)
        defer { close(fdA) }
        manager.handleNewConnection()
        var fdB: Int32 = try connectUnixSocket(sockPath)
        defer { if fdB >= 0 { close(fdB) } }
        manager.handleNewConnection()
        XCTAssertEqual(delegate.connectedFds.count, 2)
        let serverFdA = delegate.connectedFds[0]
        let serverFdB = delegate.connectedFds[1]

        func rpc(_ req: Hazkey_RequestEnvelope, clientFd: Int32, serverFd: Int32) throws -> Hazkey_ResponseEnvelope {
            try sendFramed(req, over: clientFd)
            manager.handleClientData(serverFd)
            return try readFramed(from: clientFd)
        }

        // クライアントAで「てんき」を全確定 (学習は保留中)
        XCTAssertEqual(try rpc(.with { $0.newComposingText = .init() }, clientFd: fdA, serverFd: serverFdA).status, .success)
        for ch in "てんき" {
            XCTAssertEqual(try rpc(.with { $0.inputChar = .with { $0.text = String(ch) } }, clientFd: fdA, serverFd: serverFdA).status, .success)
        }
        let cands = try rpc(.with { $0.getCandidates = .with { $0.isSuggest = false } }, clientFd: fdA, serverFd: serverFdA).candidates
        let idx = try XCTUnwrap(cands.candidates.indices.first { cands.candidates[$0].subHiragana.isEmpty })
        let word = cands.candidates[idx].text
        let commitRes = try rpc(.with {
            $0.commitComposition = .with {
                $0.kind = .commitCandidate; $0.candidateIndex = Int32(idx); $0.committedText = word
            }
        }, clientFd: fdA, serverFd: serverFdA)
        XCTAssertEqual(commitRes.status, .success)
        XCTAssertTrue(commitRes.commitCompositionResult.isFullCommit)

        // 別クライアントBが切断しても、Aの保留確定は解決・学習されない
        close(fdB)
        fdB = -1
        manager.handleClientData(serverFdB)

        // Bの切断後もAの確定取消は成功し、続く保存でもAの語は学習されない
        let undoRes = try rpc(.with {
            $0.undoLastCommit = .with { $0.expectedCommittedText = word; $0.restoreLiveConversion = false }
        }, clientFd: fdA, serverFd: serverFdA)
        XCTAssertEqual(undoRes.status, .success)
        XCTAssertEqual(undoRes.undoLastCommitResult.hiraganaWithCursor.beforeCursosr, "てんき")
        XCTAssertEqual(try rpc(.with { $0.saveLearningData = .init() }, clientFd: fdA, serverFd: serverFdA).status, .success)
        XCTAssertEqual(try learningCount(reading: "てんき", word: word, in: shared), 0)
    }

    func testInvalidCommitRejectedWithoutSettlingPendingCommitAndTextMustMatch() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }

        let cands = try typeAndConvert("てんき", in: state)
        let idx = try XCTUnwrap(cands.candidates.indices.first { cands.candidates[$0].subHiragana.isEmpty })
        let word = cands.candidates[idx].text

        // 候補の表記と一致しないcommittedTextは拒否され、組成と候補が維持される
        XCTAssertEqual(state.commitComposition(kind: .commitCandidate, candidateIndex: idx, committedText: "不一致表記").status, .failed)
        XCTAssertEqual(state.composingText.value.toHiragana(), "てんき")
        // 空本文も拒否される
        XCTAssertEqual(state.commitComposition(kind: .commitCandidate, candidateIndex: idx, committedText: "").status, .failed)
        XCTAssertEqual(state.composingText.value.toHiragana(), "てんき")

        // 正常に全確定して保留を作る
        XCTAssertEqual(state.commitComposition(kind: .commitCandidate, candidateIndex: idx, committedText: word).status, .success)
        // 不正種別・空本文・無効候補は旧保留を解決せずに拒否する
        XCTAssertEqual(state.commitComposition(kind: .unspecified, candidateIndex: -1, committedText: "x").status, .failed)
        XCTAssertEqual(state.commitComposition(kind: .commitRaw, candidateIndex: -1, committedText: "").status, .failed)
        XCTAssertEqual(state.commitComposition(kind: .commitCandidate, candidateIndex: 99, committedText: word).status, .failed)
        XCTAssertEqual(state.deleteCandidateLearningData(candidateIndex: 99).status, .failed)
        // 空の一括削除と、学習メモリを照会できない一括削除も旧保留を解決しない
        XCTAssertEqual(try shared.forgetLearningSurfaces([]), 0)
        XCTAssertEqual(try shared.forgetLearningEntries([]), 0)
        shared.learningSurfaceKeyLookup = { _ in throw CocoaError(.fileReadUnknown) }
        XCTAssertThrowsError(try shared.forgetLearningSurfaces([(reading: "テンキ", word: word)]))
        XCTAssertThrowsError(try shared.forgetLearningEntries([(reading: "テンキ", word: word, lcid: 0, rcid: 0)]))
        shared.learningSurfaceKeyLookup = nil
        // 元の保留はそのまま確定取消できる
        XCTAssertEqual(state.undoLastCommit(expectedCommittedText: word, restoreLiveConversion: false).status, .success)
    }

    func testUndoRequiresExactUtf8ByteMatch() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }

        let nfc = "\u{304C}"        // が (NFC)
        let nfd = "\u{304B}\u{3099}" // か + 結合濁点 (NFD, 正準等価だが別UTF-8バイト列)
        XCTAssertEqual(nfc, nfd)
        XCTAssertFalse(nfc.utf8.elementsEqual(nfd.utf8))

        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        XCTAssertEqual(state.inputChar(inputString: nfc).status, .success)
        XCTAssertEqual(state.commitComposition(kind: .commitRaw, candidateIndex: -1, committedText: nfc).status, .success)

        // NFDの表記は拒否され、保留を維持する
        XCTAssertEqual(state.undoLastCommit(expectedCommittedText: nfd, restoreLiveConversion: false).status, .failed)
        // 元のNFCのバイト列では成功する
        XCTAssertEqual(state.undoLastCommit(expectedCommittedText: nfc, restoreLiveConversion: false).status, .success)
    }

    func testLiveTextIndexMatchesFullReadingAndRejectsPartialLiveCommit() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }

        // 「きょうはいいてんき」から部分消費候補と全読み消費候補を取得して固定フィクスチャを組む
        let cands = try typeAndConvert("きょうはいいてんき", in: state)
        let partialIdx = try XCTUnwrap(cands.candidates.indices.first { !cands.candidates[$0].subHiragana.isEmpty })
        let fullIdx = try XCTUnwrap(cands.candidates.indices.first { cands.candidates[$0].subHiragana.isEmpty })
        let list = try XCTUnwrap(state.currentCandidateList)
        guard case .fromConverter(let partialCand) = list[partialIdx],
              case .fromConverter(let fullCand) = list[fullIdx]
        else {
            XCTFail("Expected converter candidates")
            return
        }

        // 先頭に「同じ表記だが読み消費量が少ない部分候補」、後ろに「全読み一致候補」を並べたフィクスチャ
        let sameTextPartial = Candidate(
            text: fullCand.text,
            value: partialCand.value,
            composingCount: partialCand.composingCount,
            lastMid: partialCand.lastMid,
            data: partialCand.data)
        let fixture: [DisplayedCandidate] = [.fromConverter(sameTextPartial), .fromConverter(fullCand)]
        let readingLen = "きょうはいいてんき".count
        XCTAssertEqual(
            HazkeyServerState.matchingFullReadingLiveIndex(in: fixture, text: fullCand.text, readingLength: readingLen),
            1)

        // 正準等価でもUTF-8バイト列が異なる先行候補 (NFDとNFC) は再利用しない
        let nfcCand = Candidate(
            text: "\u{304C}", value: fullCand.value, composingCount: fullCand.composingCount,
            lastMid: fullCand.lastMid, data: fullCand.data)
        let nfdCand = Candidate(
            text: "\u{304B}\u{3099}", value: fullCand.value, composingCount: fullCand.composingCount,
            lastMid: fullCand.lastMid, data: fullCand.data)
        let canonFixture: [DisplayedCandidate] = [.fromConverter(nfdCand), .fromConverter(nfcCand)]
        XCTAssertEqual(
            HazkeyServerState.matchingFullReadingLiveIndex(in: canonFixture, text: "\u{304C}", readingLength: readingLen),
            1)

        // COMMIT_LIVEは部分消費の候補を拒否して組成を維持し、全読み一致の候補だけを全確定する
        state.currentCandidateList = fixture
        XCTAssertEqual(
            state.commitComposition(kind: .commitLive, candidateIndex: 0, committedText: fullCand.text).status,
            .failed)
        XCTAssertEqual(state.composingText.value.toHiragana(), "きょうはいいてんき")
        let liveRes = state.commitComposition(kind: .commitLive, candidateIndex: 1, committedText: fullCand.text)
        XCTAssertEqual(liveRes.status, .success)
        XCTAssertTrue(liveRes.commitCompositionResult.isFullCommit)
    }
}
