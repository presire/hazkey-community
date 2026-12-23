import Foundation
import Glibc
import SwiftProtobuf
import XCTest

@testable import hazkey_server

final class PerfProbeTests: XCTestCase {
    func testDisabledZenzaiEmitsOffMarkerAndCandidateStages() throws {
        let run = try runCorpus(zenzaiEnabled: false)
        let candidateEvents = run.events.filter { $0["type"] as? String == "getCandidates" }
        XCTAssertFalse(candidateEvents.isEmpty)
        for event in candidateEvents {
            XCTAssertEqual(event["zenzai"] as? String, "off")
            let stages = try XCTUnwrap(event["stages"] as? [String: Any])
            XCTAssertNotNil(stages["candidate_generation_ms"])
            XCTAssertNil(stages["zenzai_inference_ms"])
            XCTAssertNotNil(stages["main_conversion_ms"])
            XCTAssertNotNil(stages["akkc_call_ms"])
            XCTAssertNotNil(stages["akkc_zenzai_search_ms"])
            for key in stages.keys {
                XCTAssertFalse(key.hasPrefix("zenzai_"), key)
                XCTAssertFalse(key.hasPrefix("llama_"), key)
                XCTAssertFalse(key.hasPrefix("aux_zenzai_"), key)
                XCTAssertFalse(key.hasPrefix("aux_llama_"), key)
            }
            let counters = try XCTUnwrap(event["counters"] as? [String: Any])
            XCTAssertNotNil(counters["akkc_lattice_all_count"])
            // ニューラル変換を通らない場合、読みの長さは記録されない
            XCTAssertEqual(counters["akkc_reading_length"] as? Int, 0)
            XCTAssertEqual(counters["akkc_constraint_give_up_count"] as? Int, 0)
            XCTAssertNotNil(counters["typo_budget_cut_count"])
            for key in counters.keys {
                XCTAssertFalse(key.hasPrefix("zenzai_"), key)
                XCTAssertFalse(key.hasPrefix("llama_"), key)
                XCTAssertFalse(key.hasPrefix("aux_zenzai_"), key)
                XCTAssertFalse(key.hasPrefix("aux_llama_"), key)
            }
        }
        try writeEvidence(named: "task-2-failure.txt", lines: run.rawLines)
    }

    func testRecordsCommitSettleStageOnInputAfterCommit() throws {
        try withServer(zenzaiEnabled: false) { client, evidenceURL in
            func send(_ build: (inout Hazkey_RequestEnvelope) -> Void) throws -> Hazkey_ResponseEnvelope {
                var request = Hazkey_RequestEnvelope()
                build(&request)
                let response = try client.send(request)
                XCTAssertEqual(response.status, .success)
                return response
            }
            _ = try send { $0.newComposingText = Hazkey_Commands_NewComposingText() }
            _ = try send { $0.inputChar = .with { $0.text = "か" } }
            let candidatesResponse = try send { $0.getCandidates = .with { $0.isSuggest = false } }
            guard case .candidates(let candidates)? = candidatesResponse.payload,
                let firstCandidate = candidates.candidates.first
            else {
                return XCTFail("候補が返らない")
            }
            _ = try send {
                $0.commitComposition = .with {
                    $0.kind = .commitCandidate
                    $0.candidateIndex = 0
                    $0.committedText = firstCandidate.text
                }
            }
            _ = try send { $0.inputChar = .with { $0.text = "な" } }

            let events = try self.readEvents(at: evidenceURL)
            let inputEvents = events.filter { $0["type"] as? String == "inputChar" }
            XCTAssertEqual(inputEvents.count, 2)
            let firstStages = inputEvents.first?["stages"] as? [String: Any]
            XCTAssertNil(firstStages?["commit_settle_ms"])
            let settleStages = inputEvents.last?["stages"] as? [String: Any]
            XCTAssertNotNil(settleStages?["commit_settle_ms"])
        }
    }

