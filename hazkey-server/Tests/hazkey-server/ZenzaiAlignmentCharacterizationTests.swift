import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftProtobuf
import XCTest

@testable import hazkey_server

/// 実モデルを使用するアラインメント区切りの特性テスト
///
/// [HAZKEY_ALIGNMENT_CHARACTERIZATION]が[1]のときだけ実行されるオプトインのテスト群
///
/// 単体テストは、[ZenzaiAlignmentRequestTests]が純関数として固定して、本ファイルは実モデルを読み込んで不変条件だけを検証する
///
/// - Note: 対象モデルは[HAZKEY_ZENZAI_MODEL]で受け取る
/// - Note: 判定の本体は、下記にある
///     - [HazkeyServerConfig/alignmentSeparatorApplies]
///     - [HazkeyServerState/shouldSendFullReadingForAlignment]
final class ZenzaiAlignmentCharacterizationTests: XCTestCase {
    /// 境界調整の前後で比較する固定入力
    ///
    /// カーソルを文節境界へ動かしたときに全文評価と接頭辞評価の差を観測する
    private struct Case {
        /// カーソルより前の読み
        let prefix: String
        /// カーソルより後ろの読み
        let suffix: String
        /// 全文の読み
        ///
        /// [prefix]と[suffix]を連結したもの
        var reading: String { prefix + suffix }
    }

    /// 比較に使用する9件の固定入力
    ///
    /// 先頭7件は自然な文節境界での変化を観測する
    /// 残り2件は語中の境界での振る舞いを観測する
    private let cases: [Case] = [
        .init(prefix: "きょうは", suffix: "いいてんき"),
        .init(prefix: "ここでは", suffix: "きものをぬぐ"),
        .init(prefix: "ここで", suffix: "はきものをぬぐ"),
        .init(prefix: "にわには", suffix: "にわとりがいる"),
        .init(prefix: "かれは", suffix: "はしをわたった"),
        .init(prefix: "わたしは", suffix: "がっこうへいく"),
        .init(prefix: "すもももももも", suffix: "もものうち"),
        .init(prefix: "にほ", suffix: "んご"),
        .init(prefix: "きょうはいいて", suffix: "んき"),
    ]

    // MARK: - 共有ヘルパー

    /// 要求を変換処理へ通して応答を返す
    ///
    /// - Parameters:
    ///   - request: 送る要求エンベロープ
    ///   - state: 処理を受け持つ接続状態
    ///   - file: 失敗報告に使用する呼び出し元ファイル
    ///   - line: 失敗報告に使用する呼び出し元行
    /// - Returns: 応答エンベロープ
    /// - Throws: 要求直列化失敗や応答解析失敗
    private func rpc(
        _ request: Hazkey_RequestEnvelope,
        to state: HazkeyServerState,
        file: StaticString = #filePath,
        line: UInt = #line
    ) throws -> Hazkey_ResponseEnvelope {
        let requestData = try request.serializedData()
        let responseData = ProtocolHandler(state: state).processProto(data: requestData)
        do {
            return try Hazkey_ResponseEnvelope(serializedBytes: responseData)
        } catch {
            XCTFail("Failed to parse response: \(error)", file: file, line: line)
            throw error
        }
    }

    /// 読みを1文字ずつ入力して非サジェストの候補取得まで進める
    ///
    /// 組成の作り直しから始めるため呼び出し前の組成内容に依存しない
    ///
    /// - Parameters:
    ///   - reading: 入力する全文の読み
    ///   - state: 処理を受け持つ接続状態
    ///   - file: 失敗報告に使用する呼び出し元ファイル
    ///   - line: 失敗報告に使用する呼び出し元行
    /// - Throws: [rpc]が投げるエラー
    private func inputViaRPC(
        _ reading: String,
        to state: HazkeyServerState,
        file: StaticString = #filePath,
        line: UInt = #line
    ) throws {
        var fresh = Hazkey_RequestEnvelope()
        fresh.newComposingText = Hazkey_Commands_NewComposingText()
        let newResp = try rpc(fresh, to: state, file: file, line: line)
        XCTAssertEqual(newResp.status, .success, "newComposingText", file: file, line: line)
        for character in reading {
            var req = Hazkey_RequestEnvelope()
            req.inputChar = Hazkey_Commands_InputChar.with { $0.text = String(character) }
            let resp = try rpc(req, to: state, file: file, line: line)
            XCTAssertEqual(resp.status, .success, "inputChar \(character)", file: file, line: line)
        }
        var get = Hazkey_RequestEnvelope()
        get.getCandidates = Hazkey_Commands_GetCandidates.with { $0.isSuggest = false }
        let getResp = try rpc(get, to: state, file: file, line: line)
        XCTAssertEqual(getResp.status, .success, "getCandidates(is_suggest:false)", file: file, line: line)
    }

