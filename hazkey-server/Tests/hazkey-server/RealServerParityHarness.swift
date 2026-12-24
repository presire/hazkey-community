import Foundation
import Glibc
import SwiftProtobuf
#if canImport(CHazkeyLinux)
import CHazkeyLinux
#endif

@testable import hazkey_server

/// 実サーババイナリを別プロセスで起動するテスト用ハーネス
///
/// 実サーバの起動・接続処理を、複数のテストから再利用できる形にまとめたもの
///
/// RPCのフレーミング (4バイトのビッグエンディアン長の後にprotobufの本体) も同じものを使う
///
/// - Note: 応答の生バイト列を比較するテストがあるため、[HazkeyServerConnector]は使わず、[HarnessRPCClient]で直接ソケットを読み書きする
/// - Note: サーバの環境変数は許可リストで組み立て、親プロセスの環境を丸ごと継承しない
/// - Note: XCTestのランナーが持つ[VK_*]を子へ渡すと、実サーバのバックエンドプローブを利用者が上書きした扱いになり、意図したGPUで動かなくなる
/// - Note: ソケット・設定・学習・証跡はすべて一時ルート配下のXDGディレクトリに隔離する
final class RealServerSession {
    /// 一時ルート
    let rootURL: URL
    /// サーバが作るソケットのパス (一時ルート配下)
    let socketPath: String
    /// サーバの標準出力と標準エラーを書き出すファイル
    let serverLogURL: URL
    /// 性能証跡のJSON Linesファイル
    let perfEvidenceURL: URL
    /// 実際に子プロセスへ渡した環境変数
    ///
    /// [VK_*]を含まないことをテストから確認できるよう公開する
    let launchedEnvironment: [String: String]
    /// 起動したサーバ実行ファイルのパス
    let executablePath: String
    /// 起動したサーバのPID
    let launchedPID: pid_t

    /// 起動したサーバプロセス
    private let process: Process
    /// プロセスの標準出力・標準エラーを書き出すハンドル
    private let logHandle: FileHandle
    /// サーバへ接続するクライアント
    private let client: HarnessRPCClient
    /// [shutdown]が呼ばれたかどうか
    private var stopped = false
    /// サーバプロセスが終了したことを確認できたかどうか
    private var exitedCleanly = false

