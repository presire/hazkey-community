import Foundation
import Glibc
import CHazkeyLinux
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// 実際のVulkan/GGMLバックエンドローダーの代わりに、[/bin/sh]のフィクスチャを使って[backendProbe.swift]のクラッシュ隔離機構を検証する
///
/// GPUハードウェアやドライバの状態に依存せず、終了・シグナル・タイムアウトの分類ロジックを確認できる
final class BackendProbeTests: XCTestCase {
    /// シンボリックリンクの作成を常に[EACCES]で失敗させる[FileManager]
    private final class FailingLinkFileManager: FileManager, @unchecked Sendable {
        override func createSymbolicLink(at url: URL, withDestinationURL destURL: URL) throws {
            throw POSIXError(.EACCES)
        }
    }

    func testCPUBackendDirectoryIsPrivateUnpredictableAndCached() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        for name in ["libggml-cpu-x64.so", "libggml-vulkan.so", "libggml-cuda.so"] {
            try Data().write(to: root.appendingPathComponent(name))
        }
        let directory = try XCTUnwrap(cpuOnlyBackendDirectory(baseDirectory: root.path))
        defer { try? FileManager.default.removeItem(atPath: directory) }
        XCTAssertEqual(cpuOnlyBackendDirectory(baseDirectory: root.path), directory)
        XCTAssertFalse(directory.hasSuffix("-\(getpid())"))
        var info = stat()
        XCTAssertEqual(lstat(directory, &info), 0)
        XCTAssertEqual(info.st_mode & 0o777, 0o700)
        XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: directory), ["libggml-cpu-x64.so"])
    }

    func testCPUBackendDirectoryFailsClosedOnSymlinkFailure() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        try Data().write(to: root.appendingPathComponent("libggml-cpu-x64.so"))
        XCTAssertNil(cpuOnlyBackendDirectory(baseDirectory: root.path, fileManager: FailingLinkFileManager()))
    }

    // MARK: Vulkan環境変数の上書き判定

    func testVulkanEnvOverrideTable() {
        for variable in vulkanOverrideEnvironmentVariables {
            XCTAssertTrue(
                vulkanEnvOverridePresent(in: [variable: "anything"]),
                "\(variable) should be recognized as a Vulkan override")
        }
        XCTAssertFalse(vulkanEnvOverridePresent(in: [:]))
        XCTAssertFalse(vulkanEnvOverridePresent(in: ["PATH": "/usr/bin", "HOME": "/home/x"]))
    }

    // MARK: バックエンドプローブの安全な実行

    func testProbeOutcomesTable() {
        let cases: [(name: String, path: String, arguments: [String], timeout: Double, expected: BackendProbeOutcome)] = [
            ("正常終了", "/bin/sh", ["-c", "exit 0"], 5, .success),
            ("非ゼロ終了", "/bin/sh", ["-c", "exit 3"], 5, .failedExit(code: 3)),
            ("シグナル", "/bin/sh", ["-c", "kill -ILL $$"], 5, .crashed(signal: SIGILL)),
            ("タイムアウト", "/bin/sh", ["-c", "sleep 30"], 0.3, .timedOut),
        ]
        for testCase in cases {
            let outcome = probeVulkanBackendsSafely(
                executablePath: testCase.path,
                arguments: testCase.arguments,
                timeoutSeconds: testCase.timeout)
            XCTAssertEqual(outcome, testCase.expected, testCase.name)
        }
        guard case .spawnFailed = probeVulkanBackendsSafely(
            executablePath: "/nonexistent/hazkey-probe-fixture") else {
            return XCTFail("expected .spawnFailed for a missing executable")
        }
        guard case .spawnFailed = probeVulkanBackendsSafely(
            executablePath: "/bin/sh", arguments: ["-c", "exit 0\0exit 1"]) else {
            return XCTFail("Expected argument validation failure")
        }
    }

    func testProbeReapsTermResistantChildAfterKillGrace() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        let pidFile = root.appendingPathComponent("pid")
        let start = ContinuousClock.now
        let outcome = probeVulkanBackendsSafely(
            executablePath: "/bin/sh",
            arguments: ["-c", "trap '' TERM; echo $$ > '\(pidFile.path)'; while :; do :; done"],
            timeoutSeconds: 0.1)
        XCTAssertEqual(outcome, .timedOut)
        XCTAssertGreaterThanOrEqual(start.duration(to: .now), .milliseconds(550))
        XCTAssertLessThan(start.duration(to: .now), .seconds(2))
        let pid = try XCTUnwrap(Int32(try String(contentsOf: pidFile, encoding: .utf8)
            .trimmingCharacters(in: .whitespacesAndNewlines)))
        var status: Int32 = 0
        XCTAssertEqual(waitpid(pid, &status, WNOHANG), -1)
        XCTAssertEqual(errno, ECHILD)
    }

    func testProbeQuickExitsDoNotLeaveChildrenOrDelayedWatchdogs() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        let pidFile = root.appendingPathComponent("pid")
        for _ in 0..<10 {
            XCTAssertEqual(probeVulkanBackendsSafely(
                executablePath: "/bin/sh",
                arguments: ["-c", "echo $$ > '\(pidFile.path)'; exit 0"], timeoutSeconds: 0.2), .success)
            let pid = try XCTUnwrap(Int32(try String(contentsOf: pidFile, encoding: .utf8)
                .trimmingCharacters(in: .whitespacesAndNewlines)))
            var status: Int32 = 0
            XCTAssertEqual(waitpid(pid, &status, WNOHANG), -1)
            XCTAssertEqual(errno, ECHILD)
        }
    }

    // MARK: loadZenzaiDevicesSafely() の分岐選択

    /// 5つのVulkan環境変数と、[cpuOnlyZenzaiDevices()]が解除する[GGML_BACKEND_PATH]を退避して全て外し、[values]だけを設定して[body]を実行し、終了時に元へ戻す
    ///
    /// コンバータのforkが初回のモデル利用時にICDをピン留めし、同じ環境変数をプロセスへ設定するため、他のテストの実行順に依存しないよう毎回明示的に整える
    ///
    /// - Parameters:
    ///   - values: 実行中だけ設定する環境変数
    ///   - body: 環境を整えたうえで実行する処理
    /// - Returns: [body]の戻り値
    /// - Throws: [body]が投げたエラー
    private func withVulkanEnvironment<T>(
        _ values: [String: String], _ body: () throws -> T
    ) rethrows -> T {
        var saved: [String: String] = [:]
        let managedNames = vulkanOverrideEnvironmentVariables + ["GGML_BACKEND_PATH"]
        for name in managedNames {
            if let value = getenv(name) { saved[name] = String(cString: value) }
            unsetenv(name)
        }
        for (name, value) in values { setenv(name, value, 1) }
        defer {
            for name in managedNames { unsetenv(name) }
            for (name, value) in saved { setenv(name, value, 1) }
        }
        return try body()
    }

    /// 実際のGGMLバックエンドを読み込む試験は、探索ディレクトリの指定が無い環境 (CPUライブラリの所在が不明) では実行しない
    ///
    /// - Throws: [GGML_BACKEND_DIR]が未設定の場合は[XCTSkip]
    private func requireGGMLBackendDirectory() throws {
        let directory = ProcessInfo.processInfo.environment["GGML_BACKEND_DIR"] ?? ""
        try XCTSkipIf(
            directory.isEmpty,
            "GGML_BACKEND_DIR (build/bin など libggml-cpu を含むディレクトリ) を指定した場合だけ実行する")
    }

    /// 利用者がVulkan環境変数を指定していれば子プロセスを起動しない
    ///
    /// プローブ結果が[nil]であることで起動していないことを確かめる
    func testLoadDevicesSafelySkipsProbeWhenVulkanOverrideIsSet() throws {
        try requireGGMLBackendDirectory()
        let result = withVulkanEnvironment(["VK_ICD_FILENAMES": "/nonexistent/hazkey-test-icd.json"]) {
            loadZenzaiDevicesSafely()
        }
        XCTAssertNil(result.probeOutcome)
        XCTAssertFalse(zenzaiGPUFallbackActive(result.probeOutcome))
        XCTAssertTrue(result.devices.contains { $0.type == .cpu }, "CPUデバイスが列挙されるはず")
    }

    /// 環境変数が無くプローブが失敗したらCPUだけを返してフォールバックを通知する
    ///
    /// テスト実行ファイルは[--probe-backends]を受け付けず失敗する
    func testLoadDevicesSafelyFallsBackToCPUOnlyWhenProbeFails() throws {
        try requireGGMLBackendDirectory()
        let result = withVulkanEnvironment([:]) { loadZenzaiDevicesSafely() }
        let outcome = try XCTUnwrap(result.probeOutcome, "環境変数が無ければ安全確認の結果が返るはず")
        XCTAssertTrue(
            zenzaiGPUFallbackActive(outcome),
            "テストの実行ファイルは --probe-backends を受け付けず失敗するはず: \(outcome)")
        XCTAssertFalse(result.devices.isEmpty, "CPUデバイスが読み込まれるはず")
        XCTAssertTrue(
            result.devices.allSatisfy { $0.type == .cpu },
            "フォールバック後はCPU以外のデバイスを返さない: \(result.devices.map(\.name))")
    }

    /// CPUバックエンドを読み込んだ後は、タイル化行列積の切り替えが両方向とも成功する
    ///
    /// 切り替え状態は[.so]の静的変数でプロセス内の後続テストへ漏れるため、終了時に無効へ戻す
    /// ARM64ではタイル化が効かないため、logitsの変化は検証しない
    func testSetCPUTiledMatmulSucceedsWhenCPUBackendIsLoaded() throws {
        try requireGGMLBackendDirectory()
        defer { _ = setGGMLCPUTiledMatmul(false) }
        let devices = getZenzaiDevices()
        XCTAssertTrue(devices.contains { $0.type == .cpu }, "CPUデバイスが列挙されるはず")
        XCTAssertTrue(setGGMLCPUTiledMatmul(true))
        XCTAssertTrue(setGGMLCPUTiledMatmul(false))
    }

    /// スリープ防止はVulkanデバイスのときだけ受け付け、環境変数が優先される
    ///
    /// 対象は[.so]の静的変数でプロセス内の後続テストへ漏れるため、終了時に解除する
    /// 環境変数[GGML_VK_KEEPALIVE]が正の場合はllama.cpp側が優先するため、設定できなくてよい
    /// Vulkanデバイスが無い環境では、負の秒数だけを検証する
    func testSetGGMLVulkanKeepaliveRequiresVulkanDevice() throws {
        try requireGGMLBackendDirectory()
        defer { setGGMLVulkanKeepalive(device: "", seconds: 0) }
        XCTAssertFalse(
            setGGMLVulkanKeepalive(device: "", seconds: -1),
            "負の秒数は設定できないはず")

        let environmentValue = getenv("GGML_VK_KEEPALIVE").map { String(cString: $0) } ?? ""
        let devices = getZenzaiDevices()
        let vulkanName = devices.first(where: { $0.name.hasPrefix("Vulkan") })?.name
        if strtol(environmentValue, nil, 10) > 0 {
            XCTAssertFalse(setGGMLVulkanKeepalive(device: "", seconds: 0))
            if let vulkanName {
                XCTAssertFalse(setGGMLVulkanKeepalive(device: vulkanName, seconds: 3))
            }
            return
        }

        guard let vulkanName else {
            return
        }
        XCTAssertTrue(setGGMLVulkanKeepalive(device: vulkanName, seconds: 3))
        XCTAssertTrue(setGGMLVulkanKeepalive(device: "", seconds: 0))
    }

    // MARK: GPUフォールバックの有効判定

    func testGPUFallbackActiveTable() {
        for outcome in [BackendProbeOutcome.crashed(signal: SIGILL), .failedExit(code: 1), .timedOut, .spawnFailed("reason")] {
            XCTAssertTrue(zenzaiGPUFallbackActive(outcome), "\(outcome) should trigger the fallback")
        }
        XCTAssertFalse(zenzaiGPUFallbackActive(nil))
        XCTAssertFalse(zenzaiGPUFallbackActive(.success))
    }

    // MARK: GPUクラッシュ記録ガード

    /// GPUクラッシュ記録ガードの検証用に、テスト実行ファイル自身を子プロセスとして起動して結果を待つ
    ///
    /// 子は[testGPUCrashGuardChildEntry]だけを実行し、親の環境をそのまま引き継ぐ
    ///
    /// 期限の10秒を超えた場合は終了を要求し、終わらなければ強制終了して失敗を記録する
    ///
    /// - Parameters:
    ///   - caseName: 子で実行するケース名
    ///   - record: 子が記録ファイルに使うパス
    ///   - file: 失敗を記録するファイル
    ///   - line: 失敗を記録する行
    /// - Returns: 子の終了理由と終了状態、起動または待機に失敗した場合はnil
    private func runGPUCrashGuardChildProcess(
        caseName: String,
        record: URL,
        file: StaticString = #filePath,
        line: UInt = #line
    ) -> (reason: Process.TerminationReason, status: Int32)? {
        guard let executable = resolveSelfExecutablePath() else {
            XCTFail("failed to resolve test executable path", file: file, line: line)
            return nil
        }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: executable)
        process.arguments = ["hazkey_server_tests.BackendProbeTests/testGPUCrashGuardChildEntry"]
        var environment = ProcessInfo.processInfo.environment
        environment["HAZKEY_GPU_CRASH_GUARD_CHILD"] = caseName
        environment["HAZKEY_GPU_CRASH_GUARD_RECORD"] = record.path
        process.environment = environment
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
        } catch {
            XCTFail("failed to launch GPU crash guard child: \(error)", file: file, line: line)
            return nil
        }
        let deadline = ContinuousClock.now.advanced(by: .seconds(10))
        while process.isRunning {
            if ContinuousClock.now >= deadline {
                process.terminate()
                let graceDeadline = ContinuousClock.now.advanced(by: .seconds(1))
                while process.isRunning && ContinuousClock.now < graceDeadline {
                    usleep(10_000)
                }
                if process.isRunning {
                    _ = kill(process.processIdentifier, SIGKILL)
                    let killDeadline = ContinuousClock.now.advanced(by: .seconds(2))
                    while process.isRunning && ContinuousClock.now < killDeadline {
                        usleep(10_000)
                    }
                }
                XCTFail(
                    "GPU crash guard child (\(caseName)) did not exit in time",
                    file: file, line: line)
                return nil
            }
            usleep(10_000)
        }
        return (process.terminationReason, process.terminationStatus)
    }

    /// GPUクラッシュ記録ガードの子プロセスとしてケースを実行する
    ///
    /// 環境変数[HAZKEY_GPU_CRASH_GUARD_CHILD]と[HAZKEY_GPU_CRASH_GUARD_RECORD]が無い場合はスキップする
    ///
    /// - Throws: 通常のテスト実行では[XCTSkip]
    func testGPUCrashGuardChildEntry() throws {
        let environment = ProcessInfo.processInfo.environment
        guard let caseName = environment["HAZKEY_GPU_CRASH_GUARD_CHILD"],
            let recordPath = environment["HAZKEY_GPU_CRASH_GUARD_RECORD"]
        else {
            throw XCTSkip("GPUクラッシュ記録ガードの親テストからだけ実行する")
        }
        switch caseName {
        case "a":
            signal(SIGABRT, SIG_DFL)
            if hazkey_gpu_crash_guard_install(recordPath) != 0 { _exit(90) }
            _ = try? withGPUCrashGuard(deviceName: "Vulkan0") {
                throw CocoaError(.fileNoSuchFile)
            }
            _ = raise(SIGABRT)
            _exit(91)
        case "b":
            var action = sigaction()
            action.__sigaction_handler.sa_handler = gpuCrashGuardTestAbortHandler
            action.sa_flags = 0
            sigemptyset(&action.sa_mask)
            if sigaction(SIGABRT, &action, nil) != 0 { _exit(92) }
            if hazkey_gpu_crash_guard_install(recordPath) != 0 { _exit(93) }
            withGPUCrashGuard(deviceName: "Vulkan0") {
                withGPUCrashGuard(deviceName: "Vulkan0") {}
                Thread { abort() }.start()
                // ワーカーのabort()を待つ間はガードを維持し、期限は親側の10秒に任せる
                while true { _ = sleep(60) }
            }
            _exit(94)
        case "c":
            let page = mmap(nil, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
            guard let page, Int(bitPattern: page) != -1 else { _exit(95) }
            gpuCrashGuardTestFaultAddress = page
            var action = sigaction()
            action.__sigaction_handler.sa_sigaction = gpuCrashGuardTestSegfaultHandler
            action.sa_flags = SA_SIGINFO
            sigemptyset(&action.sa_mask)
            if sigaction(SIGSEGV, &action, nil) != 0 { _exit(96) }
            if hazkey_gpu_crash_guard_install(recordPath) != 0 { _exit(97) }
            withGPUCrashGuard(deviceName: "Vulkan1") {
                page.storeBytes(of: UInt8(1), as: UInt8.self)
            }
            _exit(98)
        default:
            _exit(99)
        }
    }

    /// ガード区間内の致命的シグナルだけが記録ファイルを残すことを子プロセスで確かめる
    ///
    /// 例外で区間を抜けた後のSIGABRTは記録せず、入れ子の内側を抜けた後も外側の区間は記録する
    ///
    /// 別スレッドのabort()が元のカスタムSIGABRTハンドラへ直接連鎖することを確かめ、
    /// 元のSA_SIGINFOハンドラが元のフォルトアドレスを受け取ることも確認する
    func testGPUCrashGuardWritesRecordOnlyInsideGuard() throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        let recordA = root.appendingPathComponent("guard-a")
        let recordB = root.appendingPathComponent("guard-b")
        let recordC = root.appendingPathComponent("guard-c")

        let statusA = runGPUCrashGuardChildProcess(caseName: "a", record: recordA)
        if let statusA {
            XCTAssertEqual(statusA.reason, .uncaughtSignal)
            XCTAssertEqual(statusA.status, SIGABRT)
        }
        XCTAssertFalse(FileManager.default.fileExists(atPath: recordA.path))

        let statusB = runGPUCrashGuardChildProcess(caseName: "b", record: recordB)
        if let statusB {
            XCTAssertEqual(statusB.reason, .exit)
            XCTAssertEqual(statusB.status, 43)
        }
        XCTAssertEqual(try String(contentsOf: recordB, encoding: .utf8), "Vulkan0")

        let statusC = runGPUCrashGuardChildProcess(caseName: "c", record: recordC)
        if let statusC {
            XCTAssertEqual(statusC.reason, .exit)
            XCTAssertEqual(statusC.status, 42)
        }
        XCTAssertEqual(try String(contentsOf: recordC, encoding: .utf8), "Vulkan1")
    }

    /// 起動時の回復で記録と一致するプロファイルだけがCPUへ切り替わり、記録削除と通知フラグ更新が行われることを確かめる
    ///
    /// 先頭以外だけ一致する記録では通知フラグを立てず、空の記録では全GPUプロファイルをCPUへ切り替えることも確認する
    ///
    /// 先頭がCPUのまま別項目を保存しても通知フラグは残り、GPUを選び直して保存すると戻ることもあわせて確認する
    func testRecoverFromGPUCrashRecordSwitchesProfilesToCPU() throws {
        func withScenario(
            devices: [String],
            crashRecord: Data,
            verify: (HazkeyServerConfig, URL) throws -> Void
        ) throws {
            try TestXDG.withTemporary { _ in
                let initialProfiles = devices.enumerated().map { index, device in
                    var profile = HazkeyServerConfig.genDefaultConfig()
                    profile.profileName = "Profile\(index)"
                    profile.zenzaiBackendDeviceName = device
                    return profile
                }
                try HazkeyServerConfig().saveConfig(initialProfiles)

                let recordURL = gpuCrashRecordURL()
                try FileManager.default.createDirectory(
                    at: recordURL.deletingLastPathComponent(), withIntermediateDirectories: true)
                try crashRecord.write(to: recordURL)

                let recovered = HazkeyServerConfig()
                try verify(recovered, recordURL)
            }
        }

        try withScenario(devices: ["Vulkan0", "Vulkan1"], crashRecord: Data("Vulkan0".utf8)) {
            recovered, recordURL in
            XCTAssertEqual(recovered.profiles.map(\.zenzaiBackendDeviceName), ["CPU", "Vulkan1"])
            XCTAssertEqual(recovered.currentProfile.zenzaiBackendDeviceName, "CPU")
            XCTAssertFalse(FileManager.default.fileExists(atPath: recordURL.path))
            XCTAssertTrue(recovered.getCurrentConfig().currentConfig.zenzaiGpuCrashFallback)
            XCTAssertEqual(
                try HazkeyServerConfig.loadConfig().map(\.zenzaiBackendDeviceName),
                ["CPU", "Vulkan1"])

            var keptCPU = recovered.profiles
            keptCPU[0].useRichSuggestion = !keptCPU[0].useRichSuggestion
            try recovered.saveConfig(keptCPU)
            XCTAssertTrue(recovered.getCurrentConfig().currentConfig.zenzaiGpuCrashFallback)

            var reselected = recovered.profiles
            reselected[0].zenzaiBackendDeviceName = "Vulkan0"
            try recovered.saveConfig(reselected)
            XCTAssertFalse(recovered.getCurrentConfig().currentConfig.zenzaiGpuCrashFallback)
        }

        try withScenario(devices: ["Vulkan1", "Vulkan0"], crashRecord: Data("Vulkan0".utf8)) {
            recovered, recordURL in
            XCTAssertEqual(recovered.profiles.map(\.zenzaiBackendDeviceName), ["Vulkan1", "CPU"])
            XCTAssertFalse(FileManager.default.fileExists(atPath: recordURL.path))
            XCTAssertFalse(recovered.getCurrentConfig().currentConfig.zenzaiGpuCrashFallback)
            XCTAssertEqual(
                try HazkeyServerConfig.loadConfig().map(\.zenzaiBackendDeviceName),
                ["Vulkan1", "CPU"])
        }

        try withScenario(devices: ["Vulkan0", "Vulkan1"], crashRecord: Data()) {
            recovered, recordURL in
            XCTAssertEqual(recovered.profiles.map(\.zenzaiBackendDeviceName), ["CPU", "CPU"])
            XCTAssertFalse(FileManager.default.fileExists(atPath: recordURL.path))
            XCTAssertTrue(recovered.getCurrentConfig().currentConfig.zenzaiGpuCrashFallback)
            XCTAssertEqual(
                try HazkeyServerConfig.loadConfig().map(\.zenzaiBackendDeviceName),
                ["CPU", "CPU"])
        }
    }
}

/// SIGSEGVハンドラの検証で期待するフォルトアドレス
private nonisolated(unsafe) var gpuCrashGuardTestFaultAddress: UnsafeMutableRawPointer?

/// 元のカスタムSIGABRTハンドラで、終了コード43で終了する
private let gpuCrashGuardTestAbortHandler: @convention(c) (Int32) -> Void = { _ in
    _exit(43)
}

/// 元のSA_SIGINFOハンドラとしてフォルトの種類とアドレスを確認し、結果を終了コードで返す
private func gpuCrashGuardTestSegfaultHandler(
    _ signalNumber: Int32,
    _ info: UnsafeMutablePointer<siginfo_t>?,
    _ context: UnsafeMutableRawPointer?
) {
    _ = signalNumber
    _ = context
    guard let info else { _exit(43) }
    if info.pointee.si_code == SEGV_ACCERR,
        info.pointee._sifields._sigfault.si_addr == gpuCrashGuardTestFaultAddress {
        _exit(42)
    }
    _exit(43)
}