    /// 文節境界の調整要求を送る
    ///
    /// - Parameters:
    ///   - offset: 境界の移動量
    ///   - state: 処理を受け持つ接続状態
    ///   - file: 失敗報告に使用する呼び出し元ファイル
    ///   - line: 失敗報告に使用する呼び出し元行
    /// - Throws: [rpc]が投げるエラー
    private func adjustViaRPC(
        offset: Int,
        to state: HazkeyServerState,
        file: StaticString = #filePath,
        line: UInt = #line
    ) throws {
        var req = Hazkey_RequestEnvelope()
        req.adjustClauseBoundary = Hazkey_Commands_AdjustClauseBoundary.with { $0.offset = Int32(offset) }
        let resp = try rpc(req, to: state, file: file, line: line)
        XCTAssertEqual(resp.status, .success, "adjustClauseBoundary(\(offset))", file: file, line: line)
    }

    /// 同じ接頭辞組成に対する新規セッションの変換結果を求める
    ///
    /// - Parameters:
    ///   - prefix: 要求用の接頭辞組成テキスト
    ///   - state: 処理を受け持つ接続状態
    ///   - file: 失敗報告に使用する呼び出し元ファイル
    ///   - line: 失敗報告に使用する呼び出し元行
    /// - Returns: 新規セッションでの変換候補の表記一覧
    /// - Throws: 変換要求が失敗した場合のエラー
    private func fresh(
        _ prefix: ComposingText,
        in state: HazkeyServerState,
        file: StaticString = #filePath,
        line: UInt = #line
    ) throws -> [String] {
        var options = state.baseConvertRequestOptions
        options.N_best = Int(state.serverConfig.currentProfile.numCandidatesPerPage)
        options.requireJapanesePrediction = .disabled
        options.zenzaiMode = state.serverConfig.genZenzaiMode(
            leftContext: state.zenzaiLeftContext,
            rightContext: state.zenzaiRightContext,
            requestRichCandidates: HazkeyServerConfig.requestRichCandidates(
                for: state.serverConfig.currentProfile, isSuggestion: false))
        let session = state.converter.createSession()
        defer { state.converter.removeSession(session) }
        do {
            return try state.converter.withSession(session) {
                state.converter.requestCandidates(prefix, options: options).mainResults.map(\.text)
            }
        } catch {
            XCTFail("fresh requestCandidates failed: \(error)", file: file, line: line)
            throw error
        }
    }

    /// 現在の候補リストから変換エンジン由来の表記だけを抜き出す
    ///
    /// - Parameter state: 処理を受け持つ接続状態
    /// - Returns: 変換エンジン由来の候補の表記一覧
    private func converterTexts(in state: HazkeyServerState) -> [String] {
        (state.currentCandidateList ?? []).compactMap {
            if case .fromConverter(let candidate) = $0 { return candidate.text }
            return nil
        }
    }

    /// 一時ディレクトリ上に隔離した接続状態を作成して渡す
    ///
    /// 学習や設定や辞書の保存先が本番環境へ漏れないようにする
    ///
    /// - Parameters:
    ///   - modelURL: 実体へ解決済みの検証対象モデル
    ///   - useInputHistory: 学習を使用する場合はtrue
    ///   - body: 隔離した接続状態で実行する処理
    ///   - file: 失敗報告に使用する呼び出し元ファイル
    ///   - line: 失敗報告に使用する呼び出し元行
    /// - Throws: 一時領域の作成失敗や[body]が投げるエラー
    private func withIsolatedState(
        modelURL: URL,
        useInputHistory: Bool,
        _ body: (HazkeyServerState, URL) throws -> Void,
        file: StaticString = #filePath,
        line: UInt = #line
    ) throws {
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
        for (variable, value) in environment {
            XCTAssertEqual(setenv(variable, value, 1), 0, file: file, line: line)
        }
        let state = HazkeyServerState()
        defer { state.close() }
        state.serverConfig.currentProfile.zenzaiEnable = true
        state.serverConfig.currentProfile.zenzaiBackendDeviceName = "CPU"
        state.serverConfig.currentProfile.useInputHistory = useInputHistory
        state.serverConfig.currentProfile.useUserDictionary = false
        state.serverConfig.currentProfile.useRichCandidates = false
        state.serverConfig.currentProfile.useTypoCorrection = false
        state.serverConfig.currentProfile.specialConversionMode = .init()
        state.serverConfig.currentProfile.useZenzaiCustomWeight = true
        state.serverConfig.currentProfile.zenzaiWeightPath = modelURL.path
        state.serverConfig.reloadZenzaiModel()
        XCTAssertTrue(state.serverConfig.zenzaiAvailable, "zenzai must be available", file: file, line: line)
        state.baseConvertRequestOptions = state.serverConfig.genBaseConvertRequestOptions()
        try body(state, root)
    }