    /// 一時ルートと隔離したXDGディレクトリを作り、サーバを起動してソケットへ接続する
    ///
    /// - Parameters:
    ///   - modelPath: [HAZKEY_ZENZAI_MODEL]へ渡すモデルファイルのパス
    ///   - reuse: [HAZKEY_ZENZAI_RICH_LOGITS_REUSE]へ渡す値
    ///   - extraEnvironment: 追加で渡す環境変数 ([VK_]で始まるキーは拒否し、必須の変数は無視する)
    ///   - backendDirectoryOverride: バックエンド探索ディレクトリ ([GGML_BACKEND_DIR]) の上書き値 (nilの場合は親環境の値を使う)
    ///   - initialProfiles: 起動前に[config.json]へ書くプロファイル (nilの場合は書かない)
    /// - Returns: 起動済みのセッション
    /// - Throws: ディレクトリ作成・環境構築・起動・接続のいずれかに失敗した場合
    static func launch(
        modelPath: String, reuse: Bool, extraEnvironment: [String: String],
        backendDirectoryOverride: String? = nil,
        initialProfiles: [Hazkey_Config_Profile]? = nil
    ) throws -> RealServerSession {
        let root = try TestTempRoot.make()
        var handleForCleanup: FileHandle?
        var processForCleanup: Process?

        do {
            let runtimeURL = root.appendingPathComponent("runtime", isDirectory: true)
            try FileManager.default.createDirectory(
                at: runtimeURL, withIntermediateDirectories: true,
                attributes: [.posixPermissions: 0o700])
            // サーバは[XDG_RUNTIME_DIR]が自UID所有かつ0700のときだけ使う
            // そうでない場合は/tmpのフォールバックへ移り、ソケットが一時ルートの外へ出る
            guard chmod(runtimeURL.path, 0o700) == 0 else {
                throw RealServerHarnessError.runtimeDirectoryChmodFailed(runtimeURL.path, errno)
            }
            for directory in ["data", "config", "cache", "state"] {
                try FileManager.default.createDirectory(
                    at: root.appendingPathComponent(directory, isDirectory: true),
                    withIntermediateDirectories: true)
            }
            if let initialProfiles {
                try writeInitialProfiles(initialProfiles, root: root)
            }

            let socketPath = TestTempRoot.canonicalSocketPath(under: root)
            let rootPrefix = root.standardizedFileURL.path + "/"
            guard URL(fileURLWithPath: socketPath).standardizedFileURL.path.hasPrefix(rootPrefix) else {
                throw RealServerHarnessError.socketEscapesSandbox(socketPath)
            }
            TestTempRoot.requireFitsInSunPath(socketPath)

            let environment = try makeEnvironment(
                root: root, modelPath: modelPath, reuse: reuse, extra: extraEnvironment,
                backendDirectoryOverride: backendDirectoryOverride)

            let perfURL = root.appendingPathComponent("perf.jsonl", isDirectory: false)
            try createPrivateFile(at: perfURL)

            let logURL = root.appendingPathComponent("server.log", isDirectory: false)
            guard FileManager.default.createFile(atPath: logURL.path, contents: nil) else {
                throw RealServerHarnessError.logFileCreationFailed(logURL.path)
            }
            guard let handle = FileHandle(forWritingAtPath: logURL.path) else {
                throw RealServerHarnessError.logFileCreationFailed(logURL.path)
            }
            handleForCleanup = handle

            guard let executable = serverExecutable() else {
                throw RealServerHarnessError.serverExecutableMissing(
                    TestServerBinary.candidatePaths(packageRoot: packageRoot).joined(separator: ", "))
            }

            let process = Process()
            process.executableURL = executable
            process.currentDirectoryURL = packageRoot
            process.environment = environment
            process.standardOutput = handle
            process.standardError = handle
            processForCleanup = process
            try process.run()

            try waitForSocket(process: process, socketPath: socketPath, logURL: logURL)
            let client = try connectWithRetry(
                process: process, socketPath: socketPath, logURL: logURL)

            handleForCleanup = nil
            processForCleanup = nil
            return RealServerSession(
                rootURL: root,
                socketPath: socketPath,
                process: process,
                client: client,
                logHandle: handle,
                launchedEnvironment: environment,
                executablePath: executable.path,
                launchedPID: process.processIdentifier,
                serverLogURL: logURL,
                perfEvidenceURL: perfURL)
        } catch {
            if let handle = handleForCleanup { try? handle.close() }
            var exited = true
            if let process = processForCleanup {
                exited = terminateProcess(process)
            }
            if exited {
                try? FileManager.default.removeItem(at: root)
            } else if let process = processForCleanup {
                print(
                    "warning: hazkey-server (pid \(process.processIdentifier)) did not exit; "
                        + "leaving \(root.path) in place")
            }
            throw error
        }
    }

    private init(
        rootURL: URL, socketPath: String, process: Process, client: HarnessRPCClient,
        logHandle: FileHandle, launchedEnvironment: [String: String], executablePath: String,
        launchedPID: pid_t, serverLogURL: URL, perfEvidenceURL: URL
    ) {
        self.rootURL = rootURL
        self.socketPath = socketPath
        self.process = process
        self.client = client
        self.logHandle = logHandle
        self.launchedEnvironment = launchedEnvironment
        self.executablePath = executablePath
        self.launchedPID = launchedPID
        self.serverLogURL = serverLogURL
        self.perfEvidenceURL = perfEvidenceURL
    }

    deinit {
        cleanup()
    }

    // MARK: - RPC

