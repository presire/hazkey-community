import Foundation
import Glibc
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

    func testVulkanEnvOverridePresentTrueForEachKnownVariable() {
        for variable in vulkanOverrideEnvironmentVariables {
            XCTAssertTrue(
                vulkanEnvOverridePresent(in: [variable: "anything"]),
                "\(variable) should be recognized as a Vulkan override")
        }
    }

    func testVulkanEnvOverridePresentFalseWithoutKnownVariables() {
        XCTAssertFalse(vulkanEnvOverridePresent(in: [:]))
        XCTAssertFalse(vulkanEnvOverridePresent(in: ["PATH": "/usr/bin", "HOME": "/home/x"]))
    }

    // MARK: バックエンドプローブの安全な実行

    func testProbeSuccessOnCleanExit() {
        let outcome = probeVulkanBackendsSafely(
            executablePath: "/bin/sh", arguments: ["-c", "exit 0"])
        XCTAssertEqual(outcome, .success)
    }

    func testProbeFailedExitOnNonZeroExit() {
        let outcome = probeVulkanBackendsSafely(
            executablePath: "/bin/sh", arguments: ["-c", "exit 3"])
        XCTAssertEqual(outcome, .failedExit(code: 3))
    }

    func testProbeCrashedOnSignal() {
        let outcome = probeVulkanBackendsSafely(
            executablePath: "/bin/sh", arguments: ["-c", "kill -ILL $$"])
        XCTAssertEqual(outcome, .crashed(signal: SIGILL))
    }

    func testProbeTimedOutWhenChildHangs() {
        let outcome = probeVulkanBackendsSafely(
            executablePath: "/bin/sh", arguments: ["-c", "sleep 30"], timeoutSeconds: 0.3)
        XCTAssertEqual(outcome, .timedOut)
    }

    func testProbeSpawnFailedOnMissingExecutable() {
        let outcome = probeVulkanBackendsSafely(executablePath: "/nonexistent/hazkey-probe-fixture")
        guard case .spawnFailed = outcome else {
            return XCTFail("expected .spawnFailed, got \(outcome)")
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

    func testProbeRejectsNulArgumentWithoutSpawning() {
        guard case .spawnFailed = probeVulkanBackendsSafely(
            executablePath: "/bin/sh", arguments: ["-c", "exit 0\0exit 1"]) else {
            return XCTFail("Expected argument validation failure")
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

    /// 利用者がVulkan環境変数を指定している場合は、安全確認の子プロセスを起動せず、利用者の指定を信頼する
    ///
    /// 子プロセスを起動していないことは、プローブ結果が[nil]であること (起動すれば必ず何らかの結果が返る) で確かめる
    ///
    /// 存在しないICDを指定するため、実GPUを使う意図はない (ただしVulkanローダーが呼ばれないことまでは保証しない)
    func testLoadDevicesSafelySkipsProbeWhenVulkanOverrideIsSet() throws {
        try requireGGMLBackendDirectory()
        let result = withVulkanEnvironment(["VK_ICD_FILENAMES": "/nonexistent/hazkey-test-icd.json"]) {
            loadZenzaiDevicesSafely()
        }
        XCTAssertNil(result.probeOutcome)
        XCTAssertFalse(zenzaiGPUFallbackActive(result.probeOutcome))
        XCTAssertTrue(result.devices.contains { $0.type == .cpu }, "CPUデバイスが列挙されるはず")
    }

    /// 環境変数の指定が無く、安全確認の子プロセスが失敗した場合は、CPUデバイスだけを返し、フォールバックを通知する
    ///
    /// テストの実行ファイルはサーバ専用の[--probe-backends]を受け付けず、非ゼロ終了またはシグナルで終わる
    ///
    /// ここで確かめるのは「失敗の結果をCPU専用の列挙へ結び付ける分岐」であり、Vulkanローダーが読み込まれないこと自体は保証しない
    ///
    /// (GGMLの登録先はプロセス共有であり、他のテストが先にVulkanを登録していても、返す一覧にはCPUだけが残ることを検査する)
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

    // MARK: 実行中バイナリのパス取得

    func testResolveSelfExecutablePathReturnsNonEmptyPath() {
        let path = resolveSelfExecutablePath()
        XCTAssertNotNil(path)
        XCTAssertFalse(path?.isEmpty ?? true)
    }

    // MARK: GPUフォールバックの有効判定

    func testGPUFallbackActiveForUnsafeOutcomes() {
        XCTAssertTrue(zenzaiGPUFallbackActive(.crashed(signal: SIGILL)))
        XCTAssertTrue(zenzaiGPUFallbackActive(.failedExit(code: 1)))
        XCTAssertTrue(zenzaiGPUFallbackActive(.timedOut))
        XCTAssertTrue(zenzaiGPUFallbackActive(.spawnFailed("reason")))
    }

    func testGPUFallbackInactiveForSafeOrUnhandledOutcomes() {
        XCTAssertFalse(zenzaiGPUFallbackActive(nil))
        XCTAssertFalse(zenzaiGPUFallbackActive(.success))
    }
}
