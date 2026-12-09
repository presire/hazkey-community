import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftProtobuf
import XCTest

@testable import hazkey_server

/// サーバ全体で共有する学習dirtyフラグの回帰防止テスト
///
/// 学習メモリは全ての接続で共有するため、"learningDataNeedsCommit"は学習更新を生じた確定時にのみ設定し、
/// "saveLearningData()"によってのみ解除しなければならない
///
/// ユーザ辞書または絵文字の確定では学習更新は生じない
/// そこで共有フラグを解除すると、別の接続で保留中の永続化が無言で失われる恐れがある
final class LearningCommitFlagTests: HazkeyTestCase {

    /// ユーザ辞書メタデータを持たないconverter候補
    /// 確定すると、converterの学習ストアに反映される
    private func learnableCandidate(text: String, ruby: String) -> Candidate {
        Candidate(
            text: text,
            value: 0,
            composingCount: .inputCount(1),
            lastMid: MIDData.一般.mid,
            data: [
                .init(
                    word: text, ruby: ruby, cid: CIDData.固有名詞.cid, mid: MIDData.一般.mid,
                    value: 0)
            ]
        )
    }

    /// "prefixComplete"が消費できる入力要素を接続に1つ与える
    private func composeOneCharacter(_ state: HazkeyServerState) {
        state.composingText.value.insertAtCursorPosition("あ", inputStyle: .direct)
    }

    private func saveLearningDataRequest() -> Hazkey_RequestEnvelope {
        .with { $0.saveLearningData = Hazkey_Commands_SaveLearningData() }
    }

    /// 永続化に失敗したコミットは成功として扱わない
    /// dirtyフラグを維持したままFAILEDを返し、保存先が復旧した後の次のトリガーで同じ学習が永続化される
    func testFailedLearningCommitKeepsDirtyFlagAndReportsFailure() throws {
        let shared = HazkeySharedResources()
        let first = HazkeyServerState(shared: shared)
        let second = HazkeyServerState(shared: shared)
        defer {
            first.close()
            second.close()
        }

        composeOneCharacter(first)
        first.currentCandidateList = [.fromConverter(learnableCandidate(text: "亜", ruby: "ア"))]
        XCTAssertEqual(first.completePrefix(candidateIndex: 0).status, .success)
        XCTAssertTrue(shared.learningDataNeedsCommit)

        // 保存先を同名の通常ファイルに置き換えて書き込みをENOTDIRで失敗させる
        // chmodは、CIコンテナのrootが迂回できるため使わない
        let memoryDirectory = shared.serverConfig.memoryDirectory()
        try FileManager.default.removeItem(at: memoryDirectory)
        XCTAssertTrue(FileManager.default.createFile(atPath: memoryDirectory.path, contents: Data()))

        let failure = try ServerRPC.send(saveLearningDataRequest(), to: first)
        XCTAssertEqual(failure.status, .failed)
        XCTAssertFalse(failure.errorMessage.isEmpty)
        XCTAssertTrue(shared.learningDataNeedsCommit)

        try FileManager.default.removeItem(at: memoryDirectory)
        try FileManager.default.createDirectory(at: memoryDirectory, withIntermediateDirectories: true)

        let recovered = try ServerRPC.send(saveLearningDataRequest(), to: second)
        XCTAssertEqual(recovered.status, .success)
        XCTAssertFalse(shared.learningDataNeedsCommit)
        let keys = try shared.converter.persistedLearningMemoryKeys(exactReadings: ["ア"])
        XCTAssertTrue(keys.contains { $0.reading == "ア" && $0.word == "亜" })
    }

    /// 学習更新を生じない確定では、共有のdirtyフラグを解除しない
    ///
    /// 解除すると別の接続で保留中の永続化が無言で失われる
    /// 回帰防止: 以前はユーザ辞書と絵文字の確定で解除されていた
    func testNonLearningCommitDoesNotClearPendingLearningPersistence() {
        let scenarios: [(label: String, candidate: DisplayedCandidate)] = [
            ("ユーザ辞書", .fromUserDict(word: "テスト", composingCount: .inputCount(1))),
            ("絵文字", .fromEmoji(word: "😀", composingCount: .inputCount(1))),
        ]
        for scenario in scenarios {
            let state = HazkeyServerState()
            defer { state.close() }
            state.learningDataNeedsCommit = false

            composeOneCharacter(state)
            state.currentCandidateList = [.fromConverter(learnableCandidate(text: "亜", ruby: "ア"))]
            XCTAssertEqual(state.completePrefix(candidateIndex: 0).status, .success, scenario.label)
            XCTAssertTrue(state.learningDataNeedsCommit, scenario.label)

            composeOneCharacter(state)
            state.currentCandidateList = [scenario.candidate]
            XCTAssertEqual(state.completePrefix(candidateIndex: 0).status, .success, scenario.label)
            XCTAssertTrue(state.learningDataNeedsCommit, scenario.label)

            XCTAssertEqual(state.saveLearningData().status, .success, scenario.label)
            XCTAssertFalse(state.learningDataNeedsCommit, scenario.label)
        }
    }
}