    /// 要求を送り、応答の生バイト列を返す
    ///
    /// - Parameter request: 送信する要求
    /// - Returns: 応答のprotobuf本体
    /// - Throws: 送受信に失敗した場合
    func sendRaw(_ request: Hazkey_RequestEnvelope) throws -> Data {
        try client.sendRaw(request)
    }

    /// 要求を送り、応答をデコードして返す
    ///
    /// - Parameter request: 送信する要求
    /// - Returns: デコードした応答
    /// - Throws: 送受信またはデコードに失敗した場合
    func send(_ request: Hazkey_RequestEnvelope) throws -> Hazkey_ResponseEnvelope {
        try Hazkey_ResponseEnvelope(serializedBytes: sendRaw(request))
    }

    /// サーバへの接続だけを閉じる
    ///
    /// プロセスは動かしたまま、新しい接続を開き直す試験で使う
    func closeConnection() {
        client.close()
    }

    // MARK: - 停止と後始末

    /// サーバへSIGTERMを送り、期限付きで終了を待つ
    ///
    /// 応答が無ければSIGKILLを送る
    ///
    /// 終了を確認できない場合は一時ルートを残して失敗する
    ///
    /// 試験の末尾ではこのメソッドを明示的に呼び、停止の失敗を試験の失敗として伝える
    ///
    /// 多重呼び出しできる
    ///
    /// - Throws: プロセスが期限内に終了しなかった場合
    func shutdown() throws {
        guard !stopped else { return }
        stopped = true
        // 先に接続を閉じる (サーバが応答待ちのままSIGTERMを受けると終了が遅れるため)
        client.close()
        exitedCleanly = Self.terminateProcess(process)
        if !exitedCleanly {
            print(
                "warning: hazkey-server (pid \(process.processIdentifier)) did not exit; "
                    + "leaving \(rootURL.path) in place")
            throw RealServerHarnessError.serverDidNotExit(
                process.processIdentifier, rootURL.path)
        }
        try? logHandle.close()
    }

    /// サーバを停止して一時ルートを削除する
    ///
    /// [deinit]から呼ぶベストエフォートの後始末であり、停止の失敗は呼び出し側へ伝えない
    ///
    /// 試験の本文が正常に終わった場合は、このメソッドの前に[shutdown]を呼んで失敗を伝える
    ///
    /// プロセスの終了を確認できない場合は、一時ルートを削除しない
    ///
    /// 多重呼び出しできる
    func cleanup() {
        try? shutdown()
        guard exitedCleanly else { return }
        try? FileManager.default.removeItem(at: rootURL)
    }

    /// SIGTERMを送り、期限付きで終了を待つ
    ///
    /// 終了の確認は[Process.isRunning]のポーリングだけに任せ、[waitpid]は呼ばない
    ///
    /// シグナルの送信直前に[Process.isRunning]を確かめ、終了済みの子へ送らないようにする
    ///
    /// [pidfd]を開ける場合はそのハンドルへ送り、PIDの再利用をまたいで別のプロセスへ送らないようにする
    ///
    /// ただし[Process.isRunning]の確認から[pidfd]を開くまでの間のPIDの再利用は排除できない
    ///
    /// 10秒待っても終了しなければSIGKILLを送り、さらに5秒待つ
    ///
    /// - Parameter process: 停止するプロセス
    /// - Returns: プロセスが終了したかどうか
    private static func terminateProcess(_ process: Process) -> Bool {
        guard process.processIdentifier > 0 else { return true }
        if waitForExit(process, timeout: 0) { return true }
        if process.isRunning { _ = sendSignal(SIGTERM, to: process.processIdentifier) }
        if waitForExit(process, timeout: 10) { return true }
        if process.isRunning { _ = sendSignal(SIGKILL, to: process.processIdentifier) }
        return waitForExit(process, timeout: 5)
    }

