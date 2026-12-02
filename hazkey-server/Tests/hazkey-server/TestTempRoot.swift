import Foundation
import Glibc
import XCTest

/// [hazkey-community-server]を起動するテストで共有する、隔離済みの一時ルート
///
/// サーバはソケットパスを[<XDG_RUNTIME_DIR>/hazkey-community-server.<uid>.sock]として導出する
///
/// AF_UNIXの[sun_path]は最大107バイトまでしか使用できない
///
/// [<prefix>-<UUID>]形式の長いディレクトリ名では、ソケットパスがこの上限を超えることがある
///
/// その場合、[bind]はパスを暗黙に切り詰める一方、[chmod]は切り詰め前のパスを使って失敗するため、起動したサーバが終了してテストがタイムアウトする
///
/// [make()]はルートを短く保ち、正規のソケットパスがなお収まらない場合は速やかに失敗させる
enum TestTempRoot {
    /// AF_UNIXの[sun_path]は108バイトの文字配列のため、使用可能なパス長は107バイトである
    ///
    /// 末尾のNULを別に必要とする
    static let maxSocketPathBytes = 107

    /// [/tmp/hk1a2b3c4d5e]のような、一意で短い一時ディレクトリを作成する
    ///
    /// ルートと[runtime]サブディレクトリを0700で作り、ソケットパスが[sun_path]の上限に収まることを確かめる
    ///
    /// - Returns: 作成した一時ルート
    /// - Throws: ディレクトリの作成に失敗した場合、またはソケットパスが上限を超えた場合
    static func make() throws -> URL {
        let token = UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(10)
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("hk\(token)", isDirectory: true)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true,
                                                attributes: [.posixPermissions: 0o700])
        do {
            try FileManager.default.createDirectory(at: url.appendingPathComponent("runtime"),
                                                    withIntermediateDirectories: true,
                                                    attributes: [.posixPermissions: 0o700])
        } catch {
            // ルートだけ残ると後続のテストが同じ名前を使い回せないため、作成途中の内容を消す
            try? FileManager.default.removeItem(at: url)
            throw error
        }
        requireFitsInSunPath(canonicalSocketPath(under: url))
        return url
    }

    /// 標準的な[runtime/]レイアウトでサーバが作成するソケットパス
    ///
    /// - Parameters:
    ///   - root: 一時ルート
    ///   - uid: ソケット名に使うユーザID (既定は実行中のユーザ)
    /// - Returns: ソケットのパス
    static func canonicalSocketPath(under root: URL, uid: uid_t = getuid()) -> String {
        root.appendingPathComponent("runtime", isDirectory: true)
            .appendingPathComponent("hazkey-community-server.\(uid).sock").path
    }

    /// パスが長すぎる場合、120秒のサーバタイムアウトを待たずにテストを直ちに失敗させる
    ///
    /// - Parameters:
    ///   - socketPath: 検査するソケットパス
    ///   - file: 失敗を記録するファイル (呼び出し元から自動で入る)
    ///   - line: 失敗を記録する行 (呼び出し元から自動で入る)
    static func requireFitsInSunPath(
        _ socketPath: String, file: StaticString = #filePath, line: UInt = #line
    ) {
        guard socketPath.utf8.count <= maxSocketPathBytes else {
            XCTFail(
                "AF_UNIX socket path is \(socketPath.utf8.count) bytes, exceeding the "
                    + "\(maxSocketPathBytes)-byte sun_path limit: \(socketPath)",
                file: file, line: line)
            return
        }
    }
}
