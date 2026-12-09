import Foundation
import Glibc
import XCTest

@testable import hazkey_server

final class ZenzaiReloadWarmupTests: XCTestCase {
    func testReloadZenzaiModelWithoutAvailableModelPreservesRequestingState() throws {
        let state = HazkeyServerState()
        state.serverConfig.ggmlBackendDevices = []
        state.shared.learningDataNeedsCommit = true
        XCTAssertEqual(state.inputChar(inputString: "a").status, .success)
        state.currentCandidateList = [.fromUserDict(word: "sentinel", composingCount: .inputCount(1))]
        let composingBefore = state.getComposingString(charType: .hiragana, currentPreedit: "").text

        let response = try reloadZenzaiModel(using: state)

        XCTAssertEqual(response.status, .success)
        XCTAssertEqual(
            state.getComposingString(charType: .hiragana, currentPreedit: "").text,
            composingBefore)
        XCTAssertTrue(state.shared.learningDataNeedsCommit)
        guard case .fromUserDict(let word, _)? = state.currentCandidateList?.first else {
            XCTFail("Expected candidate state to remain")
            return
        }
        XCTAssertEqual(word, "sentinel")
    }

    func testReloadZenzaiModelWhenDisabledDoesNotForceInference() throws {
        let state = HazkeyServerState()
        state.serverConfig.currentProfile.zenzaiEnable = false
        let statusBefore = state.converter.zenzStatus

        let response = try reloadZenzaiModel(using: state)

        XCTAssertEqual(response.status, .success)
        XCTAssertEqual(state.converter.zenzStatus, statusBefore)
    }

    func testReloadZenzaiModelReportsFailureWhenInvalidWeightCannotLoad() throws {
        let state = HazkeyServerState()
        try XCTSkipUnless(
            !state.serverConfig.ggmlBackendDevices.isEmpty,
            "A Zenzai backend is required to exercise model loading")
        let invalidWeight = FileManager.default.temporaryDirectory.appendingPathComponent(
            "hazkey-invalid-zenzai-\(UUID().uuidString).gguf")
        try Data("not a GGUF model".utf8).write(to: invalidWeight)
        defer { try? FileManager.default.removeItem(at: invalidWeight) }
        state.serverConfig.currentProfile.zenzaiEnable = true
        state.serverConfig.currentProfile.useZenzaiCustomWeight = true
        state.serverConfig.currentProfile.zenzaiWeightPath = invalidWeight.path
        state.shared.learningDataNeedsCommit = true
        XCTAssertEqual(state.inputChar(inputString: "a").status, .success)
        state.currentCandidateList = [.fromUserDict(word: "sentinel", composingCount: .inputCount(1))]
        let composingBefore = state.getComposingString(charType: .hiragana, currentPreedit: "").text

        let response = try reloadZenzaiModel(using: state)

        XCTAssertEqual(response.status, .failed)
        XCTAssertTrue(response.errorMessage.hasPrefix("Zenzai model warmup failed:"))
        XCTAssertTrue(state.shared.learningDataNeedsCommit)
        XCTAssertEqual(
            state.getComposingString(charType: .hiragana, currentPreedit: "").text,
            composingBefore)
        guard case .fromUserDict(let word, _)? = state.currentCandidateList?.first else {
            XCTFail("Expected candidate state to remain")
            return
        }
        XCTAssertEqual(word, "sentinel")
    }

    private func reloadZenzaiModel(using state: HazkeyServerState) throws -> Hazkey_ResponseEnvelope {
        try ServerRPC.send(
            .with { $0.reloadZenzaiModel = Hazkey_Config_ReloadZenzaiModel() }, to: state)
    }
}