    /// プロセスへシグナルを送る
    ///
    /// [pidfd]を開けた場合はそのハンドルへだけ送り、開けない環境では[pid]への[kill]へ退避する
    ///
    /// [pidfd]の作成または送信が[ESRCH]なら終了済みとして成功とし、それ以外の失敗は数値PIDへ退避しない
    ///
    /// 送信前に終了済みのプロセスへ送らない責任は呼び出し側が持つ
    ///
    /// - Parameters:
    ///   - signal: 送るシグナル
    ///   - pid: 送信先のプロセスID
    /// - Returns: 送信に成功したかどうか
    private static func sendSignal(_ signal: Int32, to pid: pid_t) -> Bool {
        #if canImport(CHazkeyLinux)
        let fd = hazkey_pidfd_open(pid)
        if fd >= 0 {
            defer { close(fd) }
            if hazkey_pidfd_send_signal(fd, signal) == 0 { return true }
            return errno == ESRCH
        }
        if errno == ESRCH { return true }
        #endif
        return kill(pid, signal) == 0 || errno == ESRCH
    }

    /// プロセスの終了を期限付きで待つ
    ///
    /// - Parameters:
    ///   - process: 待つプロセス
    ///   - timeout: 待つ秒数
    /// - Returns: 制限時間内に終了したかどうか
    private static func waitForExit(_ process: Process, timeout: TimeInterval) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while process.isRunning {
            if Date() >= deadline { return false }
            usleep(50_000)
        }
        return true
    }

    // MARK: - ログと証跡

    /// サーバのログを返す
    ///
    /// - Returns: [server.log]の内容 (読めない場合は空文字列)
    func serverLog() -> String {
        Self.logText(at: serverLogURL)
    }

    /// サーバのログの末尾を返す
    ///
    /// - Parameter lines: 末尾から残す行数
    /// - Returns: 末尾の行を改行で連結した文字列
    func serverLogTail(lines: Int) -> String {
        let allLines = serverLog().split(separator: "\n", omittingEmptySubsequences: false)
        return allLines.suffix(lines).joined(separator: "\n")
    }

    /// 性能証跡のイベント列を返す
    ///
    /// - Returns: JSONオブジェクトの配列
    /// - Throws: ファイルを読めない、またはJSONとして解釈できない行がある場合
    func perfEvents() throws -> [[String: Any]] {
        let data: Data
        do {
            data = try Data(contentsOf: perfEvidenceURL)
        } catch {
            throw RealServerHarnessError.ioFailure(
                "failed to read the perf evidence \(perfEvidenceURL.path): \(error)")
        }
        guard let text = String(data: data, encoding: .utf8) else {
            throw RealServerHarnessError.perfEvidenceParseFailure(0, "the file is not UTF-8")
        }
        var lines = text.components(separatedBy: "\n")
        if lines.last == "" { lines.removeLast() }
        var events: [[String: Any]] = []
        for (index, line) in lines.enumerated() {
            guard let lineData = line.data(using: .utf8),
                let object = try? JSONSerialization.jsonObject(with: lineData),
                let event = object as? [String: Any]
            else {
                throw RealServerHarnessError.perfEvidenceParseFailure(
                    index + 1, String(line.prefix(200)))
            }
            events.append(event)
        }
        return events
    }

    // MARK: - 起動の補助

    /// テストパッケージのルート (リポジトリの[hazkey-server/])
    private static var packageRoot: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
    }

    /// テストが起動するサーバ実行ファイルを解決する
    private static func serverExecutable() -> URL? {
        TestServerBinary.resolve(packageRoot: packageRoot)
    }

    /// 親から引き継ぐ環境変数のキー
    private static let inheritedEnvironmentKeys = ["PATH", "LANG", "LD_LIBRARY_PATH"]

    /// 子プロセスへ渡す環境変数を許可リストで組み立てる
    ///
    /// - Parameters:
    ///   - root: 一時ルート
    ///   - modelPath: Zenzaiモデルのパス
    ///   - reuse: リッチ評価のロジット行を使い回すかどうか
    ///   - extra: 追加の環境変数 ([VK_*]と既に設定済みのキーは無視する)
    ///   - backendDirectoryOverride: バックエンド探索ディレクトリ ([GGML_BACKEND_DIR]) の上書き値 (nilの場合は親環境の値を使う)
    /// - Returns: 子プロセスの環境変数
    /// - Throws: 必須の[GGML_BACKEND_DIR]が親環境にも上書きにも無い場合
    private static func makeEnvironment(
        root: URL, modelPath: String, reuse: Bool, extra: [String: String],
        backendDirectoryOverride: String? = nil
    ) throws -> [String: String] {
        let parent = ProcessInfo.processInfo.environment
        var environment: [String: String] = [:]
        for key in inheritedEnvironmentKeys + ["GGML_BACKEND_DIR"] {
            if let value = parent[key], !value.isEmpty {
                environment[key] = value
            }
        }
        // 実ハードウェア向けのビルドでは、GGMLのバックエンドはビルドディレクトリに置かれる
        // 親環境から場所を受け取れない場合、Vulkanデバイスを列挙できない
        if let backendDirectoryOverride, !backendDirectoryOverride.isEmpty {
            environment["GGML_BACKEND_DIR"] = backendDirectoryOverride
        }
        guard environment["GGML_BACKEND_DIR"] != nil else {
            throw RealServerHarnessError.missingBackendDirectory
        }

        for (key, directory) in [
            ("XDG_DATA_HOME", "data"), ("XDG_CONFIG_HOME", "config"),
            ("XDG_CACHE_HOME", "cache"), ("XDG_RUNTIME_DIR", "runtime"),
            ("XDG_STATE_HOME", "state"),
        ] {
            environment[key] = root.appendingPathComponent(directory, isDirectory: true).path
        }
        environment["HOME"] = root.path
        environment["HAZKEY_DICTIONARY"] = packageRoot
            .appendingPathComponent("azooKey_dictionary_storage/Dictionary", isDirectory: true).path
        environment["HAZKEY_ZENZAI_MODEL"] = modelPath
        environment["HAZKEY_ZENZAI_DEADLINE_MS"] = "0"
        environment["HAZKEY_ZENZAI_RICH_LOGITS_REUSE"] = reuse ? "1" : "0"
        environment["HAZKEY_PERF_EVIDENCE"] = root
            .appendingPathComponent("perf.jsonl", isDirectory: false).path

        // Vulkanの上書き指定は、利用者の指定と取り違えないよう受け付けない
        if let rejected = extra.keys.first(where: { $0.hasPrefix("VK_") }) {
            throw RealServerHarnessError.vulkanOverrideRejected(rejected)
        }
        // 追加指定は、必須の変数を上書きできない
        for (key, value) in extra where environment[key] == nil {
            environment[key] = value
        }
        return environment
    }

    /// 起動前に[config.json]へプロファイルの配列を書く
    ///
    /// サーバの[getConfigDirectory]と同じ位置 ([XDG_CONFIG_HOME]配下の[hazkey-community]) へ置く
    ///
    /// - Parameters:
    ///   - profiles: 書くプロファイル
    ///   - root: 一時ルート
    /// - Throws: ディレクトリ作成・JSON化・書き込みに失敗した場合
    private static func writeInitialProfiles(
        _ profiles: [Hazkey_Config_Profile], root: URL
    ) throws {
        let directory = root
            .appendingPathComponent("config", isDirectory: true)
            .appendingPathComponent("hazkey-community", isDirectory: true)
        try FileManager.default.createDirectory(
            at: directory, withIntermediateDirectories: true)
        var data = Data([UInt8(ascii: "[")])
        for (index, profile) in profiles.enumerated() {
            if index > 0 { data.append(UInt8(ascii: ",")) }
            data.append(try profile.jsonUTF8Data())
        }
        data.append(UInt8(ascii: "]"))
        let url = directory.appendingPathComponent("config.json", isDirectory: false)
        guard FileManager.default.createFile(atPath: url.path, contents: data) else {
            throw RealServerHarnessError.ioFailure(
                "failed to create the initial config \(url.path)")
        }
        try FileManager.default.setAttributes(
            [.posixPermissions: 0o600], ofItemAtPath: url.path)
    }

    /// 所有者だけが読み書きできる通常ファイルを作る
    ///
    /// [PerfProbe]は0600・通常ファイル・リンク数1のときだけ証跡を書く
    ///
    /// - Parameter url: 作るファイル
    /// - Throws: 作成または権限設定に失敗した場合
    private static func createPrivateFile(at url: URL) throws {
        let descriptor = open(
            url.path, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0o600)
        guard descriptor >= 0 else {
            throw RealServerHarnessError.perfFileCreationFailed(url.path, errno)
        }
        close(descriptor)
        guard chmod(url.path, 0o600) == 0 else {
            throw RealServerHarnessError.perfFileCreationFailed(url.path, errno)
        }
    }

    /// ソケットが現れるまで待つ
    ///
    /// 隔離した[XDG_RUNTIME_DIR]内のソケットの出現だけを待ち、期限はプローブの最大5秒に余裕を足した20秒とする
    ///
    /// 共用のフォールバックのソケットは、失敗時の診断情報にだけ含める
    ///
    /// サーバが先に終了した場合は、ログの末尾を含めて直ちに失敗する
    ///
    /// - Parameters:
    ///   - process: 起動したサーバ
    ///   - socketPath: 待つソケットのパス
    ///   - logURL: 失敗時に末尾を読むログ
    /// - Throws: サーバの早期終了、または20秒のタイムアウト
    private static func waitForSocket(
        process: Process, socketPath: String, logURL: URL
    ) throws {
        let deadline = Date().addingTimeInterval(20)
        while Date() < deadline {
            if FileManager.default.fileExists(atPath: socketPath) { return }
            if !process.isRunning {
                throw RealServerHarnessError.serverExited(
                    process.terminationStatus,
                    logTail(at: logURL, lines: 40) + "\n" + fallbackSocketDiagnostic())
            }
            RunLoop.current.run(until: Date().addingTimeInterval(0.05))
        }
        throw RealServerHarnessError.socketTimeout(
            socketPath, logTail(at: logURL, lines: 40) + "\n" + fallbackSocketDiagnostic())
    }

    /// 共用のフォールバックのソケットの状態を診断用に返す
    private static func fallbackSocketDiagnostic() -> String {
        let path = "/tmp/hazkey-community-runtime-\(getuid())/"
            + "hazkey-community-server.\(getuid()).sock"
        let exists = FileManager.default.fileExists(atPath: path)
        return "shared fallback socket \(path) exists=\(exists)"
    }

    /// ソケットへ接続できるまで再試行する
    ///
    /// [bind]の直後は[listen]が終わっていない場合があるため、接続失敗を短い間隔で繰り返す
    ///
    /// - Parameters:
    ///   - process: 起動したサーバ
    ///   - socketPath: 接続先のソケット
    ///   - logURL: 失敗時に末尾を読むログ
    /// - Returns: 接続済みのクライアント
    /// - Throws: サーバの早期終了、または30秒のタイムアウト
    private static func connectWithRetry(
        process: Process, socketPath: String, logURL: URL
    ) throws -> HarnessRPCClient {
        let deadline = Date().addingTimeInterval(30)
        while Date() < deadline {
            do {
                return try HarnessRPCClient(socketPath: socketPath)
            } catch {
                if !process.isRunning {
                    throw RealServerHarnessError.serverExited(
                        process.terminationStatus, logTail(at: logURL, lines: 40))
                }
                RunLoop.current.run(until: Date().addingTimeInterval(0.05))
            }
        }
        throw RealServerHarnessError.socketTimeout(
            socketPath, logTail(at: logURL, lines: 40))
    }

    /// ログファイルの内容を返す
    ///
    /// サーバの標準出力はバッファ単位で書かれ、文字の途中で切れることがあるため、不正なUTF-8は置換文字にして読む
    ///
    /// - Parameter url: 読むファイル
    /// - Returns: ファイルの内容 (読めない場合は空文字列)
    private static func logText(at url: URL) -> String {
        String(decoding: (try? Data(contentsOf: url)) ?? Data(), as: UTF8.self)
    }

    /// ファイルの末尾の行を返す
    ///
    /// - Parameters:
    ///   - url: 読むファイル
    ///   - lines: 末尾から残す行数
    /// - Returns: 末尾の行を改行で連結した文字列
    private static func logTail(at url: URL, lines: Int) -> String {
        logText(at: url).split(separator: "\n", omittingEmptySubsequences: false)
            .suffix(lines).joined(separator: "\n")
    }
}

