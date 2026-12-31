import XCTest

@testable import hazkey_server

final class DefaultProfileTests: XCTestCase {
    func testDefaultProfileResponseContainsFreshFactoryProfile() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()

        // 実行: ファクトリがリセットプレビュー用の応答を生成する
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: 未永続化のサーバ既定値をCurrentConfigで返す
        XCTAssertEqual(response.status, .success)
        XCTAssertTrue(response.errorMessage.isEmpty)
        XCTAssertEqual(response.currentConfig.profiles.count, 1)
        XCTAssertEqual(profile.profileName, "Default")
        XCTAssertEqual(profile.autoConvertMode, .autoConvertForMultipleChars)
        XCTAssertEqual(profile.autoConvertMinChars, 3)
        XCTAssertEqual(profile.auxTextMode, .auxTextShowAlways)
        XCTAssertEqual(profile.suggestionListMode, .suggestionListShowPredictiveResults)
        XCTAssertEqual(profile.numSuggestions, 10)
        XCTAssertEqual(profile.numCandidatesPerPage, 10)
        XCTAssertEqual(profile.zenzaiInferLimit, 8)
        XCTAssertEqual(profile.autoConvertHotkey, "Control+Shift+L")
        XCTAssertEqual(profile.acceptPredictionHotkey, "F5")
        XCTAssertEqual(profile.unpinCandidateHotkey, "Shift+F5")
        XCTAssertEqual(profile.zenzaiToggleHotkey, "Control+Alt+Z")
        XCTAssertEqual(profile.undoCommitHotkey, "Control+Alt+U")
        XCTAssertEqual(profile.fullwidthDirectHotkey, "Shift+Muhenkan")
    }

    /// 既定プロファイルの機能トグルと入力設定が既定値のままであることを検証する
    ///
    /// 各機能は明示的な既定値を持ち、未設定と区別できることを確かめる
    func testDefaultProfileFeatureDefaults() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: 既定で無効な機能は明示的に保存された false を持つ
        let disabledFlags: [(name: String, has: Bool, value: Bool)] = [
            ("useAddressDictionary", profile.hasUseAddressDictionary, profile.useAddressDictionary),
            ("useEngineeringDictionary", profile.hasUseEngineeringDictionary, profile.useEngineeringDictionary),
            ("useTypoCorrection", profile.hasUseTypoCorrection, profile.useTypoCorrection),
            ("zenzaiRightContext", profile.hasZenzaiRightContext, profile.zenzaiRightContext),
            ("zenzaiAlignmentSeparator", profile.hasZenzaiAlignmentSeparator, profile.zenzaiAlignmentSeparator),
            ("zenzaiCpuTiledMatmul", profile.hasZenzaiCpuTiledMatmul, profile.zenzaiCpuTiledMatmul),
            ("zenzaiGpuKeepalive", profile.hasZenzaiGpuKeepalive, profile.zenzaiGpuKeepalive),
            ("usePostalCodeConversion", profile.hasUsePostalCodeConversion, profile.usePostalCodeConversion),
            ("specialConversionMode.symbol", profile.specialConversionMode.hasSymbol, profile.specialConversionMode.symbol),
        ]
        for flag in disabledFlags {
            XCTAssertTrue(flag.has, flag.name)
            XCTAssertFalse(flag.value, flag.name)
        }

        // 期待: 実効値も既定で無効になる
        XCTAssertFalse(profile.useTypoCorrectionEffective)
        XCTAssertFalse(profile.zenzaiRightContextEffective)
        XCTAssertFalse(profile.zenzaiAlignmentSeparatorEffective)
        XCTAssertFalse(profile.zenzaiCpuTiledMatmulEffective)
        XCTAssertFalse(profile.zenzaiGpuKeepaliveEffective)
        XCTAssertFalse(profile.usePostalCodeConversionEffective)
        XCTAssertFalse(profile.symbolConversionEffective)

        // 期待: スリープ防止の間隔は既定で3秒になる
        XCTAssertTrue(profile.hasZenzaiGpuKeepaliveSeconds)
        XCTAssertEqual(profile.zenzaiGpuKeepaliveSeconds, 3)
        XCTAssertEqual(profile.zenzaiGpuKeepaliveSecondsEffective, 3)

        // 期待: Nagamochiの訂正履歴とユーザ辞書の語の使用は既定で有効になる
        XCTAssertTrue(profile.hasNagamochiCorrectionHistory)
        XCTAssertTrue(profile.nagamochiCorrectionHistory)
        XCTAssertTrue(profile.hasNagamochiUserDictionaryHistory)
        XCTAssertTrue(profile.nagamochiUserDictionaryHistory)

        // 期待: ローマ字の名前の変換は既定で有効になる
        XCTAssertTrue(profile.hasUseRomanNameConversion)
        XCTAssertTrue(profile.useRomanNameConversion)

        // 期待: 候補選択の数字キーは選択のみで、確定しない
        XCTAssertTrue(profile.hasCandidateDigitKeyAction)
        XCTAssertEqual(profile.candidateDigitKeyAction, .candidateDigitMoveCursor)
        // 期待: かな入力では、候補の選択中も数字段でかなを入力する
        XCTAssertTrue(profile.hasKanaDigitRowInput && profile.kanaDigitRowInput)

        // 期待: テンキーは既定で半角文字を組成へ入力する
        XCTAssertTrue(profile.hasKeypadInputMode)
        XCTAssertEqual(profile.keypadInputMode, .keypadInputHalfwidth)
        XCTAssertEqual(profile.keypadInputModeEffective, .keypadInputHalfwidth)
    }
}
