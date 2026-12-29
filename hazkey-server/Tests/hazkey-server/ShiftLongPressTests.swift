import XCTest

@testable import hazkey_server

/// [Shift]キーの長押し (500[ms]以上) ではサブ入力 (Direct Input) モードを切り替えず、
/// 短い[Shift]キータップでは従来どおり切り替えることを検証する
final class ShiftLongPressTests: XCTestCase {
    private func currentInputMode(of state: HazkeyServerState) -> Hazkey_Commands_CurrentInputModeInfo.InputMode {
        state.getCurrentInputMode().currentInputModeInfo.inputMode
    }

    func testShortShiftTapTogglesSubInputMode() {
        let state = HazkeyServerState()
        XCTAssertEqual(currentInputMode(of: state), .normal)

        // 1回目のタップ: normal -> direct
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .press).status, .success)
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .release).status, .success)
        XCTAssertTrue(state.isSubInputMode)
        XCTAssertEqual(currentInputMode(of: state), .direct)

        // 2回目のタップ: direct -> normal
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .press).status, .success)
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .release).status, .success)
        XCTAssertFalse(state.isSubInputMode)
        XCTAssertEqual(currentInputMode(of: state), .normal)
    }

    /// [Shift]の単独押下と[全角の直接入力]の切替で、3つの入力モードからの遷移先が決まる
    func testInputModeTransitions() {
        let rows: [(
            from: Hazkey_Commands_CurrentInputModeInfo.InputMode,
            afterShiftTap: Hazkey_Commands_CurrentInputModeInfo.InputMode,
            afterFullwidthToggle: Hazkey_Commands_CurrentInputModeInfo.InputMode
        )] = [
            (.normal, .direct, .fullwidthDirect),
            (.direct, .normal, .fullwidthDirect),
            (.fullwidthDirect, .normal, .normal),
        ]
        for row in rows {
            let tapped = HazkeyServerState()
            tapped.inputMode = row.from
            XCTAssertEqual(tapped.processModifierEvent(modifier: .shift, event: .press).status, .success)
            XCTAssertEqual(tapped.processModifierEvent(modifier: .shift, event: .release).status, .success)
            XCTAssertEqual(currentInputMode(of: tapped), row.afterShiftTap, "\(row.from)")

            // [Shift] + [無変換]では[Shift]の押下が先に届き、切替後の解放は単独押下とみなさない
            let toggled = HazkeyServerState()
            toggled.inputMode = row.from
            XCTAssertEqual(toggled.processModifierEvent(modifier: .shift, event: .press).status, .success)
            let response = toggled.toggleFullwidthDirect()
            XCTAssertEqual(response.status, .success)
            XCTAssertEqual(response.currentInputModeInfo.inputMode, row.afterFullwidthToggle, "\(row.from)")
            XCTAssertEqual(toggled.processModifierEvent(modifier: .shift, event: .release).status, .success)
            XCTAssertEqual(currentInputMode(of: toggled), row.afterFullwidthToggle, "\(row.from)")
        }
    }

    /// 長押し・文字キー併用ではサブ入力を切り替えない
    func testNonTapShiftDoesNotToggleSubInputMode() {
        let scenarios: [(name: String, release: (HazkeyServerState) -> Void)] = [
            ("長押し", { state in
                // 押下時刻を過去に設定し、600[ms]の長押しを再現する
                state.shiftPressedAt = ContinuousClock.now - .milliseconds(600)
                XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .release).status, .success)
            }),
            ("文字キー併用", { state in
                XCTAssertEqual(state.inputChar(inputString: "a").status, .success)
                XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .release).status, .success)
            }),
        ]
        for scenario in scenarios {
            let state = HazkeyServerState()
            XCTAssertEqual(currentInputMode(of: state), .normal, scenario.name)
            XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .press).status, .success, scenario.name)
            scenario.release(state)
            XCTAssertFalse(state.isSubInputMode, scenario.name)
            XCTAssertEqual(currentInputMode(of: state), .normal, scenario.name)
        }
    }

    func testCancelEventDoesNotToggleSubInputMode() {
        let state = HazkeyServerState()
        XCTAssertEqual(currentInputMode(of: state), .normal)

        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .press).status, .success)
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .cancel).status, .success)
        XCTAssertEqual(currentInputMode(of: state), .normal)

        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .press).status, .success)
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .release).status, .success)
        XCTAssertEqual(currentInputMode(of: state), .direct)
    }
}