    /// 区切り無効のとき、同一セッションと新規セッションの結果が一致することを検証する
    ///
    /// 文節境界の調整後に作られる候補は、区切り無効なら接頭辞だけを変換した結果と同じでなければならない
    ///
    /// - Throws: 環境変数未設定や隔離状態の作成失敗やRPC失敗
    /// - Note: [HAZKEY_ALIGNMENT_CHARACTERIZATION]が[1]でない場合は、スキップする
    func testOptInAlignmentCharacterization() throws {
        try XCTSkipUnless(
            ProcessInfo.processInfo.environment["HAZKEY_ALIGNMENT_CHARACTERIZATION"] == "1",
            "Set HAZKEY_ALIGNMENT_CHARACTERIZATION=1 to run the real-model characterization.")
        let modelPath = try XCTUnwrap(ProcessInfo.processInfo.environment["HAZKEY_ZENZAI_MODEL"])
        let modelURL = URL(fileURLWithPath: modelPath).resolvingSymlinksInPath()
        XCTAssertTrue(FileManager.default.fileExists(atPath: modelURL.path))

        try withIsolatedState(modelURL: modelURL, useInputHistory: false) { state, _ in
            state.serverConfig.currentProfile.zenzaiAlignmentSeparator = false
            for item in cases {
                try inputViaRPC(item.reading, to: state)
                try adjustViaRPC(offset: -item.suffix.count, to: state)
                let actual = converterTexts(in: state)
                let prefix = state.candidateRequestText(is_suggest: false)
                let expected = try fresh(prefix, in: state)
                XCTAssertEqual(
                    actual, expected,
                    "separator OFF must match a fresh prefix conversion for \(item.reading)")
            }
        }
    }

    /// 不正な重みでの読込失敗時に同一セッションと新規セッションが一致することを検証する
    ///
    /// - Throws: 環境変数未設定や隔離状態の作成失敗やRPC失敗
    /// - Note: [HAZKEY_ALIGNMENT_CHARACTERIZATION]が[1]でない場合は、スキップする
    func testOptInAlignmentModelLoadFailureParity() throws {
        try XCTSkipUnless(
            ProcessInfo.processInfo.environment["HAZKEY_ALIGNMENT_CHARACTERIZATION"] == "1",
            "Set HAZKEY_ALIGNMENT_CHARACTERIZATION=1 to run the real-model characterization.")
        let modelPath = try XCTUnwrap(ProcessInfo.processInfo.environment["HAZKEY_ZENZAI_MODEL"])
        let modelURL = URL(fileURLWithPath: modelPath).resolvingSymlinksInPath()
        XCTAssertTrue(FileManager.default.fileExists(atPath: modelURL.path))

        try withIsolatedState(modelURL: modelURL, useInputHistory: false) { state, root in
            state.serverConfig.currentProfile.zenzaiAlignmentSeparator = true
            let item = cases[0]
            try inputViaRPC(item.reading, to: state)
            try adjustViaRPC(offset: -item.suffix.count, to: state)
            XCTAssertFalse(converterTexts(in: state).isEmpty)

            let originalModelPath = state.serverConfig.zenzaiModelPath
            let invalid = root.appendingPathComponent("invalid-zenz-v3.2-small.gguf")
            try Data("not a GGUF model".utf8).write(to: invalid)
            state.serverConfig.zenzaiModelPath = invalid
            defer { state.serverConfig.zenzaiModelPath = originalModelPath }

            XCTAssertTrue(
                HazkeyServerConfig.alignmentSeparatorApplies(
                    profile: state.serverConfig.currentProfile, modelURL: invalid),
                "the invalid fixture must still enable the alignment separator")

            let prefix = state.candidateRequestText(is_suggest: false)
            let expected = try fresh(prefix, in: state)
            try adjustViaRPC(offset: 0, to: state)
            XCTAssertEqual(
                converterTexts(in: state), expected,
                "model-load failure must keep the same-session parity")

            let invalidMarker = "load \(invalid.absoluteString)"
            let status = state.converter.zenzStatus
            XCTAssertNotEqual(status, invalidMarker)
            XCTAssertTrue(status.hasPrefix(invalidMarker), "the invalid model load must be attempted")
        }
    }
}