    func testLabelsLearningRequestsByType() throws {
        try withServer(zenzaiEnabled: false) { client, evidenceURL in
            func send(_ build: (inout Hazkey_RequestEnvelope) -> Void) throws {
                var request = Hazkey_RequestEnvelope()
                build(&request)
                _ = try client.send(request)
            }
            try send { $0.newComposingText = Hazkey_Commands_NewComposingText() }
            try send { $0.inputChar = .with { $0.text = "か" } }
            try send { $0.getCandidates = .with { $0.isSuggest = false } }
            try send { $0.deleteCandidateLearningData = .with { $0.index = 0 } }
            try send { $0.getLearningHistory = .with { $0.limit = 10 } }
            try send { $0.deleteLearningEntries = Hazkey_Config_DeleteLearningEntries() }

            let events = try self.readEvents(at: evidenceURL)
            for type in ["deleteCandidateLearningData", "getLearningHistory", "deleteLearningEntries"] {
                XCTAssertEqual(events.filter { $0["type"] as? String == type }.count, 1, type)
            }
            XCTAssertEqual(events.filter { $0["type"] as? String == "none" }.count, 0)
        }
    }

    func testCountsIdenticalCandidateRequestsAndDuplicateSetContext() throws {
        let temporaryRoot = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: temporaryRoot) }
        for name in ["runtime", "data", "config", "cache", "state"] {
            try FileManager.default.createDirectory(
                at: temporaryRoot.appendingPathComponent(name, isDirectory: true),
                withIntermediateDirectories: true)
        }
        let evidenceURL = temporaryRoot.appendingPathComponent("evidence.jsonl")
        let process = try startServer(root: temporaryRoot, evidenceURL: evidenceURL)
        defer {
            process.terminate()
            process.waitUntilExit()
        }
        let socketPath = temporaryRoot.appendingPathComponent(
            "runtime/hazkey-community-server.\(getuid()).sock").path
        TestTempRoot.requireFitsInSunPath(socketPath)
        let client = try connectClient(process: process, socketPath: socketPath)
        defer { client.close() }
        try setDeterministicProfile(client: client, zenzaiEnabled: false)

        func send(_ build: (inout Hazkey_RequestEnvelope) -> Void) throws {
            var request = Hazkey_RequestEnvelope()
            build(&request)
            XCTAssertEqual(try client.send(request).status, .success)
        }
        func setContext(_ text: String, _ anchor: Int32) throws {
            try send { $0.setContext = .with { $0.context = text; $0.anchor = anchor } }
        }
        func getCandidates(isSuggest: Bool) throws {
            try send { $0.getCandidates = .with { $0.isSuggest = isSuggest } }
        }

        try send { $0.newComposingText = Hazkey_Commands_NewComposingText() }
        try setContext("前の文", 3)
        try setContext("前の文", 3)
        try setContext("前の文", 2)
        try send { $0.inputChar = .with { $0.text = "か" } }
        try getCandidates(isSuggest: false)
        try getCandidates(isSuggest: false)
        try getCandidates(isSuggest: true)
        try send { $0.inputChar = .with { $0.text = "な" } }
        try getCandidates(isSuggest: true)
        try send { $0.newComposingText = Hazkey_Commands_NewComposingText() }
        try setContext("前の文", 2)

        let events = try String(contentsOf: evidenceURL, encoding: .utf8)
            .split(separator: "\n")
            .map { try parseJSONLine(String($0)) }
        func counter(_ type: String, _ name: String) -> [Int?] {
            events.filter { $0["type"] as? String == type }
                .map { ($0["counters"] as? [String: Int])?[name] }
        }
        XCTAssertEqual(counter("setContext", "set_context_duplicate"), [0, 1, 0, 0])
        XCTAssertEqual(counter("getCandidates", "identical_request"), [0, 1, 0, 0])
        XCTAssertEqual(counter("getCandidates", "zenzai_inference_count"), [nil, nil, nil, nil])
    }

    func testKeepsServingAfterEvidenceWriteFailure() throws {
        // ulimit -fの単位が512バイトと1024バイトのどちらでも、上限は伸ばした後の大きさを下回る
        let fileSizeLimit = 32_768
        let extendedSize: UInt64 = 64 * 1024 * 1024
        let errorLogName = "stderr.log"
        try withServerProcess(
            zenzaiEnabled: false, fileSizeLimit: fileSizeLimit, errorLogName: errorLogName
        ) { client, evidenceURL, process in
            func send(_ build: (inout Hazkey_RequestEnvelope) -> Void) throws -> Hazkey_ResponseEnvelope {
                var request = Hazkey_RequestEnvelope()
                build(&request)
                let response = try client.send(request)
                XCTAssertEqual(response.status, .success)
                return response
            }
            func inputAndConvert(_ text: String) throws {
                _ = try send { $0.inputChar = .with { $0.text = text } }
                let response = try send { $0.getCandidates = .with { $0.isSuggest = false } }
                guard case .candidates(let result)? = response.payload else {
                    return XCTFail("候補が返らない")
                }
                XCTAssertFalse(result.candidates.isEmpty)
                XCTAssertTrue(process.isRunning)
            }
            func setEvidenceSize(_ size: UInt64) throws {
                let handle = try FileHandle(forWritingTo: evidenceURL)
                defer { try? handle.close() }
                try handle.truncate(atOffset: size)
            }

            // 正の対照として、失敗させる前は書き込めていることを確かめる
            _ = try send { $0.newComposingText = Hazkey_Commands_NewComposingText() }
            try inputAndConvert("か")
            let types = try self.readEvents(at: evidenceURL).compactMap { $0["type"] as? String }
            XCTAssertTrue(types.contains("inputChar"))
            XCTAssertTrue(types.contains("getCandidates"))

            // 上限を超える大きさの疎なファイルにし、次の追記をEFBIGで失敗させる
            try setEvidenceSize(extendedSize)
            try inputAndConvert("な")

            // 再び書ける状態へ戻しても、追記は再開しない
            try setEvidenceSize(0)
            try inputAndConvert("し")
            XCTAssertTrue(try Data(contentsOf: evidenceURL).isEmpty)

            // 警告は応答の送信より前に出力されるため、最後の応答の後に読む
            let errorLogURL = evidenceURL.deletingLastPathComponent().appendingPathComponent(errorLogName)
            let errorLog = String(decoding: try Data(contentsOf: errorLogURL), as: UTF8.self)
            let warnings = errorLog.components(separatedBy: "Failed to write HAZKEY_PERF_EVIDENCE").count - 1
            XCTAssertEqual(warnings, 1, errorLog)
        }
    }

    private var packageRoot: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
    }

    private var evidenceDirectory: URL {
        packageRoot.appendingPathComponent(".build/evidence/hazkey-performance", isDirectory: true)
    }

    /// 単一の要求列を送る試験向けに一時サーバを起動する
    ///
    /// - Parameters:
    ///   - zenzaiEnabled: Zenzaiを有効にするかどうか
    ///   - body: 接続済みのクライアントと証跡のファイルを受け取る試験の本体
    /// - Throws: 起動、接続、または本体の処理に失敗した場合
    private func withServer(
        zenzaiEnabled: Bool,
        _ body: (_ client: EnvelopeClient, _ evidenceURL: URL) throws -> Void
    ) throws {
        try withServerProcess(zenzaiEnabled: zenzaiEnabled) { client, evidenceURL, _ in
            try body(client, evidenceURL)
        }
    }

    /// 一時サーバを起動し、そのプロセスも本体へ渡す
    ///
    /// - Parameters:
    ///   - zenzaiEnabled: Zenzaiを有効にするかどうか
    ///   - fileSizeLimit: サーバへ課す`ulimit -f`の値、nilの場合は制限しない
    ///   - errorLogName: サーバの標準エラー出力を保存する一時ルート内 (証跡と同じ場所) のファイル名、nilの場合は引き継ぐ
    ///   - body: 接続済みのクライアント、証跡のファイル、サーバのプロセスを受け取る試験の本体
    /// - Throws: 起動、接続、または本体の処理に失敗した場合
    private func withServerProcess(
        zenzaiEnabled: Bool,
        fileSizeLimit: Int? = nil,
        errorLogName: String? = nil,
        _ body: (_ client: EnvelopeClient, _ evidenceURL: URL, _ process: Process) throws -> Void
    ) throws {
        let temporaryRoot = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: temporaryRoot) }
        for name in ["runtime", "data", "config", "cache", "state"] {
            try FileManager.default.createDirectory(
                at: temporaryRoot.appendingPathComponent(name, isDirectory: true),
                withIntermediateDirectories: true)
        }
        let evidenceURL = temporaryRoot.appendingPathComponent("evidence.jsonl")
        let process = try startServer(
            root: temporaryRoot, evidenceURL: evidenceURL, fileSizeLimit: fileSizeLimit,
            errorLogURL: errorLogName.map { temporaryRoot.appendingPathComponent($0) })
        defer {
            process.terminate()
            process.waitUntilExit()
        }
        let socketPath = temporaryRoot.appendingPathComponent(
            "runtime/hazkey-community-server.\(getuid()).sock").path
        TestTempRoot.requireFitsInSunPath(socketPath)
        let client = try connectClient(process: process, socketPath: socketPath)
        defer { client.close() }
        try setDeterministicProfile(client: client, zenzaiEnabled: zenzaiEnabled)
        try body(client, evidenceURL, process)
    }

    /// 証跡のファイルを読み、各行をJSONとして解釈する
    ///
    /// - Parameter evidenceURL: 証跡のファイル
    /// - Returns: 各行のJSONの辞書
    /// - Throws: 読み込みまたはJSONの解釈に失敗した場合
    private func readEvents(at evidenceURL: URL) throws -> [[String: Any]] {
        try String(contentsOf: evidenceURL, encoding: .utf8)
            .split(separator: "\n")
            .map { try parseJSONLine(String($0)) }
    }

    private func runCorpus(zenzaiEnabled: Bool) throws -> ProbeRun {
        let temporaryRoot = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: temporaryRoot) }
        for name in ["runtime", "data", "config", "cache", "state"] {
            try FileManager.default.createDirectory(
                at: temporaryRoot.appendingPathComponent(name, isDirectory: true),
                withIntermediateDirectories: true)
        }
        let evidenceURL = temporaryRoot.appendingPathComponent("evidence.jsonl")
        let process = try startServer(root: temporaryRoot, evidenceURL: evidenceURL)
        defer {
            process.terminate()
            process.waitUntilExit()
        }

        let socketPath = temporaryRoot.appendingPathComponent(
            "runtime/hazkey-community-server.\(getuid()).sock").path
        TestTempRoot.requireFitsInSunPath(socketPath)
        let client = try connectClient(process: process, socketPath: socketPath)
        defer { client.close() }
        try setDeterministicProfile(client: client, zenzaiEnabled: zenzaiEnabled)
        try replayCorpus(client: client)
        try replayCorpus(client: client)

        let rawLines = try String(contentsOf: evidenceURL, encoding: .utf8)
            .split(separator: "\n")
            .map(String.init)
        let events = try rawLines.map(parseJSONLine)
        return ProbeRun(rawLines: rawLines, events: events)
    }

    /// 一時ルートを使用するサーバを起動する
    ///
    /// - Parameters:
    ///   - root: サーバの各ディレクトリを置く一時ルート
    ///   - evidenceURL: 証跡のファイル
    ///   - fileSizeLimit: `ulimit -f`の値、nilの場合は制限しない
    ///   - errorLogURL: 標準エラー出力の保存先、nilの場合は引き継ぐ
    /// - Returns: 起動したサーバ
    /// - Throws: 実行ファイルの用意、保存先を開く処理、または起動に失敗した場合
    private func startServer(
        root: URL, evidenceURL: URL, fileSizeLimit: Int? = nil, errorLogURL: URL? = nil
    ) throws -> Process {
        let executable = try serverExecutable()
        let process = Process()
        if let fileSizeLimit {
            // SIGXFSZの無視と上限はexecの後も引き継がれ、PIDはサーバ自身のものになる
            process.executableURL = URL(fileURLWithPath: "/bin/sh")
            process.arguments = [
                "-c", "trap '' XFSZ && ulimit -f \(fileSizeLimit) && exec \"$0\"", executable.path,
            ]
        } else {
            process.executableURL = executable
        }
        var errorLog: FileHandle?
        if let errorLogURL {
            try Data().write(to: errorLogURL)
            errorLog = try FileHandle(forWritingTo: errorLogURL)
            process.standardError = errorLog
        }
        defer { try? errorLog?.close() }
        process.currentDirectoryURL = packageRoot
        var environment = ProcessInfo.processInfo.environment
        environment["XDG_RUNTIME_DIR"] = root.appendingPathComponent("runtime").path
        environment["XDG_DATA_HOME"] = root.appendingPathComponent("data").path
        environment["XDG_CONFIG_HOME"] = root.appendingPathComponent("config").path
        environment["XDG_CACHE_HOME"] = root.appendingPathComponent("cache").path
        // 学習の状態を利用者の状態ディレクトリと共有せず、一時ルートへ固定する
        environment["XDG_STATE_HOME"] = root.appendingPathComponent("state").path
        environment["HOME"] = root.path
        environment["HAZKEY_PERF_EVIDENCE"] = evidenceURL.path
        environment["HAZKEY_DICTIONARY"] = packageRoot
            .appendingPathComponent("azooKey_dictionary_storage/Dictionary").path
        process.environment = environment
        try process.run()
        return process
    }

    private func serverExecutable() throws -> URL {
        if let executable = TestServerBinary.resolve(packageRoot: packageRoot) {
            return executable
        }
        let build = Process()
        build.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        build.arguments = ["swift", "build", "--traits", "ZenzaiSupport"]
        build.currentDirectoryURL = packageRoot
        try build.run()
        build.waitUntilExit()
        guard build.terminationStatus == 0,
              let rebuilt = TestServerBinary.resolve(packageRoot: packageRoot)
        else { throw ProbeError.serverBuildFailed }
        return rebuilt
    }

    /// サーバへ接続できるまで期限付きで再試行する
    ///
    /// 起動直後はlistenが終わっていない場合があるため、接続の失敗を短い間隔で繰り返す
    /// サーバの子プロセスが先に終了した場合は直ちに失敗する
    ///
    /// - Parameters:
    ///   - process: 起動したサーバ
    ///   - socketPath: 接続先のソケット
    /// - Returns: 接続済みのクライアント
    /// - Throws: サーバの早期終了、または120秒のタイムアウト
    private func connectClient(process: Process, socketPath: String) throws -> EnvelopeClient {
        let deadline = Date().addingTimeInterval(120)
        while Date() < deadline {
            do {
                return try EnvelopeClient(socketPath: socketPath)
            } catch {
                if !process.isRunning {
                    throw ProbeError.serverExited(process.terminationStatus)
                }
                RunLoop.current.run(until: Date().addingTimeInterval(0.05))
            }
        }
        throw ProbeError.socketTimeout(socketPath)
    }

    private func setDeterministicProfile(client: EnvelopeClient, zenzaiEnabled: Bool) throws {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.useInputHistory = false
        profile.useUserDictionary = false
        profile.zenzaiEnable = zenzaiEnabled
        var request = Hazkey_RequestEnvelope()
        request.setConfig = Hazkey_Config_SetConfig.with { $0.profiles = [profile] }
        XCTAssertEqual(try client.send(request).status, .success)
    }

    private func replayCorpus(client: EnvelopeClient) throws {
        for fixture in [
            CorpusFixtures.fullConversion,
            CorpusFixtures.suggestion,
            CorpusFixtures.prefixConversion,
            CorpusFixtures.kanaNumber,
            CorpusFixtures.relativeDate,
            CorpusFixtures.nonLearnableCommit,
        ] {
            var newComposing = Hazkey_RequestEnvelope()
            newComposing.newComposingText = Hazkey_Commands_NewComposingText()
            XCTAssertEqual(try client.send(newComposing).status, .success, fixture.name)
            for character in fixture.reading {
                var input = Hazkey_RequestEnvelope()
                input.inputChar = Hazkey_Commands_InputChar.with { $0.text = String(character) }
                XCTAssertEqual(try client.send(input).status, .success, fixture.name)
            }
            if case .prefix(let offset) = fixture.request {
                var move = Hazkey_RequestEnvelope()
                move.moveCursor = Hazkey_Commands_MoveCursor.with { $0.offset = Int32(offset) }
                XCTAssertEqual(try client.send(move).status, .success, fixture.name)
            }
            var hiragana = Hazkey_RequestEnvelope()
            hiragana.getHiraganaWithCursor = Hazkey_Commands_GetHiraganaWithCursor()
            XCTAssertEqual(try client.send(hiragana).status, .success, fixture.name)
            for isSuggestion in [false, true] {
                var candidates = Hazkey_RequestEnvelope()
                candidates.getCandidates = Hazkey_Commands_GetCandidates.with {
                    $0.isSuggest = isSuggestion
                }
                XCTAssertEqual(try client.send(candidates).status, .success, fixture.name)
            }
        }
    }

    private func parseJSONLine(_ line: String) throws -> [String: Any] {
        guard let object = try JSONSerialization.jsonObject(with: Data(line.utf8)) as? [String: Any] else {
            throw ProbeError.invalidEvidence
        }
        return object
    }

    private func writeEvidence(named name: String, lines: [String]) throws {
        try FileManager.default.createDirectory(at: evidenceDirectory, withIntermediateDirectories: true)
        try lines.joined(separator: "\n").appending("\n").write(
            to: evidenceDirectory.appendingPathComponent(name), atomically: true, encoding: .utf8)
    }
}