/// [RealServerSession]と[HarnessRPCClient]が投げるエラー
enum RealServerHarnessError: Error, CustomStringConvertible {
    /// 親環境に[GGML_BACKEND_DIR]が無い
    case missingBackendDirectory
    /// テスト用のサーバ実行ファイルが見つからない
    case serverExecutableMissing(String)
    /// ランタイムディレクトリの権限を0700にできなかった
    case runtimeDirectoryChmodFailed(String, Int32)
    /// ログファイルを作れなかった
    case logFileCreationFailed(String)
    /// 性能証跡ファイルを作れなかった
    case perfFileCreationFailed(String, Int32)
    /// ソケットパスが一時ルートの外へ出た
    case socketEscapesSandbox(String)
    /// サーバがソケットを作る前に終了した
    case serverExited(Int32, String)
    /// ソケットが制限時間内に現れなかった、または接続できなかった
    case socketTimeout(String, String)
    /// 停止を要求したサーバが期限内に終了しなかった
    case serverDidNotExit(Int32, String)
    /// 追加の環境変数にVulkanの上書き指定が含まれていた
    case vulkanOverrideRejected(String)
    /// 性能証跡の行がJSONとして解釈できない
    case perfEvidenceParseFailure(Int, String)
    /// 要求の送受信に失敗した
    case ioFailure(String)

