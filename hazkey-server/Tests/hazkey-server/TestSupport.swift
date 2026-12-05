import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// 一時ディレクトリをXDGの各ディレクトリとして差し替えるテストの基底クラス
///
/// [XDG_CONFIG_HOME] などの環境変数を一時領域へ向け、終了時に元の値へ戻して一時領域を削除する
///
/// [HAZKEY_DICTIONARY] はリポジトリ同梱の辞書を指す
///
/// 追加の環境変数は [sandboxEnvironmentOverrides] で、環境変数を設定する前に用意するファイルは [prepareSandbox] で指定する
class HazkeyTestCase: XCTestCase {
    /// テストごとの一時ルート
    private(set) var temporaryDirectory: URL!

    private var originalEnvironment: [String: String?] = [:]

    private enum SandboxError: Error {
        case setEnvironmentFailed(String)
        case createDirectoryFailed(String)
    }

    /// 基底のXDG設定に加えて差し替える環境変数
    ///
    /// 値は一時ルート内のパスを組み立てて返す
    var sandboxEnvironmentOverrides: [String: String] { [:] }

    /// 環境変数を設定する前に一時ルートへ用意する内容
    func prepareSandbox() throws {}

    /// パッケージのルート
    static var packageRoot: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
    }

    /// リポジトリのルート
    static var repositoryRoot: URL {
        packageRoot.deletingLastPathComponent()
    }

    /// 同梱のシステム辞書
    static var dictionaryDirectory: URL {
        packageRoot.appendingPathComponent(
            "azooKey_dictionary_storage/Dictionary", isDirectory: true)
    }

    override func setUpWithError() throws {
        let root = try TestTempRoot.make()
        temporaryDirectory = root
        for directory in ["data", "config", "cache", "runtime", "state"] {
            do {
                try FileManager.default.createDirectory(
                    at: root.appendingPathComponent(directory), withIntermediateDirectories: true)
            } catch {
                throw SandboxError.createDirectoryFailed(directory)
            }
        }
        do {
            try FileManager.default.createDirectory(
                at: root.appendingPathComponent("config/hazkey-community"),
                withIntermediateDirectories: true)
        } catch {
            throw SandboxError.createDirectoryFailed("config/hazkey-community")
        }
        try prepareSandbox()

        var values: [String: String] = [
            "XDG_DATA_HOME": root.appendingPathComponent("data").path,
            "XDG_CONFIG_HOME": root.appendingPathComponent("config").path,
            "XDG_CACHE_HOME": root.appendingPathComponent("cache").path,
            "XDG_RUNTIME_DIR": root.appendingPathComponent("runtime").path,
            "XDG_STATE_HOME": root.appendingPathComponent("state").path,
            "HAZKEY_DICTIONARY": Self.dictionaryDirectory.path,
        ]
        for (variable, value) in sandboxEnvironmentOverrides {
            values[variable] = value
        }
        for (variable, value) in values {
            originalEnvironment[variable] = ProcessInfo.processInfo.environment[variable]
            guard setenv(variable, value, 1) == 0 else {
                throw SandboxError.setEnvironmentFailed(variable)
            }
        }
    }

    override func tearDownWithError() throws {
        for (variable, value) in originalEnvironment {
            if let value {
                setenv(variable, value, 1)
            } else {
                unsetenv(variable)
            }
        }
        originalEnvironment.removeAll()
        if let temporaryDirectory {
            try? FileManager.default.removeItem(at: temporaryDirectory)
        }
        temporaryDirectory = nil
    }
}

/// 一時ディレクトリを [XDG_CONFIG_HOME] と [XDG_STATE_HOME] にだけ差し替えて本体を実行する
enum TestXDG {
    private enum SandboxError: Error {
        case createDirectoryFailed(String)
    }

    /// 一時ルートを作り、本体を実行してから元の環境とディレクトリを片付ける
    ///
    /// - Parameter body: 一時ルートを受け取る本体
    /// - Returns: 本体が返した値
    /// - Throws: ディレクトリ作成や本体が投げたエラー
    static func withTemporary<T>(_ body: (URL) throws -> T) throws -> T {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(
            "hazkey-test-\(UUID().uuidString)", isDirectory: true)
        let configDirectory = root.appendingPathComponent("config", isDirectory: true)
        let stateDirectory = root.appendingPathComponent("state", isDirectory: true)
        let originalConfigDirectory = ProcessInfo.processInfo.environment["XDG_CONFIG_HOME"]
        let originalStateDirectory = ProcessInfo.processInfo.environment["XDG_STATE_HOME"]
        do {
            try FileManager.default.createDirectory(
                at: configDirectory, withIntermediateDirectories: true)
            try FileManager.default.createDirectory(
                at: stateDirectory, withIntermediateDirectories: true)
        } catch {
            throw SandboxError.createDirectoryFailed(root.lastPathComponent)
        }
        setenv("XDG_CONFIG_HOME", configDirectory.path, 1)
        setenv("XDG_STATE_HOME", stateDirectory.path, 1)
        defer {
            if let originalConfigDirectory {
                setenv("XDG_CONFIG_HOME", originalConfigDirectory, 1)
            } else {
                unsetenv("XDG_CONFIG_HOME")
            }
            if let originalStateDirectory {
                setenv("XDG_STATE_HOME", originalStateDirectory, 1)
            } else {
                unsetenv("XDG_STATE_HOME")
            }
            try? FileManager.default.removeItem(at: root)
        }
        return try body(root)
    }
}

/// サーバのプロトコル処理を直接呼ぶ薄いヘルパー
enum ServerRPC {
    /// リクエストを1つの接続セッションで処理し、応答を返す
    ///
    /// - Parameters:
    ///   - request: 送信するリクエスト
    ///   - state: 処理を実行する接続セッション
    /// - Returns: サーバが返した応答
    /// - Throws: リクエストまたは応答のシリアライズに失敗した場合のエラー
    static func send(
        _ request: Hazkey_RequestEnvelope,
        to state: HazkeyServerState
    ) throws -> Hazkey_ResponseEnvelope {
        try Hazkey_ResponseEnvelope(
            serializedBytes: ProtocolHandler(state: state).processProto(
                data: try request.serializedData()))
    }
}
