import Foundation
import Glibc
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
}