    var description: String {
        switch self {
        case .missingBackendDirectory:
            return "GGML_BACKEND_DIR is not set; the real hardware build needs it to enumerate GPU backends"
        case .serverExecutableMissing(let candidates):
            return "hazkey-server executable was not found; candidates: \(candidates)"
        case .runtimeDirectoryChmodFailed(let path, let code):
            return "failed to chmod 0700 the runtime directory \(path): errno \(code)"
        case .logFileCreationFailed(let path):
            return "failed to create the server log file: \(path)"
        case .perfFileCreationFailed(let path, let code):
            return "failed to create the perf evidence file \(path): errno \(code)"
        case .socketEscapesSandbox(let path):
            return "the server socket escaped the temporary XDG root: \(path)"
        case .serverExited(let status, let tail):
            return "the server exited before the socket was ready (status \(status)); log tail:\n\(tail)"
        case .socketTimeout(let path, let tail):
            return "timed out waiting for the server socket \(path); log tail:\n\(tail)"
        case .serverDidNotExit(let pid, let root):
            return "the server (pid \(pid)) did not exit; leaving \(root) in place"
        case .vulkanOverrideRejected(let key):
            return "extraEnvironment must not contain Vulkan overrides; rejected \(key)"
        case .perfEvidenceParseFailure(let line, let content):
            return "failed to parse the perf evidence line \(line): \(content)"
        case .ioFailure(let message):
            return "socket I/O failed: \(message)"
        }
    }
}

