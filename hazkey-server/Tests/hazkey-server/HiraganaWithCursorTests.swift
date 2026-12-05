import XCTest

@testable import hazkey_server

/// "HazkeyServerState.getHiraganaWithCursor()"は構造APIであり、表示設定 (auxTextMode) に従属してはならない
/// フロントエンドはpreeditのキャレット位置をこの3分割から算出するため、設定によって空が返るとキャレットが消える
///
/// AUXの表示・非表示の判断は、フロントエンド側 (hazkey-frontend-common/composing_cursor_view.h - hazkey::frontend::shouldShowAuxText) が行う
final class HiraganaWithCursorTests: XCTestCase {
    private func makeState(
        auxTextMode: Hazkey_Config_Profile.AuxTextMode
    ) -> HazkeyServerState {
        let state = HazkeyServerState()
        // Zenzaiモデル不在の環境でも通るようにする (変換は行わない経路だが、他テストと同じ前提に揃えておく)
        state.serverConfig.currentProfile.zenzaiEnable = false
        state.serverConfig.currentProfile.auxTextMode = auxTextMode
        return state
    }

    private func split(
        _ state: HazkeyServerState
    ) -> (before: String, onCursor: String, after: String) {
        let response = state.getHiraganaWithCursor()
        XCTAssertEqual(response.status, .success)
        let parts = response.textWithCursor
        return (parts.beforeCursosr, parts.onCursor, parts.afterCursor)
    }

    private func inputHiragana(_ state: HazkeyServerState, _ romaji: String) {
        for character in romaji {
            XCTAssertEqual(
                state.inputChar(inputString: String(character)).status, .success)
        }
    }

    /// 3分割は表示設定に依らず、カーソル位置だけで決まる
    ///
    /// 中間では実際の分割、末尾ではbeforeCursosrに全文を返す
    func testSplitIsIndependentOfAuxTextMode() {
        var rows: [(mode: Hazkey_Config_Profile.AuxTextMode, romaji: String, offset: Int, expected: (String, String, String))] = [
            (.auxTextDisabled, "aiu", -1, ("あい", "う", "")),
            (.auxTextShowWhenCursorNotAtEnd, "aiu", 0, ("あいう", "", "")),
        ]
        for mode: Hazkey_Config_Profile.AuxTextMode in [
            .unspecified, .auxTextDisabled, .auxTextShowAlways, .auxTextShowWhenCursorNotAtEnd,
        ] {
            rows.append((mode, "aiue", -3, ("あ", "い", "うえ")))
        }
        for row in rows {
            let state = makeState(auxTextMode: row.mode)
            inputHiragana(state, row.romaji)
            if row.offset != 0 {
                XCTAssertEqual(state.moveCursor(offset: row.offset).status, .success, "mode=\(row.mode)")
            }
            let parts = split(state)
            XCTAssertEqual(parts.before, row.expected.0, "mode=\(row.mode)")
            XCTAssertEqual(parts.onCursor, row.expected.1, "mode=\(row.mode)")
            XCTAssertEqual(parts.after, row.expected.2, "mode=\(row.mode)")
        }
    }

    /// 空のcompositionでは、3フィールドとも空であること
    func testEmptyCompositionReturnsAllEmpty() {
        let state = makeState(auxTextMode: .auxTextShowAlways)

        let parts = split(state)
        XCTAssertEqual(parts.before, "")
        XCTAssertEqual(parts.onCursor, "")
        XCTAssertEqual(parts.after, "")
    }

    /// カーソルが中間にあるときの3分割
    /// どのauxTextModeでも同じ結果になること
    func testMiddleCursorSplitIsIndependentOfAuxTextMode() {
        let modes: [Hazkey_Config_Profile.AuxTextMode] = [
            .unspecified,
            .auxTextDisabled,
            .auxTextShowAlways,
            .auxTextShowWhenCursorNotAtEnd,
        ]
        for mode in modes {
            let state = makeState(auxTextMode: mode)
            inputHiragana(state, "aiue")
            XCTAssertEqual(state.moveCursor(offset: -3).status, .success)

            let parts = split(state)
            XCTAssertEqual(parts.before, "あ", "mode=\(mode)")
            XCTAssertEqual(parts.onCursor, "い", "mode=\(mode)")
            XCTAssertEqual(parts.after, "うえ", "mode=\(mode)")
        }
    }

    /// 先頭 (cursorPos == 0) では、beforeCursosrが空で、onCursorが先頭文字
    /// moveCursorはサーバ側でクランプされるため、範囲外へは出ない
    func testCursorAtHeadClampsAndSplits() {
        let state = makeState(auxTextMode: .auxTextShowWhenCursorNotAtEnd)
        inputHiragana(state, "aiu")
        XCTAssertEqual(state.moveCursor(offset: -1024).status, .success)

        let parts = split(state)
        XCTAssertEqual(parts.before, "")
        XCTAssertEqual(parts.onCursor, "あ")
        XCTAssertEqual(parts.after, "いう")
    }
}
