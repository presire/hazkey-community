import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftProtobuf
import XCTest

@testable import hazkey_server
/// Jinen v2で空白を含むユーザ辞書の語が崩れないことを確かめる実モデルの回帰テスト
///
/// 環境変数HAZKEY_JINEN_MODELが空でない実在のモデルファイルを指すときだけ実行されるオプトインのテスト
///
/// モデルはCPU固定で読み込み、学習・設定・辞書・キャッシュの保存先は一時ディレクトリへ隔離する
final class JinenSubwordRegressionTests: XCTestCase {
    /// 検証対象のモデルを環境変数から解決する
    ///
    /// 未設定・空・実在しないパスの場合は実行せずにスキップする
    ///
    /// - Returns: 実体へ解決済みのモデルURL
    /// - Throws: スキップの通知
    private func jinenModelURL() throws -> URL {
        let path = ProcessInfo.processInfo.environment["HAZKEY_JINEN_MODEL"] ?? ""
        try XCTSkipUnless(
            !path.isEmpty,
            "Set HAZKEY_JINEN_MODEL to a Jinen v2 model file to run the real-model regression tests")
        let url = URL(fileURLWithPath: path).resolvingSymlinksInPath()
        var isDirectory: ObjCBool = false
        let exists = FileManager.default.fileExists(atPath: url.path, isDirectory: &isDirectory)
        try XCTSkipUnless(
            exists && !isDirectory.boolValue,
            "HAZKEY_JINEN_MODEL must point to an existing model file")
        return url
    }

    /// モデルを読み込めなかったことを表すエラー
    private struct ModelLoadFailure: Error, CustomStringConvertible {
        /// 失敗の説明
        let description: String
    }

    /// 一時ディレクトリ上に、学習・設定・辞書・キャッシュの保存先を隔離した環境を作って渡す
    ///
    /// 環境変数を差し替えてからbodyを実行し、終了後は元の値へ戻して一時ディレクトリを削除する
    ///
    /// - Parameter body: 隔離したルートURLを受け取り、テスト本体を実行するクロージャ
    /// - Throws: 一時領域の作成失敗やbodyが投げるエラー
    private func withIsolatedRoot(_ body: (URL) throws -> Void) throws {
        let root = try TestTempRoot.make()
        defer { try? FileManager.default.removeItem(at: root) }
        var environment: [String: String] = [:]
        for (variable, directory) in [
            "XDG_DATA_HOME": "data", "XDG_CONFIG_HOME": "config", "XDG_CACHE_HOME": "cache",
            "XDG_RUNTIME_DIR": "runtime", "XDG_STATE_HOME": "state",
        ] {
            let path = root.appendingPathComponent(directory)
            try FileManager.default.createDirectory(at: path, withIntermediateDirectories: true)
            environment[variable] = path.path
        }
        environment["HAZKEY_DICTIONARY"] = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("azooKey_dictionary_storage/Dictionary").path
        environment["HAZKEY_ZENZAI_DEADLINE_MS"] = "0"
        let original = ProcessInfo.processInfo.environment
        defer {
            for variable in environment.keys {
                if let value = original[variable] { setenv(variable, value, 1) }
                else { unsetenv(variable) }
            }
        }
        for (variable, value) in environment { XCTAssertEqual(setenv(variable, value, 1), 0) }
        try body(root)
    }

    /// 隔離環境上にJinen v2を使う接続状態を作る
    ///
    /// モデルはCPU固定で読み込み、読み込みとウォームアップの成功を確認する
    ///
    /// - Parameter modelURL: 実体へ解決済みのモデルURL
    /// - Returns: 学習を使わずユーザ辞書を使う接続状態
    /// - Throws: モデルを読み込めなかった場合のModelLoadFailure
    private func makeState(modelURL: URL) throws -> HazkeyServerState {
        let state = HazkeyServerState()
        state.serverConfig.currentProfile.zenzaiEnable = true
        state.serverConfig.currentProfile.zenzaiBackendDeviceName = "CPU"
        state.serverConfig.currentProfile.zenzaiContextualMode = true
        state.serverConfig.currentProfile.useInputHistory = false
        state.serverConfig.currentProfile.stopStoreNewHistory = false
        state.serverConfig.currentProfile.useUserDictionary = true
        state.serverConfig.currentProfile.useTypoCorrection = false
        state.serverConfig.currentProfile.useZenzaiCustomWeight = true
        state.serverConfig.currentProfile.zenzaiWeightPath = modelURL.path
        state.baseConvertRequestOptions = state.serverConfig.genBaseConvertRequestOptions()
        let reload = state.reloadZenzaiModel()
        guard reload.status == .success, state.serverConfig.zenzaiAvailable else {
            state.close()
            throw ModelLoadFailure(description: "Jinen model failed to load: \(reload.errorMessage)")
        }
        return state
    }


    /// 現在の候補リストから変換エンジン由来の表記を入力順に抜き出す
    ///
    /// - Parameter state: 処理を受け持つ接続状態
    /// - Returns: 変換エンジン由来の表記
    private func converterTexts(in state: HazkeyServerState) -> [String] {
        (state.currentCandidateList ?? []).compactMap { entry in
            if case .fromConverter(let candidate) = entry { return candidate.text }
            return nil
        }
    }

    // 空白を含むユーザ辞書の語が、ライブ変換の後の通常変換でも先頭に残ることを確認する
    // llama.cpp が空白を学習時と異なるトークンにすると、整合検査が失敗して保護が外れ、カタカナ表記などに置き換わる
    func testOptInJinenUserDictionaryWordWithSpaceSurvives() throws {
        let modelURL = try jinenModelURL()
        try withIsolatedRoot { root in
            let tsv = root.appendingPathComponent("config/hazkey-community/user_dictionary.tsv")
            try FileManager.default.createDirectory(
                at: tsv.deletingLastPathComponent(), withIntermediateDirectories: true)
            try "くろーどこーど\tClaude Code\nないんてんどーすいっち\tNintendo Switch\n"
                .write(to: tsv, atomically: true, encoding: .utf8)
            let state = try makeState(modelURL: modelURL)
            defer { state.close() }

            for (reading, leftContext, expected) in [
                ("くろーどこーどをつかう", "エディタは", "Claude Codeを使う"),
                ("ないんてんどーすいっちであそぶ", "", "Nintendo Switchで遊ぶ"),
            ] {
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                if !leftContext.isEmpty {
                    XCTAssertEqual(
                        state.setContext(
                            surroundingText: leftContext,
                            anchorIndex: leftContext.unicodeScalars.count
                        ).status,
                        .success)
                }
                for character in reading {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                    XCTAssertEqual(state.getCandidates(is_suggest: true).status, .success)
                }
                XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
                XCTAssertEqual(converterTexts(in: state).first, expected, reading)
            }
        }
    }
}
