import Foundation
import Glibc
import XCTest

@testable import hazkey_server

final class ConfigRevisionTests: HazkeyTestCase {
    func testSaveConfigBumpsRevisionButGetConfigDoesNot() throws {
        // 前提: 新たに読み込んだサーバ設定
        let config = HazkeyServerConfig()
        XCTAssertEqual(config.configRevision, 0)

        // 操作: 設定を2回適用する
        let profile = HazkeyServerConfig.genDefaultConfig()
        try config.saveConfig([profile])
        XCTAssertEqual(config.configRevision, 1)

        // 期待: 読み取りではリビジョンは増加せず、次の適用で増加する
        _ = config.getCurrentConfig()
        XCTAssertEqual(config.configRevision, 1)

        try config.saveConfig([profile])
        XCTAssertEqual(config.configRevision, 2)
    }

    func testResponseCarriesConfigRevision() throws {
        // 前提: サーバ状態とディスパッチャ
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        let state = HazkeyServerState(shared: shared)
        let handler = ProtocolHandler(state: state)
        var request = Hazkey_RequestEnvelope()
        request.getConfig = Hazkey_Config_GetConfig()

        // 操作: 適用の前後でリクエストを処理する
        let before = try Hazkey_ResponseEnvelope(
            serializedBytes: handler.processProto(data: try request.serializedData()))
        try state.serverConfig.saveConfig([HazkeyServerConfig.genDefaultConfig()])
        let after = try Hazkey_ResponseEnvelope(
            serializedBytes: handler.processProto(data: try request.serializedData()))

        // 期待: リビジョンは通信上で送られ、増加する
        XCTAssertEqual(before.configRevision, 0)
        XCTAssertEqual(after.configRevision, 1)
    }

    /// 入力中の組成を持つ接続を用意する (ニューラル変換は無効)
    private func stateWithCandidates(typing input: String = "かな") throws -> HazkeyServerState {
        let state = HazkeyServerState(shared: HazkeySharedResources(emojiDictionaryURL: nil))
        var profiles = state.serverConfig.profiles
        profiles[0].zenzaiEnable = false
        try state.serverConfig.saveConfig(profiles, state: state)
        _ = state.createComposingTextInstanse()
        for character in input { _ = state.inputChar(inputString: String(character)) }
        XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
        XCTAssertFalse(try XCTUnwrap(state.currentCandidateList).isEmpty)
        return state
    }

    func testAutoConvertModeOnlySaveKeepsCompositionAndRejectsStaleCandidates() throws {
        // 前提: ローマ字の途中 (k) で候補を持つ接続
        let state = try stateWithCandidates(typing: "k")
        let staleText = try XCTUnwrap(state.currentCandidateList?.first).surfaceText

        // 操作: ライブ変換のトグルと同じく、auto_convert_modeだけを変えて保存する
        var profiles = state.serverConfig.profiles
        profiles[0].autoConvertMode = .autoConvertAlways
        try state.serverConfig.saveConfig(profiles, state: state)

        // 期待: 組成は残り、古い候補番号での確定は拒否される
        XCTAssertNil(state.currentCandidateList)
        XCTAssertEqual(
            state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: staleText).status,
            .failed)

        // 期待: 続く打鍵は保存前の要素と同じテーブルで解決され (k + a = か)、候補を取り直せば確定できる
        _ = state.inputChar(inputString: "a")
        XCTAssertEqual(state.getComposingString(charType: .hiragana, currentPreedit: "").text, "か")
        XCTAssertEqual(state.getCandidates(is_suggest: false).status, .success)
        let freshText = try XCTUnwrap(state.currentCandidateList?.first).surfaceText
        XCTAssertEqual(
            state.commitComposition(kind: .commitCandidate, candidateIndex: 0, committedText: freshText).status,
            .success)
    }

    func testOtherSettingSaveStillClearsComposition() throws {
        // 前提: 組成と候補を持つ接続
        let state = try stateWithCandidates()

        // 操作: auto_convert_mode以外 (1ページの候補数) も変えて保存する
        var profiles = state.serverConfig.profiles
        profiles[0].autoConvertMode = .autoConvertAlways
        profiles[0].numCandidatesPerPage = profiles[0].numCandidatesPerPage == 5 ? 6 : 5
        try state.serverConfig.saveConfig(profiles, state: state)

        // 期待: 従来どおり組成と候補が消える
        XCTAssertEqual(state.getComposingString(charType: .hiragana, currentPreedit: "").text, "")
        XCTAssertNil(state.currentCandidateList)

        // 期待: 同一内容の保存でも従来どおり組成が消える
        _ = state.inputChar(inputString: "あ")
        try state.serverConfig.saveConfig(state.serverConfig.profiles, state: state)
        XCTAssertEqual(state.getComposingString(charType: .hiragana, currentPreedit: "").text, "")
    }

    func testEmptyCandidatesReportZeroPageSize() {
        // 前提: 組成が空の接続
        let state = HazkeyServerState(shared: HazkeySharedResources(emojiDictionaryURL: nil))

        // 期待: 候補が0件ならページサイズも0
        let response = state.getCandidates(is_suggest: true)
        XCTAssertEqual(response.status, .success)
        XCTAssertTrue(response.candidates.candidates.isEmpty)
        XCTAssertEqual(response.candidates.pageSize, 0)
    }
}