private struct ProbeRun {
    let rawLines: [String]
    let events: [[String: Any]]
}

private enum ProbeError: Error {
    case invalidEvidence
    case serverBuildFailed
    case socketTimeout(String)
    // 接続前の子プロセスの異常終了を区別する
    case serverExited(Int32)
}

private final class EnvelopeClient {
    private var fileDescriptor: Int32

    init(socketPath: String) throws {
        let descriptor = socket(AF_UNIX, Int32(SOCK_STREAM.rawValue), 0)
        guard descriptor >= 0 else { throw ProbeError.socketTimeout(socketPath) }
        var timeout = timeval(tv_sec: 30, tv_usec: 0)
        guard setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size)) == 0 else {
            Glibc.close(descriptor)
            throw ProbeError.socketTimeout(socketPath)
        }
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        _ = socketPath.withCString { pointer in
            strncpy(&address.sun_path.0, pointer, MemoryLayout.size(ofValue: address.sun_path) - 1)
        }
        let connected = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard connected == 0 else {
            Glibc.close(descriptor)
            throw ProbeError.socketTimeout(socketPath)
        }
        fileDescriptor = descriptor
    }

    deinit { close() }

    func close() {
        if fileDescriptor >= 0 {
            Glibc.close(fileDescriptor)
            fileDescriptor = -1
        }
    }

    func send(_ request: Hazkey_RequestEnvelope) throws -> Hazkey_ResponseEnvelope {
        let body = try request.serializedData()
        var length = UInt32(body.count).bigEndian
        try writeAll(Data(bytes: &length, count: MemoryLayout<UInt32>.size))
        try writeAll(body)
        let header = try readAll(count: MemoryLayout<UInt32>.size)
        let responseLength = header.withUnsafeBytes { $0.load(as: UInt32.self).bigEndian }
        return try Hazkey_ResponseEnvelope(serializedBytes: readAll(count: Int(responseLength)))
    }

    private func writeAll(_ data: Data) throws {
        try data.withUnsafeBytes { rawBuffer in
            var offset = 0
            while offset < rawBuffer.count {
                let written = write(fileDescriptor, rawBuffer.baseAddress!.advanced(by: offset), rawBuffer.count - offset)
                guard written > 0 else { throw ProbeError.invalidEvidence }
                offset += written
            }
        }
    }

    private func readAll(count: Int) throws -> Data {
        var data = Data(count: count)
        try data.withUnsafeMutableBytes { rawBuffer in
            var offset = 0
            while offset < rawBuffer.count {
                let readCount = read(fileDescriptor, rawBuffer.baseAddress!.advanced(by: offset), rawBuffer.count - offset)
                guard readCount > 0 else { throw ProbeError.invalidEvidence }
                offset += readCount
            }
        }
        return data
    }
}
