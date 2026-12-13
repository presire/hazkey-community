import Foundation
import Glibc
import SwiftProtobuf
import XCTest

@testable import hazkey_server

/// バックエンドプローブの失敗後に実サーバがCPU専用を維持することを、別プロセスの実サーバで確かめる
///
/// 一時ディレクトリに偽の[libggml-vulkan.so]を置き、そのコンストラクタで[HAZKEY_FAKE_VULKAN_MARKER]のパスへPIDを追記する
///
/// [HAZKEY_FAKE_VULKAN_ABORT]が[1]のときは[abort]するため、プローブの子プロセスだけをクラッシュさせられる
///
/// - Note: 本体は変更せず、[GGML_BACKEND_DIR]を偽ライブラリのあるディレクトリへ差し替えて観測する
final class RealServerBackendFallbackTests: XCTestCase {
    /// 偽ライブラリがPIDを追記するファイルのパスを渡す環境変数
    private static let markerEnvironmentKey = "HAZKEY_FAKE_VULKAN_MARKER"
    /// 偽ライブラリが[abort]するかどうかを渡す環境変数
    private static let abortEnvironmentKey = "HAZKEY_FAKE_VULKAN_ABORT"
    /// モデルを使わない試験で[HAZKEY_ZENZAI_MODEL]へ渡す存在しないパス
    private static let missingModelPath = "/nonexistent/hazkey-backend-fallback-test.gguf"
    /// 実モデルの試験を有効にする環境変数
    private static let realServerEnvironmentKey = "HAZKEY_BACKEND_FALLBACK_REAL_SERVER"

    /// 偽のバックエンドディレクトリと、サーバへ渡す環境変数の組
    private struct FakeBackendFixture {
        /// 偽の[libggml-vulkan.so]とCPUライブラリのリンクを置いたディレクトリ
        let directory: URL
        /// 偽ライブラリがPIDを追記するファイル
        let marker: URL
        /// サーバへ追加で渡す環境変数
        let environment: [String: String]
        /// 後始末で削除する一時ルート
        let root: URL

        /// 一時ルートを削除する
        func cleanup() {
            try? FileManager.default.removeItem(at: root)
        }
    }

    /// 試験の前提が満たせなかったことを表す
    private struct FallbackTestError: Error, CustomStringConvertible {
        /// 観測した内容
        let message: String
        var description: String { message }
    }

    /// プローブの子プロセスがクラッシュしたとき、実サーバがCPU専用へ縮退して維持することを確かめる
    ///
    /// 偽ライブラリは[abort]するため、実サーバが偽ライブラリを読み込んでいた場合はテストランナーではなく実サーバが終了する
    func testCrashedProbeFallsBackToCPUOnlyAndStaysCPUOnly() throws {
        let fixture = try makeFakeBackendFixture(aborting: true)
        defer { fixture.cleanup() }
        let session = try RealServerSession.launch(
            modelPath: Self.missingModelPath, reuse: false,
            extraEnvironment: fixture.environment,
            backendDirectoryOverride: fixture.directory.path,
            initialProfiles: [Self.zenzaiDisabledProfile()])
        defer { session.cleanup() }
        print(
            "Backend fallback: server executable=\(session.executablePath) "
                + "pid=\(session.launchedPID) fake backends=\(fixture.directory.path)")

        let config = try currentConfig(from: getConfigResponse(session: session))
        let names = config.availableZenzaiBackendDevices.map(\.name)
        print(
            "Backend fallback: zenzaiGpuProbeFallback=\(config.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(names)")
        XCTAssertTrue(
            config.zenzaiGpuProbeFallback,
            "zenzaiGpuProbeFallback=\(config.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(names)")
        XCTAssertFalse(
            names.isEmpty, "availableZenzaiBackendDevices=\(names)")
        XCTAssertEqual(
            Set(names), ["CPU"], "availableZenzaiBackendDevices=\(names)")
        XCTAssertFalse(
            names.contains { $0.lowercased().contains("vulkan") },
            "availableZenzaiBackendDevices=\(names)")

        let log = session.serverLog()
        for line in log.split(separator: "\n") where line.contains("Backend probe process was killed by signal") {
            print("Backend fallback evidence: \(line)")
        }
        XCTAssertTrue(
            log.contains("Backend probe process was killed by signal"),
            "server.log tail:\n\(session.serverLogTail(lines: 20))")

        let pids = markerPIDs(fixture.marker)
        print("Backend fallback: markerPIDs=\(pids) launchedPID=\(session.launchedPID)")
        XCTAssertEqual(pids.count, 1, "marker pids=\(pids)")
        if let markerPID = pids.first {
            XCTAssertNotEqual(
                markerPID, session.launchedPID,
                "marker pid=\(markerPID) launchedPID=\(session.launchedPID)")
        }

        // 元の接続を閉じてから開き直し、新規接続の確立を、サーバが切断と次の接続を受け付けられる状態の確認とする
        session.closeConnection()
        let client = try connectNewClient(session: session)
        defer { client.close() }
        let reconnected = try currentConfig(from: getConfigResponse(client: client))
        let reconnectedNames = reconnected.availableZenzaiBackendDevices.map(\.name)
        XCTAssertTrue(
            reconnected.zenzaiGpuProbeFallback,
            "reconnected zenzaiGpuProbeFallback=\(reconnected.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(reconnectedNames)")
        XCTAssertEqual(
            Set(reconnectedNames), Set(names),
            "before availableZenzaiBackendDevices=\(names) "
                + "after=\(reconnectedNames)")
        let pidsAfterReconnect = markerPIDs(fixture.marker)
        XCTAssertEqual(
            pidsAfterReconnect, pids,
            "marker pids before reconnect=\(pids) after=\(pidsAfterReconnect)")

        // 停止の失敗を握り潰さず、この試験の失敗として伝える
        try session.shutdown()
    }

