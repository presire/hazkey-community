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
        XCTAssertEqual(profile.autoConvertMinChars, 2)
        XCTAssertEqual(profile.autoConvertHotkey, "Control+Shift+L")
        XCTAssertEqual(profile.acceptPredictionHotkey, "F5")
        XCTAssertEqual(profile.zenzaiToggleHotkey, "Control+Alt+Z")
        XCTAssertEqual(profile.undoCommitHotkey, "Control+Alt+U")
    }

    func testDefaultProfileDisablesAddressDictionary() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()

        // 実行: ファクトリがリセットプレビュー用の応答を生成する
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: 住所辞書は既定で明示的に無効化されている
        XCTAssertTrue(profile.hasUseAddressDictionary)
        XCTAssertEqual(profile.useAddressDictionary, false)
    }

    func testDefaultProfileDisablesEngineeringDictionary() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()

        // 実行: ファクトリがリセットプレビュー用の応答を生成する
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: 工学用語辞書は既定で明示的に無効化されている
        XCTAssertTrue(profile.hasUseEngineeringDictionary)
        XCTAssertEqual(profile.useEngineeringDictionary, false)
    }

    func testDefaultProfileDisablesTypoCorrection() throws {
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        XCTAssertTrue(profile.hasUseTypoCorrection)
        XCTAssertFalse(profile.useTypoCorrection)
        XCTAssertFalse(profile.useTypoCorrectionEffective)
    }

    func testDefaultProfileDisablesZenzaiRightContext() throws {
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        XCTAssertTrue(profile.hasZenzaiRightContext)
        XCTAssertFalse(profile.zenzaiRightContext)
        XCTAssertFalse(profile.zenzaiRightContextEffective)
    }

    func testDefaultProfileDisablesZenzaiAlignmentSeparator() throws {
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        XCTAssertTrue(profile.hasZenzaiAlignmentSeparator)
        XCTAssertFalse(profile.zenzaiAlignmentSeparator)
        XCTAssertFalse(profile.zenzaiAlignmentSeparatorEffective)
    }

    func testDefaultProfileDisablesPostalCodeConversion() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: 郵便番号変換は既定で明示的に無効化されている
        XCTAssertTrue(profile.hasUsePostalCodeConversion)
        XCTAssertFalse(profile.usePostalCodeConversion)
        XCTAssertFalse(profile.usePostalCodeConversionEffective)
    }

    func testDefaultProfileSelectsAndCommitsWithCandidateDigitKeys() throws {
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        XCTAssertTrue(profile.hasCandidateDigitKeyAction)
        XCTAssertEqual(profile.candidateDigitKeyAction, .candidateDigitSelectAndCommit)
    }

    func testDefaultProfilePassesKeypadInputThroughKeymap() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: テンキーの入力は既定で従来どおりキーマップに従う
        XCTAssertTrue(profile.hasKeypadInputMode)
        XCTAssertEqual(profile.keypadInputMode, .keypadInputPassthrough)
        XCTAssertEqual(profile.keypadInputModeEffective, .keypadInputPassthrough)
    }

    func testDefaultProfileDisablesSymbolConversion() throws {
        // 前提: サーバの既定プロファイル応答ファクトリ
        let response = HazkeyServerConfig.getDefaultProfile()
        let profile = try XCTUnwrap(response.currentConfig.profiles.first)

        // 期待: 記号変換は既定で明示的に無効化されている
        XCTAssertTrue(profile.specialConversionMode.hasSymbol)
        XCTAssertFalse(profile.specialConversionMode.symbol)
        XCTAssertFalse(profile.symbolConversionEffective)
    }
}
