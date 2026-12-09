import Foundation
import Glibc
import XCTest

@testable import hazkey_server

final class ZenzaiToggleTests: HazkeyTestCase {

    func testToggleZenzaiPersistsActiveProfileAndChangesGeneratedMode() throws {
        // 前提: Zenzaiが有効で、利用可能なモデルを持つアクティブプロファイル
        let config = HazkeyServerConfig()
        config.zenzaiAvailable = true
        config.zenzaiModelPath = temporaryDirectory?.appendingPathComponent("model.gguf")
        XCTAssertTrue(config.currentProfile.zenzaiEnable)
        if case .off = config.genZenzaiMode(leftContext: "") {
            XCTFail("Expected Zenzai mode to start enabled")
            return
        }

        // 実行: 専用トグル操作を呼び出す
        let response = config.toggleZenzai()

        // 確認: 戻り値の状態、次に生成するモード、永続化したプロファイルが無効になる
        XCTAssertEqual(response.status, .success)
        XCTAssertFalse(response.toggleZenzaiResult.enabled)
        guard case .off = config.genZenzaiMode(leftContext: "") else {
            XCTFail("Expected the next Zenzai mode to be disabled")
            return
        }
        XCTAssertFalse(try XCTUnwrap(HazkeyServerConfig.loadConfig().first).zenzaiEnable)
    }

    func testToggleZenzaiRPCPreservesCompositionAndCandidateState() throws {
        // 前提: 入力中の組成と既存の候補リスト
        let state = HazkeyServerState()
        XCTAssertEqual(state.inputChar(inputString: "a").status, .success)
        state.currentCandidateList = [.fromUserDict(word: "sentinel", composingCount: .inputCount(1))]
        let composingBefore = state.getComposingString(charType: .hiragana, currentPreedit: "").text
        let tableBefore = state.currentTableName
        let handler = ProtocolHandler(state: state)
        let request = Hazkey_RequestEnvelope.with {
            $0.toggleZenzai = Hazkey_Commands_ToggleZenzai()
        }

        // 実行: 軽量なトグルRPCをディスパッチする
        let response = try Hazkey_ResponseEnvelope(
            serializedBytes: handler.processProto(data: try request.serializedData()))

        // 確認: Zenzaiの有効状態だけが変わり、組成と候補は有効なまま残る
        XCTAssertEqual(response.status, .success)
        XCTAssertFalse(response.toggleZenzaiResult.enabled)
        XCTAssertEqual(
            state.getComposingString(charType: .hiragana, currentPreedit: "").text,
            composingBefore)
        XCTAssertEqual(state.currentTableName, tableBefore)
        guard case .fromUserDict(let word, _)? = state.currentCandidateList?.first else {
            XCTFail("Expected the existing candidate state to remain")
            return
        }
        XCTAssertEqual(word, "sentinel")
    }
}

