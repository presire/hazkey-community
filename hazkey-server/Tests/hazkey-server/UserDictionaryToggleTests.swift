import Foundation
import XCTest

@testable import hazkey_server

/// [ユーザ辞書を使う]の切り替えを設定の適用で反映する回帰テスト
///
/// 以前は、無効にして保存してもサーバを再起動するまで、登録語が候補に出続けた
/// 設定の適用が変換エンジンに残る前の辞書を空にしなかったためである
final class UserDictionaryToggleTests: HazkeyTestCase {
    override func prepareSandbox() throws {
        // 列は読み、表記、コメント、品詞の順 (システム辞書に無い読みを使う)
        let tsv = temporaryDirectory.appendingPathComponent("config/hazkey-community/user_dictionary.tsv")
        try "ぬぽらむ\t登録語ヌポラム\ttoggle test\tnoun\n".write(
            to: tsv, atomically: true, encoding: .utf8)
    }

    /// 「nuporamu」と入力して通常の変換を要求し、候補の表記を取得する
    ///
    /// 設定の適用で組成が消えるため、毎回新しい組成を開始する
    private func candidateTexts(state: HazkeyServerState) -> [String] {
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in "nuporamu" {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        guard case .candidates(let result)? = state.getCandidates(is_suggest: false).payload else {
            XCTFail("Expected candidates response")
            return []
        }
        return result.candidates.map(\.text)
    }

    /// 無効にして設定を適用すると登録語が消え、有効に戻して適用すると再び出る
    func testReinitializeConfigurationAppliesUserDictionaryToggle() {
        let state = HazkeyServerState()
        state.serverConfig.currentProfile.zenzaiEnable = false

        XCTAssertTrue(candidateTexts(state: state).contains("登録語ヌポラム"), "登録語が出ない")

        state.serverConfig.currentProfile.useUserDictionary = false
        state.reinitializeConfiguration()
        XCTAssertFalse(
            candidateTexts(state: state).contains("登録語ヌポラム"), "無効にしても登録語が残っている")

        state.serverConfig.currentProfile.useUserDictionary = true
        state.reinitializeConfiguration()
        XCTAssertTrue(candidateTexts(state: state).contains("登録語ヌポラム"), "有効に戻しても登録語が出ない")
    }

    /// 組成を保ったまま、現在の組成で通常の変換を要求し直して候補の表記を取得する
    private func currentCandidateTexts(state: HazkeyServerState) -> [String] {
        guard case .candidates(let result)? = state.getCandidates(is_suggest: false).payload else {
            XCTFail("Expected candidates response")
            return []
        }
        return result.candidates.map(\.text)
    }

    /// 別の接続で設定を適用しても、入力中の接続の同じ組成に切り替えが反映される
    ///
    /// 設定を保存した接続以外は組成を保つため、変換エンジンが前の辞書で作った結果を再利用してはならない
    func testToggleFromAnotherConnectionAppliesToComposingConnection() {
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        shared.serverConfig.currentProfile.zenzaiEnable = false
        let composing = HazkeyServerState(shared: shared)
        let settings = HazkeyServerState(shared: shared)
        defer {
            composing.close()
            settings.close()
        }

        XCTAssertTrue(candidateTexts(state: composing).contains("登録語ヌポラム"), "登録語が出ない")

        shared.serverConfig.currentProfile.useUserDictionary = false
        settings.reinitializeConfiguration()
        XCTAssertFalse(
            currentCandidateTexts(state: composing).contains("登録語ヌポラム"), "無効にしても入力中の接続に登録語が残っている")

        shared.serverConfig.currentProfile.useUserDictionary = true
        settings.reinitializeConfiguration()
        XCTAssertTrue(
            currentCandidateTexts(state: composing).contains("登録語ヌポラム"), "有効に戻しても入力中の接続に登録語が出ない")
    }
}