    /// 偽ライブラリが実際に読み込まれることを、クラッシュしない偽ライブラリで確かめる
    ///
    /// プローブが成功する場合は実サーバも偽ライブラリを読み込むため、マーカーには異なる2つ以上のPIDが並ぶ
    ///
    /// マーカーが1つだけの場合は偽ライブラリが読まれていないため、この試験が失敗する
    func testNonAbortingFakeVulkanIsLoadedByProbeAndServer() throws {
        let fixture = try makeFakeBackendFixture(aborting: false)
        defer { fixture.cleanup() }
        let session = try RealServerSession.launch(
            modelPath: Self.missingModelPath, reuse: false,
            extraEnvironment: fixture.environment,
            backendDirectoryOverride: fixture.directory.path,
            initialProfiles: [Self.zenzaiDisabledProfile()])
        defer { session.cleanup() }
        print(
            "Backend fallback control: server executable=\(session.executablePath) "
                + "pid=\(session.launchedPID) fake backends=\(fixture.directory.path)")

        let config = try currentConfig(from: getConfigResponse(session: session))
        let names = config.availableZenzaiBackendDevices.map(\.name)
        XCTAssertFalse(
            config.zenzaiGpuProbeFallback,
            "zenzaiGpuProbeFallback=\(config.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(names)")

        let pids = markerPIDs(fixture.marker)
        let distinctPIDs = Set(pids)
        print(
            "Backend fallback control: zenzaiGpuProbeFallback=\(config.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(names) markerPIDs=\(pids) "
                + "launchedPID=\(session.launchedPID)")
        XCTAssertGreaterThanOrEqual(
            distinctPIDs.count, 2,
            "marker pids=\(pids) launchedPID=\(session.launchedPID)")
        XCTAssertTrue(
            distinctPIDs.contains(session.launchedPID),
            "marker pids=\(pids) launchedPID=\(session.launchedPID)")

        try session.shutdown()
    }

    /// コンパイラが期限を超えたとき、その子孫も含めて停止することを確かめる
    ///
    /// 偽のコンパイラは子をforkしてから待ち続けるため、子だけが残ると失敗する
    func testCompilerTimeoutKillsForkedChildren() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        let script = root.appendingPathComponent("fake-cc")
        let childPIDFile = root.appendingPathComponent("child.pid")
        // 親はSIGTERMで終了し、子はSIGTERMを無視して残るため、グループへのSIGKILLが必要になる
        let scriptBody = """
            #!/bin/sh
            sh -c 'trap "" TERM; sleep 300' &
            echo $! > "\(childPIDFile.path)"
            sleep 300
            """
        try scriptBody.write(to: script, atomically: true, encoding: .utf8)
        guard chmod(script.path, 0o755) == 0 else {
            throw FallbackTestError(
                message: "failed to chmod the fake compiler: errno=\(errno)")
        }
        let source = root.appendingPathComponent("fake.c")
        try "int value;\n".write(to: source, atomically: true, encoding: .utf8)
        let output = root.appendingPathComponent("libfake.so")
        let parentDirectory = root.deletingLastPathComponent()
        let logsBefore = Self.compilerLogNames(in: parentDirectory)

        let start = Date()
        XCTAssertThrowsError(
            try Self.compile(
                compiler: script.path, source: source, output: output, timeout: 0.5)
        ) { error in
            XCTAssertTrue(
                "\(error)".contains("did not finish"),
                "error=\(error)")
        }
        XCTAssertLessThan(
            Date().timeIntervalSince(start), 10,
            "compile returned after \(Date().timeIntervalSince(start)) seconds")

        let logsAfter = Self.compilerLogNames(in: parentDirectory)
        XCTAssertEqual(
            logsAfter, logsBefore,
            "logs outside the test root before=\(logsBefore) after=\(logsAfter)")
        let logsInRoot = Self.compilerLogNames(in: root)
        XCTAssertEqual(
            logsInRoot.count, 1,
            "compiler logs in the test root=\(logsInRoot)")