/// テスト用の最小限のUNIXソケットクライアント
///
/// 本番クライアントと同じく、4バイトのビッグエンディアン長の後にprotobufの本体を続けて送受信する
///
/// 受信のタイムアウトは、実モデルのロードと推論を含む要求に合わせて120秒にする
final class HarnessRPCClient {
    private var fileDescriptor: Int32

    /// ソケットへ接続する
    ///
    /// - Parameter socketPath: 接続先のUNIXソケット
    /// - Throws: ソケットの作成・タイムアウト設定・接続のいずれかに失敗した場合
    init(socketPath: String) throws {
        fileDescriptor = socket(AF_UNIX, Int32(SOCK_STREAM.rawValue), 0)
        guard fileDescriptor >= 0 else {
            throw RealServerHarnessError.ioFailure("socket() failed: errno \(errno)")
        }
        var timeout = timeval(tv_sec: 120, tv_usec: 0)
        guard
            setsockopt(
                fileDescriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                socklen_t(MemoryLayout<timeval>.size)) == 0
        else {
            throw RealServerHarnessError.ioFailure("setsockopt(SO_RCVTIMEO) failed: errno \(errno)")
        }
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        _ = socketPath.withCString { pointer in
            strncpy(
                &address.sun_path.0, pointer,
                MemoryLayout.size(ofValue: address.sun_path) - 1)
        }
        let connected = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(fileDescriptor, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard connected == 0 else {
            let code = errno
            close()
            throw RealServerHarnessError.ioFailure("connect(\(socketPath)) failed: errno \(code)")
        }
    }

    deinit { close() }

    /// ソケットを閉じる (多重呼び出しできる)
    func close() {
        if fileDescriptor >= 0 {
            Glibc.close(fileDescriptor)
            fileDescriptor = -1
        }
    }

    /// 要求を送り、応答の生バイト列を返す
    ///
    /// - Parameter request: 送信する要求
    /// - Returns: 応答のprotobuf本体
    /// - Throws: 送受信に失敗した場合、または応答の長さが上限を超えた場合
    func sendRaw(_ request: Hazkey_RequestEnvelope) throws -> Data {
        let body = try request.serializedData()
        var length = UInt32(body.count).bigEndian
        try writeAll(Data(bytes: &length, count: MemoryLayout<UInt32>.size))
        try writeAll(body)
        let header = try readAll(count: MemoryLayout<UInt32>.size)
        let responseLength = header.withUnsafeBytes { $0.load(as: UInt32.self).bigEndian }
        guard responseLength <= Self.maxResponseBytes else {
            throw RealServerHarnessError.ioFailure(
                "response length \(responseLength) exceeds the limit \(Self.maxResponseBytes)")
        }
        return try readAll(count: Int(responseLength))
    }

    /// 応答の長さの上限 (64 MiB)
    private static let maxResponseBytes: UInt32 = 64 * 1024 * 1024

    private func writeAll(_ data: Data) throws {
        try data.withUnsafeBytes { buffer in
            var offset = 0
            while offset < buffer.count {
                // SIGPIPEでテストランナーを落とさないよう[MSG_NOSIGNAL]を使う
                let written = send(
                    fileDescriptor, buffer.baseAddress!.advanced(by: offset),
                    buffer.count - offset, Int32(MSG_NOSIGNAL))
                if written < 0 && errno == EINTR { continue }
                guard written > 0 else {
                    throw RealServerHarnessError.ioFailure("send failed: errno \(errno)")
                }
                offset += written
            }
        }
    }

    private func readAll(count: Int) throws -> Data {
        var data = Data(count: count)
        try data.withUnsafeMutableBytes { buffer in
            var offset = 0
            while offset < buffer.count {
                let readCount = read(
                    fileDescriptor, buffer.baseAddress!.advanced(by: offset),
                    buffer.count - offset)
                guard readCount > 0 else {
                    throw RealServerHarnessError.ioFailure("read failed: errno \(errno)")
                }
                offset += readCount
            }
        }
        return data
    }
}