        let childPIDText = try String(contentsOf: childPIDFile, encoding: .utf8)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        guard let childPID = pid_t(childPIDText) else {
            XCTFail("fake compiler child pid is not a number: \(childPIDText)")
            return
        }
        let deadline = Date().addingTimeInterval(5)
        while Date() < deadline {
            if kill(childPID, 0) != 0, errno == ESRCH { break }
            usleep(50_000)
        }
        XCTAssertTrue(
            kill(childPID, 0) != 0 && errno == ESRCH,
            "forked child pid=\(childPID) is still alive")
    }

    /// 縮退後に設定の適用でモデルをCPUへ読み込み、推論と再接続でもCPU専用が維持されることを確かめる
    ///
    /// [HAZKEY_BACKEND_FALLBACK_REAL_SERVER]が[1]のときだけ実行されるオプトインの試験
    ///
    /// - Note: [HAZKEY_ZENZAI_MODEL]と[GGML_BACKEND_DIR]は必須で、欠けている場合はスキップせず失敗する
    func testOptInFallbackLoadsModelOnCPUAfterSetConfig() throws {
        try XCTSkipUnless(
            ProcessInfo.processInfo.environment[Self.realServerEnvironmentKey] == "1",
            "Set HAZKEY_BACKEND_FALLBACK_REAL_SERVER=1 to run the real-server fallback test.")
        let environment = ProcessInfo.processInfo.environment
        guard let modelPath = environment["HAZKEY_ZENZAI_MODEL"], !modelPath.isEmpty,
            FileManager.default.fileExists(atPath: modelPath)
        else {
            XCTFail("HAZKEY_ZENZAI_MODEL must point to an existing Zenzai model file")
            return
        }
        var backendIsDirectory: ObjCBool = false
        guard let backendDirectory = environment["GGML_BACKEND_DIR"],
            !backendDirectory.isEmpty,
            FileManager.default.fileExists(
                atPath: backendDirectory, isDirectory: &backendIsDirectory),
            backendIsDirectory.boolValue
        else {
            XCTFail("GGML_BACKEND_DIR must point at the GGML backends of the real hardware build")
            return
        }
        guard Self.findCCompiler() != nil else {
            XCTFail("cc must be available to build the fake Vulkan backend")
            return
        }

        let fixture = try makeFakeBackendFixture(aborting: true, required: true)
        defer { fixture.cleanup() }
        // 起動時のウォームアップでシステム配備のモデルを読み込ませないため、Zenzai無効のプロファイルを先に置く
        let session = try RealServerSession.launch(
            modelPath: modelPath, reuse: false,
            extraEnvironment: fixture.environment,
            backendDirectoryOverride: fixture.directory.path,
            initialProfiles: [Self.zenzaiDisabledProfile()])
        defer { session.cleanup() }
        print(
            "Backend fallback (real model): server executable=\(session.executablePath) "
                + "pid=\(session.launchedPID) model=\(modelPath)")

        let initial = try currentConfig(from: getConfigResponse(session: session))
        let initialNames = initial.availableZenzaiBackendDevices.map(\.name)
        print(
            "Backend fallback (real model): zenzaiEnable=\(String(describing: initial.profiles.first?.zenzaiEnable)) "
                + "zenzaiGpuProbeFallback=\(initial.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(initialNames)")
        XCTAssertFalse(
            initial.profiles.first?.zenzaiEnable ?? true,
            "initial profile zenzaiEnable=\(String(describing: initial.profiles.first?.zenzaiEnable))")
        XCTAssertTrue(
            initial.zenzaiGpuProbeFallback,
            "initial zenzaiGpuProbeFallback=\(initial.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(initialNames)")

        let logOffsetBeforeSetConfig = serverLogByteCount(session: session)
        try setProfile(session: session, modelPath: modelPath, device: "Vulkan0")

        // 設定の適用に伴うウォームアップのモデルロードを、最初の候補要求より前に確認する
        let appliedLog = try serverLogSuffix(
            session: session, fromByteOffset: logOffsetBeforeSetConfig)
        for line in appliedLog.split(separator: "\n")
        where line.contains("using device") || line.contains("offload")
            || line.contains("using backend")
        {
            print("Backend fallback (real model) evidence: \(line)")
        }
        XCTAssertTrue(
            appliedLog.contains("using device CPU"),
            "the log added after setConfig has no \"using device CPU\" line; tail:\n"
                + session.serverLogTail(lines: 40))
        XCTAssertFalse(
            appliedLog.contains("using device Vulkan"),
            "the log added after setConfig contains a \"using device Vulkan\" line; tail:\n"
                + session.serverLogTail(lines: 40))
        // CPUだけの縮退では[llama_supports_gpu_offload]がfalseになり[offloaded 0/]は出力されない
        // 代わりに、ロードした層の配置がCPUであることと、GPUへのオフロード報告が無いことを確かめる
        XCTAssertTrue(
            appliedLog.contains("dev = CPU"),
            "the log added after setConfig has no \"dev = CPU\" line; tail:\n"
                + session.serverLogTail(lines: 40))
        XCTAssertFalse(
            appliedLog.contains("offloaded"),
            "the log added after setConfig contains an \"offloaded\" line; tail:\n"
                + session.serverLogTail(lines: 40))

        let applied = try currentConfig(from: getConfigResponse(session: session))
        let appliedNames = applied.availableZenzaiBackendDevices.map(\.name)
        print(
            "Backend fallback (real model): after setConfig "
                + "zenzaiBackendDeviceName=\(String(describing: applied.profiles.first?.zenzaiBackendDeviceName)) "
                + "zenzaiGpuProbeFallback=\(applied.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(appliedNames)")
        XCTAssertEqual(
            applied.profiles.first?.zenzaiBackendDeviceName, "Vulkan0",
            "after setConfig zenzaiBackendDeviceName="
                + "\(String(describing: applied.profiles.first?.zenzaiBackendDeviceName))")
        XCTAssertTrue(
            applied.profiles.first?.zenzaiGpuKeepalive ?? false,
            "after setConfig zenzaiGpuKeepalive="
                + "\(String(describing: applied.profiles.first?.zenzaiGpuKeepalive))")
        XCTAssertFalse(
            appliedLog.contains("keepalive 3s on"),
            "the log added after setConfig enables keepalive; tail:\n"
                + session.serverLogTail(lines: 40))
        XCTAssertTrue(
            applied.zenzaiGpuProbeFallback,
            "after setConfig zenzaiGpuProbeFallback=\(applied.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(appliedNames)")
        XCTAssertEqual(
            Set(appliedNames), ["CPU"],
            "after setConfig availableZenzaiBackendDevices=\(appliedNames)")

        // この要求だけで推論が走ったことを、性能証跡のイベント増分で確かめる
        let firstEventCount = try session.perfEvents().count
        try prepareComposingText(sentence: "きょうはいいてんきです") { try session.send($0) }
        let firstCandidates = try getCandidates(isSuggest: false) { try session.send($0) }
        try requireSuccess(firstCandidates, label: "getCandidates(false) after setConfig")
        XCTAssertFalse(
            firstCandidates.candidates.candidates.isEmpty,
            "getCandidates(false) after setConfig returned no candidates")
        let firstInference = try zenzaiInferenceIncrement(
            session: session, since: firstEventCount)
        print(
            "Backend fallback (real model): zenzai_inference_count for the first "
                + "getCandidates=false request=\(firstInference)")
        XCTAssertGreaterThan(
            firstInference, 0,
            "zenzai_inference_count added by the first getCandidates=false request="
                + "\(firstInference)")

        let pids = markerPIDs(fixture.marker)
        XCTAssertEqual(pids.count, 1, "marker pids=\(pids)")
        if let markerPID = pids.first {
            XCTAssertNotEqual(
                markerPID, session.launchedPID,
                "marker pid=\(markerPID) launchedPID=\(session.launchedPID)")
        }

        // 元の接続を閉じてから開き直し、新しい接続でもCPU専用と設定が維持されることを確かめる
        session.closeConnection()
        let client = try connectNewClient(session: session)
        defer { client.close() }
        let reconnected = try currentConfig(from: getConfigResponse(client: client))
        let reconnectedNames = reconnected.availableZenzaiBackendDevices.map(\.name)
        XCTAssertTrue(
            reconnected.zenzaiGpuProbeFallback,
            "reconnected zenzaiGpuProbeFallback=\(reconnected.zenzaiGpuProbeFallback) "
                + "availableZenzaiBackendDevices=\(reconnectedNames)")
        XCTAssertEqual(
            Set(reconnectedNames), ["CPU"],
            "reconnected availableZenzaiBackendDevices=\(reconnectedNames)")
        XCTAssertEqual(
            reconnected.profiles.first?.zenzaiBackendDeviceName, "Vulkan0",
            "reconnected zenzaiBackendDeviceName="
                + "\(String(describing: reconnected.profiles.first?.zenzaiBackendDeviceName))")

        // 新しい接続の新しい読みで、その要求だけの推論回数の増分を確かめる
        let reconnectEventCount = try session.perfEvents().count
        try prepareComposingText(sentence: "あしたはあめです") { try send($0, client: client) }
        let reconnectedCandidates = try getCandidates(isSuggest: false) { try send($0, client: client) }
        try requireSuccess(reconnectedCandidates, label: "getCandidates(false) on the new connection")
        XCTAssertFalse(
            reconnectedCandidates.candidates.candidates.isEmpty,
            "getCandidates(false) on the new connection returned no candidates")
        let reconnectInference = try zenzaiInferenceIncrement(
            session: session, since: reconnectEventCount)
        print(
            "Backend fallback (real model): zenzai_inference_count for the new connection's "
                + "getCandidates=false request=\(reconnectInference)")
        XCTAssertGreaterThan(
            reconnectInference, 0,
            "zenzai_inference_count added by the new connection's getCandidates=false request="
                + "\(reconnectInference)")

        let pidsAfterReconnect = markerPIDs(fixture.marker)
        XCTAssertEqual(
            pidsAfterReconnect, pids,
            "marker pids before reconnect=\(pids) after=\(pidsAfterReconnect)")

        observeVulkanEnvironmentPins(pid: session.launchedPID)

        try session.shutdown()
    }

    /// 起動時のウォームアップでモデルを読み込ませないプロファイルを返す
    ///
    /// - Returns: [zenzaiEnable]をfalseにした既定プロファイル
    private static func zenzaiDisabledProfile() -> Hazkey_Config_Profile {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.zenzaiEnable = false
        return profile
    }

    /// テスト用のプロファイルを送り、サーバが受理したことを確かめる
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - modelPath: モデルのパス
    ///   - device: 要求するデバイス名
    /// - Throws: 設定が受理されなかった場合
    private func setProfile(session: RealServerSession, modelPath: String, device: String) throws {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.useInputHistory = true
        profile.useUserDictionary = false
        profile.useRichCandidates = true
        profile.useRichSuggestion = false
        profile.zenzaiEnable = true
        profile.zenzaiBackendDeviceName = device
        // GPUのスリープ防止を有効にしても、CPUへの縮退が変わらないことを確かめる
        profile.zenzaiGpuKeepalive = true
        profile.zenzaiRightContext = false
        profile.zenzaiAlignmentSeparator = false
        profile.useTypoCorrection = false
        profile.specialConversionMode = .init()
        profile.useZenzaiCustomWeight = true
        profile.zenzaiWeightPath = modelPath

        var request = Hazkey_RequestEnvelope()
        request.setConfig = Hazkey_Config_SetConfig.with { $0.profiles = [profile] }
        let response = try session.send(request)
        guard response.status == .success else {
            throw FallbackTestError(
                message: "setConfig was rejected: status=\(response.status) "
                    + "message=\(response.errorMessage)")
        }
    }

    /// 組成テキストを作り、指定したローマ字を1文字ずつ入力する
    ///
    /// - Parameters:
    ///   - sentence: 入力するローマ字の文
    ///   - send: 要求を送る関数
    /// - Throws: いずれかの要求が失敗した場合
    private func prepareComposingText(
        sentence: String,
        send: (Hazkey_RequestEnvelope) throws -> Hazkey_ResponseEnvelope
    ) throws {
        var request = Hazkey_RequestEnvelope()
        request.newComposingText = .init()
        try requireSuccess(try send(request), label: "newComposingText")

        request = Hazkey_RequestEnvelope()
        request.setContext = .with { $0.context = "今日の日記。"; $0.anchor = 5 }
        try requireSuccess(try send(request), label: "setContext")

        for character in sentence {
            request = Hazkey_RequestEnvelope()
            request.inputChar = .with { $0.text = String(character) }
            try requireSuccess(try send(request), label: "inputChar \(character)")
        }
    }

    /// 候補を要求する
    ///
    /// - Parameters:
    ///   - isSuggest: サジェストを要求するかどうか
    ///   - send: 要求を送る関数
    /// - Returns: 候補の応答
    /// - Throws: 送受信に失敗した場合
    private func getCandidates(
        isSuggest: Bool,
        send: (Hazkey_RequestEnvelope) throws -> Hazkey_ResponseEnvelope
    ) throws -> Hazkey_ResponseEnvelope {
        var request = Hazkey_RequestEnvelope()
        request.getCandidates = .with { $0.isSuggest = isSuggest }
        return try send(request)
    }

    /// 新しい接続で要求を送る
    ///
    /// - Parameters:
    ///   - request: 送る要求
    ///   - client: 接続済みのクライアント
    /// - Returns: デコードした応答
    /// - Throws: 送受信またはデコードに失敗した場合
    private func send(
        _ request: Hazkey_RequestEnvelope, client: HarnessRPCClient
    ) throws -> Hazkey_ResponseEnvelope {
        let data = try client.sendRaw(request)
        return try Hazkey_ResponseEnvelope(serializedBytes: data)
    }

    /// 応答が成功であることを確かめる
    ///
    /// - Parameters:
    ///   - response: 確かめる応答
    ///   - label: 失敗時に示す要求名
    /// - Throws: 応答が成功でない場合
    private func requireSuccess(_ response: Hazkey_ResponseEnvelope, label: String) throws {
        guard response.status == .success else {
            throw FallbackTestError(
                message: "\(label) failed: status=\(response.status) "
                    + "message=\(response.errorMessage)")
        }
    }

    /// getConfigの応答を送って受け取る
    ///
    /// - Parameter session: 起動済みのサーバ
    /// - Returns: デコードした応答
    /// - Throws: 送受信またはデコードに失敗した場合
    private func getConfigResponse(session: RealServerSession) throws -> Hazkey_ResponseEnvelope {
        var request = Hazkey_RequestEnvelope()
        request.getConfig = Hazkey_Config_GetConfig()
        return try session.send(request)
    }

    /// 新しい接続でgetConfigの応答を送って受け取る
    ///
    /// - Parameter client: 接続済みのクライアント
    /// - Returns: デコードした応答
    /// - Throws: 送受信またはデコードに失敗した場合
    private func getConfigResponse(client: HarnessRPCClient) throws -> Hazkey_ResponseEnvelope {
        var request = Hazkey_RequestEnvelope()
        request.getConfig = Hazkey_Config_GetConfig()
        let data = try client.sendRaw(request)
        return try Hazkey_ResponseEnvelope(serializedBytes: data)
    }

    /// getConfigの応答から現在の設定を取り出す
    ///
    /// - Parameter response: getConfigの応答
    /// - Returns: 応答に含まれる現在の設定
    /// - Throws: 応答が成功でない場合
    private func currentConfig(
        from response: Hazkey_ResponseEnvelope
    ) throws -> Hazkey_Config_CurrentConfig {
        guard response.status == .success else {
            throw FallbackTestError(
                message: "getConfig failed: status=\(response.status) "
                    + "message=\(response.errorMessage)")
        }
        return response.currentConfig
    }

    /// マーカーファイルへ追記されたPIDの一覧を返す
    ///
    /// - Parameter marker: 偽ライブラリがPIDを追記するファイル
    /// - Returns: 追記順のPID (読めない場合は空)
    private func markerPIDs(_ marker: URL) -> [pid_t] {
        guard let text = try? String(contentsOf: marker, encoding: .utf8) else { return [] }
        return text.split(separator: "\n").compactMap { pid_t($0) }
    }

    /// サーバのログの現在のバイト数を返す
    ///
    /// - Parameter session: 起動済みのサーバ
    /// - Returns: ログのバイト数 (読めない場合は0)
    private func serverLogByteCount(session: RealServerSession) -> Int {
        (try? Data(contentsOf: session.serverLogURL).count) ?? 0
    }

    /// 指定したバイト位置より後に追記されたログを返す
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - offset: 区切りのバイト位置
    /// - Returns: 追記された部分の文字列 (読めない場合は空)
    /// - Throws: ログを読めない場合
    private func serverLogSuffix(
        session: RealServerSession, fromByteOffset offset: Int
    ) throws -> String {
        let data: Data
        do {
            data = try Data(contentsOf: session.serverLogURL)
        } catch {
            throw FallbackTestError(
                message: "failed to read \(session.serverLogURL.path): \(error)")
        }
        guard offset <= data.count else { return "" }
        return String(decoding: data[offset...], as: UTF8.self)
    }

    /// 指定したイベント数より後に記録されたgetCandidatesのZenzai推論回数を返す
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - eventCount: 計測前のイベント数
    /// - Returns: 増分の合計 (記録が無い場合は0)
    /// - Throws: 性能証跡を読めない、または解釈できない場合
    private func zenzaiInferenceIncrement(
        session: RealServerSession, since eventCount: Int
    ) throws -> Int {
        let events = try session.perfEvents()
        guard eventCount <= events.count else { return 0 }
        var total = 0
        for event in events[eventCount...] where event["type"] as? String == "getCandidates" {
            guard let counters = event["counters"] as? [String: Any] else { continue }
            if let value = counters["zenzai_inference_count"] as? Int {
                total += value
            }
        }
        return total
    }

    /// 閉じた接続の代わりに、サーバへ新しく接続する
    ///
    /// 接続の確立を以て、サーバが切断を処理して次の接続を受け付けられる状態とみなす
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - timeout: 待つ秒数
    /// - Returns: 接続済みのクライアント
    /// - Throws: 制限時間内に接続できなかった場合
    private func connectNewClient(
        session: RealServerSession, timeout: TimeInterval = 5
    ) throws -> HarnessRPCClient {
        let deadline = Date().addingTimeInterval(timeout)
        var lastError: Error?
        while Date() < deadline {
            do {
                return try HarnessRPCClient(socketPath: session.socketPath)
            } catch {
                lastError = error
                usleep(50_000)
            }
        }
        throw FallbackTestError(
            message: "could not open a new connection to \(session.socketPath) "
                + "within \(timeout) seconds; last error=\(String(describing: lastError))")
    }

    /// 実サーバの環境にVulkanのICD指定が現れたかを観測する
    ///
    /// フォークのICDピン留めがプロセスの環境を変更するかを見る情報として表示するだけで、値は保証しない
    ///
    /// - Parameter pid: 観測する実サーバのPID
    private func observeVulkanEnvironmentPins(pid: pid_t) {
        let path = "/proc/\(pid)/environ"
        guard let data = FileManager.default.contents(atPath: path) else {
            print("Backend fallback observation (not asserted): cannot read \(path)")
            return
        }
        let entries = String(decoding: data, as: UTF8.self).split(separator: "\0")
        for key in ["VK_DRIVER_FILES", "VK_ICD_FILENAMES"] {
            let values = entries.filter { $0.hasPrefix(key + "=") }.map(String.init)
            let observed = values.isEmpty ? "absent" : values.joined(separator: ", ")
            print(
                "Backend fallback observation (not asserted): \(key) in \(path) -> \(observed)")
        }
    }

    /// 偽のバックエンドディレクトリを作る
    ///
    /// 親の[GGML_BACKEND_DIR]にあるCPUライブラリへのシンボリックリンクと、[abort]するか選べる偽の[libggml-vulkan.so]を置く
    ///
    /// - Parameters:
    ///   - aborting: 偽ライブラリのコンストラクタで[abort]するかどうか
    ///   - required: 前提が欠けた場合にスキップせず失敗するかどうか
    /// - Returns: 偽のバックエンドディレクトリと環境変数
    /// - Throws: 前提が満たせない場合、または作成とビルドに失敗した場合
    private func makeFakeBackendFixture(
        aborting: Bool, required: Bool = false
    ) throws -> FakeBackendFixture {
        let environment = ProcessInfo.processInfo.environment
        guard let parentDirectory = environment["GGML_BACKEND_DIR"],
            !parentDirectory.isEmpty
        else {
            throw prerequisiteFailure(
                "GGML_BACKEND_DIR is not set", required: required)
        }
        var isDirectory: ObjCBool = false
        guard
            FileManager.default.fileExists(atPath: parentDirectory, isDirectory: &isDirectory),
            isDirectory.boolValue
        else {
            throw prerequisiteFailure(
                "GGML_BACKEND_DIR does not name a directory: \(parentDirectory)",
                required: required)
        }
        guard TestServerBinary.resolve(packageRoot: Self.packageRoot) != nil else {
            throw prerequisiteFailure(
                "the hazkey-server executable was not found", required: required)
        }
        guard let compiler = Self.findCCompiler() else {
            throw prerequisiteFailure("cc was not found in PATH", required: required)
        }

        let root = try TestTempRoot.make()
        var rootIsOwned = true
        defer {
            if rootIsOwned {
                try? FileManager.default.removeItem(at: root)
            }
        }
        let directory = root.appendingPathComponent("backends", isDirectory: true)
        try FileManager.default.createDirectory(
            at: directory, withIntermediateDirectories: true,
            attributes: [.posixPermissions: 0o700])

        let parentURL = URL(fileURLWithPath: parentDirectory, isDirectory: true)
        let parentEntries = try FileManager.default.contentsOfDirectory(
            atPath: parentURL.path)
        let cpuNames = parentEntries.filter {
            ($0.hasPrefix("libggml-cpu-") && $0.hasSuffix(".so")) || $0 == "libggml-cpu.so"
        }
        guard !cpuNames.isEmpty else {
            throw FallbackTestError(
                message: "no CPU backend libraries in \(parentDirectory); "
                    + "entries=\(parentEntries.sorted())")
        }
        for name in cpuNames {
            try FileManager.default.createSymbolicLink(
                at: directory.appendingPathComponent(name),
                withDestinationURL: parentURL.appendingPathComponent(name))
        }

        let sourceURL = root.appendingPathComponent("fake_vulkan.c", isDirectory: false)
        try Self.fakeVulkanSource.write(to: sourceURL, atomically: true, encoding: .utf8)
        let libraryURL = directory.appendingPathComponent("libggml-vulkan.so", isDirectory: false)
        try Self.compile(
            compiler: compiler, source: sourceURL, output: libraryURL)

        let markerURL = root.appendingPathComponent("fake-vulkan-marker.txt", isDirectory: false)
        guard FileManager.default.createFile(atPath: markerURL.path, contents: Data()) else {
            throw FallbackTestError(
                message: "failed to create the marker file \(markerURL.path)")
        }
        try FileManager.default.setAttributes(
            [.posixPermissions: 0o600], ofItemAtPath: markerURL.path)

        let extra = [
            Self.markerEnvironmentKey: markerURL.path,
            Self.abortEnvironmentKey: aborting ? "1" : "0",
        ]
        rootIsOwned = false
        return FakeBackendFixture(
            directory: directory, marker: markerURL, environment: extra, root: root)
    }

    /// 前提が欠けたときの失敗を、スキップか失敗として返す
    ///
    /// - Parameters:
    ///   - message: 観測した内容
    ///   - required: スキップせず失敗するかどうか
    /// - Returns: 投げるエラー
    private func prerequisiteFailure(_ message: String, required: Bool) -> Error {
        if required {
            return FallbackTestError(message: message)
        }
        return XCTSkip(message)
    }

    /// 偽の[libggml-vulkan.so]のC言語ソース
    ///
    /// コンストラクタは[HAZKEY_FAKE_VULKAN_MARKER]のパスへ[getpid]の値を追記し、[HAZKEY_FAKE_VULKAN_ABORT]が[1]なら[abort]する
    private static let fakeVulkanSource = """
        #include <fcntl.h>
        #include <stdio.h>
        #include <stdlib.h>
        #include <string.h>
        #include <sys/resource.h>
        #include <unistd.h>

        __attribute__((constructor)) static void hazkey_fake_vulkan_probe(void) {
            const char *marker = getenv("HAZKEY_FAKE_VULKAN_MARKER");
            if (marker != NULL && marker[0] != '\\0') {
                int fd = open(marker, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
                if (fd >= 0) {
                    char buffer[64];
                    int length = snprintf(buffer, sizeof(buffer), "%ld\\n", (long)getpid());
                    if (length > 0) {
                        ssize_t ignored = write(fd, buffer, (size_t)length);
                        (void)ignored;
                    }
                    close(fd);
                }
            }
            const char *abort_flag = getenv("HAZKEY_FAKE_VULKAN_ABORT");
            if (abort_flag != NULL && strcmp(abort_flag, "1") == 0) {
                struct rlimit core_limit = {0, 0};
                setrlimit(RLIMIT_CORE, &core_limit);
                abort();
            }
        }
        """

    /// 偽の共有ライブラリをCコンパイラでビルドする
    ///
    /// コンパイラは専用のプロセスグループで起動する
    ///
    /// 出力はパイプではなく一時ファイルへ書き、読み手の不在で停止しないようにする
    ///
    /// 期限 (既定は30秒) を超えた場合はグループ全体へSIGTERMを送り、続いてSIGKILLを送る
    ///
    /// グループの消滅を確認してから失敗する
    ///
    /// - Parameters:
    ///   - compiler: 使うCコンパイラのパス
    ///   - source: C言語ソースのパス
    ///   - output: 生成する共有ライブラリのパス
    ///   - timeout: 待つ秒数
    /// - Throws: コンパイラを起動できない、ビルドが失敗した、または期限を超えた場合
    private static func compile(
        compiler: String, source: URL, output: URL, timeout: TimeInterval = 30
    ) throws {
        let logURL = output.deletingLastPathComponent()
            .appendingPathComponent("cc-\(UUID().uuidString).log", isDirectory: false)
        guard FileManager.default.createFile(atPath: logURL.path, contents: Data()) else {
            throw FallbackTestError(message: "failed to create the cc log \(logURL.path)")
        }

        var fileActions = posix_spawn_file_actions_t()
        guard posix_spawn_file_actions_init(&fileActions) == 0 else {
            throw FallbackTestError(message: "posix_spawn_file_actions_init failed")
        }
        defer { posix_spawn_file_actions_destroy(&fileActions) }
        guard
            posix_spawn_file_actions_addopen(
                &fileActions, STDOUT_FILENO, logURL.path,
                O_WRONLY | O_CREAT | O_TRUNC, 0o600) == 0,
            posix_spawn_file_actions_adddup2(
                &fileActions, STDOUT_FILENO, STDERR_FILENO) == 0
        else {
            throw FallbackTestError(
                message: "failed to redirect cc output to \(logURL.path)")
        }

        var attributes = posix_spawnattr_t()
        guard posix_spawnattr_init(&attributes) == 0 else {
            throw FallbackTestError(message: "posix_spawnattr_init failed")
        }
        defer { posix_spawnattr_destroy(&attributes) }
        guard
            posix_spawnattr_setflags(&attributes, Int16(POSIX_SPAWN_SETPGROUP)) == 0,
            posix_spawnattr_setpgroup(&attributes, 0) == 0
        else {
            throw FallbackTestError(message: "failed to request a process group for cc")
        }

        let arguments = [compiler, "-shared", "-fPIC", "-O1", "-o", output.path, source.path]
        var argv: [UnsafeMutablePointer<CChar>?] = arguments.map { strdup($0) }
        argv.append(nil)
        defer { for pointer in argv where pointer != nil { free(pointer) } }

        var pid: pid_t = 0
        let spawnResult = argv.withUnsafeMutableBufferPointer { buffer in
            posix_spawn(
                &pid, compiler, &fileActions, &attributes, buffer.baseAddress!, environ)
        }
        guard spawnResult == 0 else {
            throw FallbackTestError(
                message: "failed to run \(compiler): "
                    + String(cString: strerror(spawnResult)))
        }

        // 子は専用のプロセスグループの先頭なので、負のPIDでリンカー等の子孫もまとめて止められる
        let deadline = Date().addingTimeInterval(timeout)
        var status: Int32 = 0
        var reaped = false
        while true {
            let result = waitpid(pid, &status, WNOHANG)
            if result == pid {
                reaped = true
                break
            }
            if result < 0 {
                throw FallbackTestError(
                    message: "waitpid for \(compiler) failed: "
                        + String(cString: strerror(errno)))
            }
            if Date() >= deadline { break }
            usleep(50_000)
        }

        if !reaped {
            // 親だけがSIGTERMで終わり子が無視する場合もあるため、エスカレーションはグループの残存で決める
            _ = kill(-pid, SIGTERM)
            if !waitForProcessGroupExit(pid, timeout: 2) {
                _ = kill(-pid, SIGKILL)
            }
            if !reaped {
                reaped = reap(pid, status: &status, timeout: 5)
            }
            let groupGone = waitForProcessGroupExit(pid, timeout: 5)
            let message = readLog(at: logURL)
            throw FallbackTestError(
                message: "cc did not finish within \(timeout) seconds: \(compiler); "
                    + "reaped=\(reaped); processGroupGone=\(groupGone); output=\(message)")
        }

        let message = readLog(at: logURL)
        let exitCode = (status >> 8) & 0xff
        guard (status & 0x7f) == 0, exitCode == 0 else {
            throw FallbackTestError(
                message: "cc exited with status \(exitCode): \(message)")
        }
    }

    /// 子プロセスを期限付きで回収する
    ///
    /// - Parameters:
    ///   - pid: 回収する子のプロセスID
    ///   - status: 終了状態を受け取る変数
    ///   - timeout: 待つ秒数
    /// - Returns: 回収できたかどうか
    private static func reap(_ pid: pid_t, status: inout Int32, timeout: TimeInterval) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            let result = waitpid(pid, &status, WNOHANG)
            if result == pid { return true }
            if result < 0 { return errno == ECHILD }
            usleep(50_000)
        }
        return waitpid(pid, &status, WNOHANG) == pid
    }

    /// プロセスグループの全メンバーが消えるまで待つ
    ///
    /// - Parameters:
    ///   - pgid: 対象のプロセスグループID
    ///   - timeout: 待つ秒数
    /// - Returns: グループが消えたかどうか
    private static func waitForProcessGroupExit(_ pgid: pid_t, timeout: TimeInterval) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if kill(-pgid, 0) != 0, errno == ESRCH { return true }
            usleep(50_000)
        }
        return kill(-pgid, 0) != 0 && errno == ESRCH
    }

    /// ディレクトリ内のコンパイラログの名前を返す
    ///
    /// - Parameter directory: 調べるディレクトリ
    /// - Returns: 昇順に並べた[cc-]で始まり[.log]で終わるファイル名
    private static func compilerLogNames(in directory: URL) -> [String] {
        ((try? FileManager.default.contentsOfDirectory(atPath: directory.path)) ?? [])
            .filter { $0.hasPrefix("cc-") && $0.hasSuffix(".log") }
            .sorted()
    }

    /// コンパイラの出力ログを読む
    ///
    /// - Parameter url: ログのパス
    /// - Returns: UTF-8として読んだ内容 (読めない場合は空文字列)
    private static func readLog(at url: URL) -> String {
        let data = (try? Data(contentsOf: url)) ?? Data()
        return String(decoding: data, as: UTF8.self)
    }

    /// [PATH]からCコンパイラの[cc]を探す
    ///
    /// - Returns: 実行可能な[cc]のパス (見つからない場合はnil)
    private static func findCCompiler() -> String? {
        let path = ProcessInfo.processInfo.environment["PATH"] ?? "/usr/bin:/bin"
        for directory in path.split(separator: ":") {
            let candidate = URL(fileURLWithPath: String(directory), isDirectory: true)
                .appendingPathComponent("cc").path
            if FileManager.default.isExecutableFile(atPath: candidate) {
                return candidate
            }
        }
        return nil
    }

    /// テストパッケージのルート (リポジトリの[hazkey-server/])
    private static var packageRoot: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
    }
}
