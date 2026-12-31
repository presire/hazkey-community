import Foundation
import Glibc
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// 設定境界の正規化・保存・旧設定の復号と、生成物の解決 (キーマップ・Zenzaiモデル・学習ディレクトリ) を検証する
final class ConfigValidationTests: XCTestCase {
    // MARK: - デコードと正規化

    /// 最上位またはメンバーの形が不正な有効JSONはプロファイルリストとして受け入れない
    func testDecodeProfilesRejectsWrongJSONShapes() {
        let inputs = [Data("{}".utf8), Data("[\"profile\"]".utf8)]
        for input in inputs {
            XCTAssertThrowsError(try HazkeyServerConfig.decodeProfiles(from: input))
        }
    }

    /// 空の永続化済みプロファイルリストは既定プロファイル1件になる
    func testDecodeProfilesNormalizesEmptyArrayToDefaultProfile() throws {
        let profiles = try HazkeyServerConfig.decodeProfiles(from: Data("[]".utf8))
        XCTAssertEqual(profiles.count, 1)
        XCTAssertEqual(try XCTUnwrap(profiles.first).profileName, "Default")
    }

    /// optional設定値が未設定のプロファイルは実行時の数値設定とenum設定すべてに既定値を明示する
    func testNormalizeProfileUsesDefaultsForUnsetOptionalValues() throws {
        var profile = Hazkey_Config_Profile()
        profile.profileName = "Partial"

        let normalized = try HazkeyServerConfig.normalizeProfile(profile)

        XCTAssertEqual(normalized.autoConvertMode, .autoConvertForMultipleChars)
        XCTAssertEqual(normalized.autoConvertMinChars, 3)
        XCTAssertEqual(normalized.numSuggestions, 10)
        XCTAssertEqual(normalized.numCandidatesPerPage, 10)
        XCTAssertEqual(normalized.zenzaiInferLimit, 8)
        XCTAssertTrue(normalized.hasZenzaiGpuKeepalive)
        XCTAssertFalse(normalized.zenzaiGpuKeepalive)
        XCTAssertTrue(normalized.hasZenzaiGpuKeepaliveSeconds)
        XCTAssertEqual(normalized.zenzaiGpuKeepaliveSeconds, 3)
        XCTAssertTrue(normalized.nagamochiCorrectionHistory)
        XCTAssertTrue(normalized.nagamochiUserDictionaryHistory)
    }

    /// 半角かな候補のconverterオプションは明示的なプロファイル設定を保持する
    func testHalfwidthKatakanaCandidateOptionUsesExplicitProfileValue() throws {
        var disabled = HazkeyServerConfig.genDefaultConfig()
        disabled.specialConversionMode.halfwidthKatakana = false
        var enabled = HazkeyServerConfig.genDefaultConfig()
        enabled.specialConversionMode.halfwidthKatakana = true
        let config = HazkeyServerConfig()

        config.currentProfile = try HazkeyServerConfig.normalizeProfile(disabled)
        let disabledOptions = config.genBaseConvertRequestOptions()
        config.currentProfile = try HazkeyServerConfig.normalizeProfile(enabled)
        let enabledOptions = config.genBaseConvertRequestOptions()

        XCTAssertFalse(disabledOptions.halfWidthKanaCandidate)
        XCTAssertTrue(enabledOptions.halfWidthKanaCandidate)
    }

    /// 安全に解釈できないenum値と数値を永続化前に拒否する
    func testNormalizeProfileRejectsUnknownEnumAndInvalidNumericValues() {
        let enumRows: [(name: String, mutate: (inout Hazkey_Config_Profile) -> Void)] = [
            ("autoConvertMode", { $0.autoConvertMode = .UNRECOGNIZED(99) }),
            ("candidateDigitKeyAction", { $0.candidateDigitKeyAction = .UNRECOGNIZED(99) }),
            ("keypadInputMode", { $0.keypadInputMode = .UNRECOGNIZED(99) }),
        ]
        for row in enumRows {
            var profile = HazkeyServerConfig.genDefaultConfig()
            row.mutate(&profile)
            XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(profile), row.name) { error in
                guard case ConfigError.unrecognizedEnum(let field, let raw) = error else {
                    return XCTFail("Unexpected error for \(row.name): \(error)")
                }
                XCTAssertEqual(field, row.name)
                XCTAssertEqual(raw, 99)
            }
        }

        let numericRows: [(name: String, mutate: (inout Hazkey_Config_Profile) -> Void)] = [
            ("zenzaiInferLimit", { $0.zenzaiInferLimit = 101 }),
            ("zenzaiGpuKeepaliveSeconds=0", { $0.zenzaiGpuKeepaliveSeconds = 0 }),
            ("zenzaiGpuKeepaliveSeconds=61", { $0.zenzaiGpuKeepaliveSeconds = 61 }),
        ]
        for row in numericRows {
            var profile = HazkeyServerConfig.genDefaultConfig()
            row.mutate(&profile)
            XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(profile), row.name)
        }
    }

    /// UIの両端を含む数値の上下限を保持し、空のSetConfigリストは拒否する
    func testNormalizeProfileAcceptsNumericBoundsAndRejectsEmptyProfiles() throws {
        var minimum = HazkeyServerConfig.genDefaultConfig()
        minimum.numSuggestions = 1
        minimum.autoConvertMinChars = 1
        minimum.numCandidatesPerPage = 1
        minimum.zenzaiInferLimit = 1
        minimum.zenzaiGpuKeepaliveSeconds = 1
        var maximum = HazkeyServerConfig.genDefaultConfig()
        maximum.numSuggestions = 10
        maximum.autoConvertMinChars = 10
        maximum.numCandidatesPerPage = 10
        maximum.zenzaiInferLimit = 100
        maximum.zenzaiGpuKeepaliveSeconds = 60

        let normalized = try HazkeyServerConfig.normalizeProfiles([minimum, maximum])

        XCTAssertEqual(normalized.count, 2)
        XCTAssertEqual(try XCTUnwrap(normalized.first).numSuggestions, 1)
        XCTAssertEqual(try XCTUnwrap(normalized.first).zenzaiGpuKeepaliveSeconds, 1)
        XCTAssertEqual(try XCTUnwrap(normalized.last).zenzaiInferLimit, 100)
        XCTAssertEqual(try XCTUnwrap(normalized.last).zenzaiGpuKeepaliveSeconds, 60)
        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfiles([]))
    }

    /// カスタムキーマップの解析は空行・タブだけの行・不完全な行・列数過多の行を読み飛ばす
    func testCustomKeymapParserSkipsMalformedRowsAndLoadsValidRows() throws {
        let contents = "\n\t\nA\tあ\nB\tい\t\nC\tう\textra\tignored\nD\nE\t\n"
        let map = HazkeyServerConfig.parseCustomKeymap(contents)

        XCTAssertEqual(map["A"]?.0, "あ")
        XCTAssertNil(map["A"]?.1)
        XCTAssertEqual(map["B"]?.0, "い")
        XCTAssertNil(map["B"]?.1)
        XCTAssertNil(map["C"])
        XCTAssertNil(map["D"])
        XCTAssertNil(map["E"])
    }

    // MARK: - Zenzaiモデルの解決

    /// カスタム重みは存在するファイルだけを受理し、ディレクトリは拒否する
    func testZenzaiModelResolverUsesValidCustomWeightAndRejectsInvalidCustomWeight() throws {
        try withTemporaryDirectory { directory in
            let custom = directory.appendingPathComponent("custom.gguf")
            let discovered = directory.appendingPathComponent("discovered.gguf")
            try Data("custom".utf8).write(to: custom)
            try Data("discovered".utf8).write(to: discovered)
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.useZenzaiCustomWeight = true
            profile.zenzaiWeightPath = custom.path
            XCTAssertEqual(
                HazkeyServerConfig.resolveZenzaiModelPath(
                    for: profile, discoveredModelPath: discovered), custom)

            profile.zenzaiWeightPath = directory.appendingPathComponent("missing.gguf").path
            XCTAssertNil(
                HazkeyServerConfig.resolveZenzaiModelPath(
                    for: profile, discoveredModelPath: discovered))
        }

        try withTemporaryDirectory { directory in
            let nested = directory.appendingPathComponent("weights", isDirectory: true)
            try FileManager.default.createDirectory(at: nested, withIntermediateDirectories: true)
            let link = directory.appendingPathComponent("link.gguf")
            try FileManager.default.createSymbolicLink(at: link, withDestinationURL: nested)
            let discovered = directory.appendingPathComponent("discovered.gguf")
            try Data("discovered".utf8).write(to: discovered)
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.useZenzaiCustomWeight = true
            for path in [nested.path, link.path] {
                profile.zenzaiWeightPath = path
                XCTAssertNil(
                    HazkeyServerConfig.resolveZenzaiModelPath(
                        for: profile, discoveredModelPath: discovered), path)
            }
        }
    }

    /// カスタム重みが無効または空のときは検出したモデルを使う
    func testZenzaiModelResolverUsesDiscoveryWhenCustomWeightIsDisabledOrEmpty() throws {
        try withTemporaryDirectory { directory in
            let discovered = directory.appendingPathComponent("discovered.gguf")
            let ignored = directory.appendingPathComponent("custom.gguf")
            try Data("discovered".utf8).write(to: discovered)
            try Data("custom".utf8).write(to: ignored)
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.useZenzaiCustomWeight = false
            profile.zenzaiWeightPath = ignored.path
            XCTAssertEqual(
                HazkeyServerConfig.resolveZenzaiModelPath(
                    for: profile, discoveredModelPath: discovered), discovered)

            profile.useZenzaiCustomWeight = true
            profile.zenzaiWeightPath = ""
            XCTAssertEqual(
                HazkeyServerConfig.resolveZenzaiModelPath(
                    for: profile, discoveredModelPath: discovered), discovered)
        }
    }

    /// 管理下のシンボリックリンクがjinenの対象を指すとき、検出と解決はそのリンクを返す
    func testManagedZenzaiSymlinkToJinenModelIsAcceptedByResolver() throws {
        try withZenzaiSandbox { sandbox, _ in
            let jinen = try sandbox.writeModel("jinen-v2-small-Q5_K_M.gguf", "jinen-fixture")
            try sandbox.pointManagedSymlink(to: jinen)

            let discovered = getZenzaiModelPath()
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.useZenzaiCustomWeight = false
            let resolved = HazkeyServerConfig.resolveZenzaiModelPath(
                for: profile, discoveredModelPath: discovered)

            XCTAssertEqual(discovered, sandbox.managedSymlink)
            XCTAssertEqual(resolved, sandbox.managedSymlink)
            XCTAssertEqual(
                try FileManager.default.destinationOfSymbolicLink(
                    atPath: try XCTUnwrap(resolved).path),
                jinen.path)
        }
    }

    /// reloadZenzaiModelは管理下のシンボリックリンクの付け替えを検出し直す
    func testReloadZenzaiModelReResolvesRetargetedManagedSymlink() throws {
        try withZenzaiSandbox { sandbox, config in
            let first = try sandbox.writeModel("jinen-v2-small-Q5_K_M.gguf", "jinen-fixture-a")
            let second = try sandbox.writeModel("jinen-v2-xsmall-Q4_K_M.gguf", "jinen-fixture-b")
            try sandbox.pointManagedSymlink(to: first)
            config.reloadZenzaiModel()
            XCTAssertEqual(
                config.zenzaiModelPath?.resolvingSymlinksInPath(),
                first.resolvingSymlinksInPath())

            try sandbox.pointManagedSymlink(to: second)
            config.reloadZenzaiModel()

            XCTAssertEqual(config.zenzaiModelPath, sandbox.managedSymlink)
            XCTAssertEqual(
                config.zenzaiModelPath?.resolvingSymlinksInPath(),
                second.resolvingSymlinksInPath())
            XCTAssertNotEqual(
                config.zenzaiModelPath?.resolvingSymlinksInPath(),
                first.resolvingSymlinksInPath())
        }
    }

    /// converterへ渡す重みは管理下のリンクではなく解決済みのアーティファクトで、モデル切替が反映される
    ///
    /// converterは重みパス文字列をキーに読み込み済みモデルをキャッシュするため、リンクのままではサーバ再起動まで旧モデルを使い続ける
    func testGenZenzaiModeHandsOverResolvedModelPathSoModelSwitchTakesEffect() throws {
        try withZenzaiSandbox { sandbox, config in
            let first = try sandbox.writeModel("jinen-v2-small-Q5_K_M.gguf", "jinen-fixture-a")
            let second = try sandbox.writeModel("jinen-v2-xsmall-Q4_K_M.gguf", "jinen-fixture-b")
            try sandbox.pointManagedSymlink(to: first)
            config.reloadZenzaiModel()

            XCTAssertEqual(config.zenzaiModelPath, sandbox.managedSymlink)
            let beforeSwitch = config.genZenzaiMode(leftContext: "")
            XCTAssertNotEqual(beforeSwitch, .off, "Zenzai must be available for this check")
            let beforeWeight = try XCTUnwrap(
                Self.zenzaiWeightURL(of: beforeSwitch), "ZenzaiMode must carry a weight URL")
            XCTAssertEqual(
                beforeWeight.resolvingSymlinksInPath(), first.resolvingSymlinksInPath())
            XCTAssertNotEqual(beforeWeight, sandbox.managedSymlink)

            config.reloadZenzaiModel()
            XCTAssertEqual(config.genZenzaiMode(leftContext: ""), beforeSwitch)

            try sandbox.pointManagedSymlink(to: second)
            config.reloadZenzaiModel()
            let afterSwitch = config.genZenzaiMode(leftContext: "")

            let afterWeight = try XCTUnwrap(
                Self.zenzaiWeightURL(of: afterSwitch), "ZenzaiMode must carry a weight URL")
            XCTAssertEqual(
                afterWeight.resolvingSymlinksInPath(), second.resolvingSymlinksInPath())
            XCTAssertNotEqual(afterWeight, sandbox.managedSymlink)
            XCTAssertNotEqual(afterSwitch, beforeSwitch)
        }
    }

    // MARK: - 生成物の選択

    /// プロファイルごとの履歴分離が無効なら共有ディレクトリ、有効なら専用ディレクトリを使う
    func testProfileHistoryDirectoryIsSharedUnlessIsolationIsEnabled() {
        let stateDirectory = URL(fileURLWithPath: "/tmp/hazkey-state")
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.profileID = "work/team"

        let shared = HazkeyServerConfig.memoryDirectory(for: profile, stateDirectory: stateDirectory)
        profile.useProfileIndependentHistory = true
        let isolated = HazkeyServerConfig.memoryDirectory(for: profile, stateDirectory: stateDirectory)

        XCTAssertEqual(shared.path, stateDirectory.appendingPathComponent("memory").path)
        XCTAssertEqual(isolated.deletingLastPathComponent().path, shared.path)
        XCTAssertFalse(isolated.lastPathComponent.contains("/"))
        XCTAssertNotEqual(isolated, shared)
    }

    /// リッチな候補の要求は要求の種類 (サジェストか変換か) と設定の対応で決まる
    func testRichCandidateSelectionUsesTheRequestKind() {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.useRichSuggestion = true
        profile.useRichCandidates = false
        XCTAssertTrue(HazkeyServerConfig.requestRichCandidates(for: profile, isSuggestion: true))
        XCTAssertFalse(HazkeyServerConfig.requestRichCandidates(for: profile, isSuggestion: false))

        profile.useRichSuggestion = false
        profile.useRichCandidates = true
        XCTAssertFalse(HazkeyServerConfig.requestRichCandidates(for: profile, isSuggestion: true))
        XCTAssertTrue(HazkeyServerConfig.requestRichCandidates(for: profile, isSuggestion: false))
    }

    // MARK: - 項目別の欠落補完・保存往復・旧設定互換

    /// 欠落・未指定フィールドを既定値で補い、明示した有効・無効・空値を保持する
    func testNormalizeProfileDefaultsMissingFieldsAndPreservesExplicitValues() throws {
        let factory = HazkeyServerConfig.genDefaultConfig()
        XCTAssertTrue(factory.specialConversionMode.extendedEmoji)
        XCTAssertTrue(factory.extendedEmojiEffective)

        var missingRightContext = HazkeyServerConfig.genDefaultConfig()
        missingRightContext.clearZenzaiRightContext()
        XCTAssertFalse(missingRightContext.hasZenzaiRightContext)
        XCTAssertFalse(missingRightContext.zenzaiRightContextEffective)

        let rows: [(
            name: String,
            mutate: (inout Hazkey_Config_Profile) -> Void,
            verify: (Hazkey_Config_Profile) -> Void
        )] = [
            (
                "missing halfwidthKatakana",
                { $0.specialConversionMode.clearHalfwidthKatakana() },
                {
                    XCTAssertTrue($0.specialConversionMode.hasHalfwidthKatakana)
                    XCTAssertTrue($0.specialConversionMode.halfwidthKatakana)
                }
            ),
            (
                "missing extendedEmoji",
                { $0.specialConversionMode.clearExtendedEmoji() },
                {
                    XCTAssertTrue($0.specialConversionMode.hasExtendedEmoji)
                    XCTAssertTrue($0.specialConversionMode.extendedEmoji)
                    XCTAssertTrue($0.extendedEmojiEffective)
                }
            ),
            (
                "disabled extendedEmoji",
                { $0.specialConversionMode.extendedEmoji = false },
                {
                    XCTAssertTrue($0.specialConversionMode.hasExtendedEmoji)
                    XCTAssertFalse($0.specialConversionMode.extendedEmoji)
                    XCTAssertFalse($0.extendedEmojiEffective)
                }
            ),
            (
                "missing feature flags",
                {
                    $0.clearUseAddressDictionary()
                    $0.clearUseEngineeringDictionary()
                    $0.clearUseTypoCorrection()
                },
                {
                    XCTAssertTrue($0.hasUseAddressDictionary)
                    XCTAssertFalse($0.useAddressDictionary)
                    XCTAssertFalse($0.useAddressDictionaryEffective)
                    XCTAssertTrue($0.hasUseEngineeringDictionary)
                    XCTAssertFalse($0.useEngineeringDictionary)
                    XCTAssertFalse($0.useEngineeringDictionaryEffective)
                    XCTAssertTrue($0.hasUseTypoCorrection)
                    XCTAssertFalse($0.useTypoCorrection)
                    XCTAssertFalse($0.useTypoCorrectionEffective)
                }
            ),
            (
                "enabled feature flags",
                {
                    $0.useAddressDictionary = true
                    $0.useEngineeringDictionary = true
                    $0.useTypoCorrection = true
                },
                {
                    XCTAssertTrue($0.useAddressDictionary)
                    XCTAssertTrue($0.useAddressDictionaryEffective)
                    XCTAssertTrue($0.useEngineeringDictionary)
                    XCTAssertTrue($0.useEngineeringDictionaryEffective)
                    XCTAssertTrue($0.useTypoCorrection)
                    XCTAssertTrue($0.useTypoCorrectionEffective)
                }
            ),
            (
                "disabled addressDictionary",
                { $0.useAddressDictionary = false },
                {
                    XCTAssertTrue($0.hasUseAddressDictionary)
                    XCTAssertFalse($0.useAddressDictionary)
                    XCTAssertFalse($0.useAddressDictionaryEffective)
                }
            ),
            (
                "missing zenzaiRightContext",
                { $0.clearZenzaiRightContext() },
                {
                    XCTAssertTrue($0.hasZenzaiRightContext)
                    XCTAssertFalse($0.zenzaiRightContext)
                    XCTAssertFalse($0.zenzaiRightContextEffective)
                }
            ),
            (
                "enabled zenzaiRightContext",
                { $0.zenzaiRightContext = true },
                {
                    XCTAssertTrue($0.zenzaiRightContext)
                    XCTAssertTrue($0.zenzaiRightContextEffective)
                }
            ),
            (
                "missing zenzaiAlignmentSeparator",
                { $0.clearZenzaiAlignmentSeparator() },
                {
                    XCTAssertTrue($0.hasZenzaiAlignmentSeparator)
                    XCTAssertFalse($0.zenzaiAlignmentSeparator)
                }
            ),
            (
                "enabled zenzaiAlignmentSeparator",
                { $0.zenzaiAlignmentSeparator = true },
                {
                    XCTAssertTrue($0.zenzaiAlignmentSeparator)
                    XCTAssertTrue($0.zenzaiAlignmentSeparatorEffective)
                }
            ),
            (
                "missing zenzaiCpuTiledMatmul",
                { $0.clearZenzaiCpuTiledMatmul() },
                {
                    XCTAssertTrue($0.hasZenzaiCpuTiledMatmul)
                    XCTAssertFalse($0.zenzaiCpuTiledMatmulEffective)
                }
            ),
            (
                "enabled zenzaiCpuTiledMatmul",
                { $0.zenzaiCpuTiledMatmul = true },
                { XCTAssertTrue($0.zenzaiCpuTiledMatmulEffective) }
            ),
            (
                "missing kanaDigitRowInput",
                { $0.clearKanaDigitRowInput() },
                { XCTAssertTrue($0.hasKanaDigitRowInput && $0.kanaDigitRowInput) }
            ),
            (
                "disabled kanaDigitRowInput",
                { $0.kanaDigitRowInput = false },
                { XCTAssertFalse($0.kanaDigitRowInput) }
            ),
            (
                "missing candidateDigitKeyAction",
                { $0.clearCandidateDigitKeyAction() },
                {
                    XCTAssertTrue($0.hasCandidateDigitKeyAction)
                    XCTAssertEqual($0.candidateDigitKeyAction, .candidateDigitSelectAndCommit)
                }
            ),
            (
                "unspecified candidateDigitKeyAction",
                { $0.candidateDigitKeyAction = .unspecified },
                { XCTAssertEqual($0.candidateDigitKeyAction, .candidateDigitSelectAndCommit) }
            ),
            (
                "moveCursor candidateDigitKeyAction",
                { $0.candidateDigitKeyAction = .candidateDigitMoveCursor },
                { XCTAssertEqual($0.candidateDigitKeyAction, .candidateDigitMoveCursor) }
            ),
            (
                "missing keypadInputMode",
                { $0.clearKeypadInputMode() },
                {
                    XCTAssertTrue($0.hasKeypadInputMode)
                    XCTAssertEqual($0.keypadInputMode, .keypadInputPassthrough)
                    XCTAssertEqual($0.keypadInputModeEffective, .keypadInputPassthrough)
                }
            ),
            (
                "unspecified keypadInputMode",
                { $0.keypadInputMode = .unspecified },
                { XCTAssertEqual($0.keypadInputMode, .keypadInputPassthrough) }
            ),
            (
                "halfwidth keypadInputMode",
                { $0.keypadInputMode = .keypadInputHalfwidth },
                {
                    XCTAssertTrue($0.hasKeypadInputMode)
                    XCTAssertEqual($0.keypadInputMode, .keypadInputHalfwidth)
                    XCTAssertEqual($0.keypadInputModeEffective, .keypadInputHalfwidth)
                }
            ),
            (
                "fullwidth keypadInputMode",
                { $0.keypadInputMode = .keypadInputFullwidth },
                {
                    XCTAssertTrue($0.hasKeypadInputMode)
                    XCTAssertEqual($0.keypadInputMode, .keypadInputFullwidth)
                    XCTAssertEqual($0.keypadInputModeEffective, .keypadInputFullwidth)
                }
            ),
            (
                "missing postalCodeConversion",
                { $0.clearUsePostalCodeConversion() },
                {
                    XCTAssertTrue($0.hasUsePostalCodeConversion)
                    XCTAssertFalse($0.usePostalCodeConversion)
                    XCTAssertFalse($0.usePostalCodeConversionEffective)
                }
            ),
            (
                "enabled postalCodeConversion",
                { $0.usePostalCodeConversion = true },
                {
                    XCTAssertTrue($0.usePostalCodeConversion)
                    XCTAssertTrue($0.usePostalCodeConversionEffective)
                }
            ),
            (
                "missing romanNameConversion",
                { $0.clearUseRomanNameConversion() },
                {
                    XCTAssertTrue($0.hasUseRomanNameConversion)
                    XCTAssertTrue($0.useRomanNameConversion)
                }
            ),
            (
                "disabled romanNameConversion",
                { $0.useRomanNameConversion = false },
                {
                    XCTAssertTrue($0.hasUseRomanNameConversion)
                    XCTAssertFalse($0.useRomanNameConversion)
                    XCTAssertFalse($0.romanNameConversionEffective)
                }
            ),
            (
                "missing symbol conversion",
                { $0.specialConversionMode.clearSymbol() },
                {
                    XCTAssertTrue($0.specialConversionMode.hasSymbol)
                    XCTAssertFalse($0.specialConversionMode.symbol)
                    XCTAssertFalse($0.symbolConversionEffective)
                }
            ),
            (
                "missing specialConversionMode",
                { $0.clearSpecialConversionMode() },
                {
                    XCTAssertTrue($0.hasSpecialConversionMode)
                    XCTAssertTrue($0.specialConversionMode.hasSymbol)
                    XCTAssertFalse($0.specialConversionMode.symbol)
                    XCTAssertFalse($0.symbolConversionEffective)
                }
            ),
            (
                "enabled symbol conversion",
                { $0.specialConversionMode.symbol = true },
                {
                    XCTAssertTrue($0.specialConversionMode.symbol)
                    XCTAssertTrue($0.symbolConversionEffective)
                }
            ),
            (
                "missing undoCommitHotkey",
                { $0.clearUndoCommitHotkey() },
                { XCTAssertEqual($0.undoCommitHotkey, "Control+Alt+U") }
            ),
            (
                "empty undoCommitHotkey",
                { $0.undoCommitHotkey = "" },
                {
                    XCTAssertTrue($0.hasUndoCommitHotkey)
                    XCTAssertEqual($0.undoCommitHotkey, "")
                }
            ),
            (
                "missing fullwidthDirectHotkey",
                { $0.clearFullwidthDirectHotkey() },
                { XCTAssertEqual($0.fullwidthDirectHotkey, "Shift+Muhenkan") }
            ),
            (
                "empty fullwidthDirectHotkey",
                { $0.fullwidthDirectHotkey = "" },
                {
                    XCTAssertTrue($0.hasFullwidthDirectHotkey)
                    XCTAssertEqual($0.fullwidthDirectHotkey, "")
                }
            ),
            (
                "missing unpinCandidateHotkey",
                { $0.clearUnpinCandidateHotkey() },
                { XCTAssertEqual($0.unpinCandidateHotkey, "Shift+F5") }
            ),
            (
                "empty unpinCandidateHotkey",
                { $0.unpinCandidateHotkey = "" },
                {
                    XCTAssertTrue($0.hasUnpinCandidateHotkey)
                    XCTAssertEqual($0.unpinCandidateHotkey, "")
                }
            ),
        ]
        for row in rows {
            var profile = HazkeyServerConfig.genDefaultConfig()
            row.mutate(&profile)
            let normalized = try HazkeyServerConfig.normalizeProfile(profile)
            row.verify(normalized)
        }
    }

    /// 全角の直接入力の項目が無い設定で、既存のホットキーが[Shift] + [無変換]の場合は無効にする
    func testNormalizeProfileDoesNotTakeOverAssignedFullwidthDirectKey() throws {
        let assignments: [(name: String, assign: (inout Hazkey_Config_Profile) -> Void)] = [
            ("autoConvert", { $0.autoConvertHotkey = "Shift+Muhenkan" }),
            ("acceptPrediction", { $0.acceptPredictionHotkey = "Shift+Muhenkan" }),
            ("unpinCandidate", { $0.unpinCandidateHotkey = "Shift+Muhenkan" }),
            ("zenzaiToggle", { $0.zenzaiToggleHotkey = "Shift+Muhenkan" }),
            ("deleteLearning", { $0.deleteLearningHotkey = "Shift+Muhenkan" }),
            ("kanaCycle", { $0.kanaCycleHotkey = "Shift+Muhenkan" }),
            ("undoCommit", { $0.undoCommitHotkey = "Shift+Muhenkan" }),
        ]
        for row in assignments {
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.clearFullwidthDirectHotkey()
            row.assign(&profile)
            let normalized = try HazkeyServerConfig.normalizeProfile(profile)
            XCTAssertTrue(normalized.hasFullwidthDirectHotkey, row.name)
            XCTAssertEqual(normalized.fullwidthDirectHotkey, "", row.name)
        }
    }

    /// 明示した設定値は保存と読み直しの往復後も保持される
    func testSavedProfileSettingsSurviveReload() throws {
        let rows: [(
            name: String,
            mutate: (inout Hazkey_Config_Profile) -> Void,
            verify: (Hazkey_Config_Profile) -> Void
        )] = [
            (
                "zenzaiRightContext=true",
                { $0.zenzaiRightContext = true },
                {
                    XCTAssertTrue($0.hasZenzaiRightContext)
                    XCTAssertTrue($0.zenzaiRightContext)
                    XCTAssertTrue($0.zenzaiRightContextEffective)
                }
            ),
            (
                "zenzaiAlignmentSeparator=true",
                { $0.zenzaiAlignmentSeparator = true },
                {
                    XCTAssertTrue($0.hasZenzaiAlignmentSeparator)
                    XCTAssertTrue($0.zenzaiAlignmentSeparator)
                    XCTAssertTrue($0.zenzaiAlignmentSeparatorEffective)
                }
            ),
            (
                "candidateDigitMoveCursor",
                { $0.candidateDigitKeyAction = .candidateDigitMoveCursor },
                {
                    XCTAssertTrue($0.hasCandidateDigitKeyAction)
                    XCTAssertEqual($0.candidateDigitKeyAction, .candidateDigitMoveCursor)
                }
            ),
            (
                "keypadInputHalfwidth",
                { $0.keypadInputMode = .keypadInputHalfwidth },
                {
                    XCTAssertTrue($0.hasKeypadInputMode)
                    XCTAssertEqual($0.keypadInputMode, .keypadInputHalfwidth)
                }
            ),
            (
                "keypadInputFullwidth",
                { $0.keypadInputMode = .keypadInputFullwidth },
                {
                    XCTAssertTrue($0.hasKeypadInputMode)
                    XCTAssertEqual($0.keypadInputMode, .keypadInputFullwidth)
                }
            ),
            (
                "postalAndSymbol=true",
                {
                    $0.usePostalCodeConversion = true
                    $0.specialConversionMode.symbol = true
                },
                {
                    XCTAssertTrue($0.hasUsePostalCodeConversion)
                    XCTAssertTrue($0.usePostalCodeConversion)
                    XCTAssertTrue($0.usePostalCodeConversionEffective)
                    XCTAssertTrue($0.specialConversionMode.hasSymbol)
                    XCTAssertTrue($0.specialConversionMode.symbol)
                    XCTAssertTrue($0.symbolConversionEffective)
                }
            ),
            (
                "postalAndSymbol=false",
                {
                    $0.usePostalCodeConversion = false
                    $0.specialConversionMode.symbol = false
                },
                {
                    XCTAssertTrue($0.hasUsePostalCodeConversion)
                    XCTAssertFalse($0.usePostalCodeConversion)
                    XCTAssertFalse($0.usePostalCodeConversionEffective)
                    XCTAssertTrue($0.specialConversionMode.hasSymbol)
                    XCTAssertFalse($0.specialConversionMode.symbol)
                    XCTAssertFalse($0.symbolConversionEffective)
                }
            ),
        ]
        try withSandbox {
            for row in rows {
                var profile = HazkeyServerConfig.genDefaultConfig()
                row.mutate(&profile)
                let reloaded = try saveAndReload([profile])
                row.verify(reloaded)
            }
        }
    }

    /// 新規フィールドを持たない旧config.jsonは例外なく読み込め、既定値または従来の動作へ縮退する
    func testDecodingLegacyConfigAppliesFallbackDefaults() throws {
        let rows: [(name: String, json: String, verify: (Hazkey_Config_Profile) -> Void)] = [
            (
                "minimal legacy",
                #"[{"profileName": "Legacy", "unknownFutureField": 42}]"#,
                {
                    XCTAssertEqual($0.profileName, "Legacy")
                    XCTAssertFalse($0.zenzaiRightContext)
                    XCTAssertFalse($0.zenzaiRightContextEffective)
                    XCTAssertFalse($0.zenzaiAlignmentSeparatorEffective)
                    XCTAssertEqual($0.candidateDigitKeyAction, .candidateDigitSelectAndCommit)
                    XCTAssertTrue($0.hasKeypadInputMode)
                    XCTAssertEqual($0.keypadInputMode, .keypadInputPassthrough)
                }
            ),
            (
                "legacy with specialConversionMode",
                #"[{"profileName": "Legacy", "unknownFutureField": 42, "specialConversionMode": {"extendedEmoji": true}}]"#,
                {
                    XCTAssertEqual($0.profileName, "Legacy")
                    XCTAssertFalse($0.usePostalCodeConversionEffective)
                    XCTAssertFalse($0.symbolConversionEffective)
                }
            ),
        ]
        try withSandbox {
            let directory = HazkeyServerConfig.getConfigDirectory()
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            for row in rows {
                try Data(row.json.utf8).write(to: directory.appendingPathComponent("config.json"))
                let profile = try XCTUnwrap(HazkeyServerConfig.loadConfig().first, row.name)
                row.verify(profile)
            }
        }
    }

    // MARK: - スリープ防止の間隔

    /// GPUのスリープ防止を無効にしても明示的な間隔は保持される
    ///
    /// 間隔を消すとGPUを選び直したときに利用者の設定が失われるため、無効のままでも保存する
    func testNormalizeProfileKeepsExplicitGpuKeepaliveSecondsWhileDisabled() throws {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.zenzaiGpuKeepalive = false
        profile.zenzaiGpuKeepaliveSeconds = 30

        let normalized = try HazkeyServerConfig.normalizeProfile(profile)

        XCTAssertFalse(normalized.zenzaiGpuKeepaliveEffective)
        XCTAssertEqual(normalized.zenzaiGpuKeepaliveSeconds, 30)
        XCTAssertEqual(normalized.zenzaiGpuKeepaliveSecondsEffective, 30)
    }

    /// 正規化前の範囲外のスリープ防止の間隔はllama.cppへ渡す前に既定の3秒へ丸める
    func testZenzaiGpuKeepaliveSecondsEffectiveFallsBackToDefault() {
        var profile = Hazkey_Config_Profile()
        profile.zenzaiGpuKeepaliveSeconds = 61

        XCTAssertEqual(profile.zenzaiGpuKeepaliveSecondsEffective, 3)

        profile.zenzaiGpuKeepaliveSeconds = 0
        XCTAssertEqual(profile.zenzaiGpuKeepaliveSecondsEffective, 3)

        profile.clearZenzaiGpuKeepaliveSeconds()
        XCTAssertEqual(profile.zenzaiGpuKeepaliveSecondsEffective, 3)
    }

    // MARK: - ヘルパー

    private enum SandboxError: Error {
        case environment
        case missingDirectory
    }

    private struct ZenzaiSandbox {
        let directory: URL
        let modelsDirectory: URL
        let managedSymlink: URL

        func writeModel(_ name: String, _ contents: String) throws -> URL {
            let url = modelsDirectory.appendingPathComponent(name)
            try Data(contents.utf8).write(to: url)
            return url
        }

        func pointManagedSymlink(to destination: URL) throws {
            if FileManager.default.fileExists(atPath: managedSymlink.path) {
                try FileManager.default.removeItem(at: managedSymlink)
            }
            try FileManager.default.createSymbolicLink(
                at: managedSymlink, withDestinationURL: destination)
        }
    }

    private func withTemporaryDirectory(_ body: (URL) throws -> Void) throws {
        let directory = try XCTUnwrap(
            FileManager.default.url(
                for: .itemReplacementDirectory, in: .userDomainMask,
                appropriateFor: URL(fileURLWithPath: NSTemporaryDirectory()), create: true))
        defer { try? FileManager.default.removeItem(at: directory) }
        try body(directory)
    }

    private func withSandbox(_ body: () throws -> Void) throws {
        let directory = try XCTUnwrap(
            FileManager.default.url(
                for: .itemReplacementDirectory, in: .userDomainMask,
                appropriateFor: URL(fileURLWithPath: NSTemporaryDirectory()), create: true))
        let saved = ProcessInfo.processInfo.environment["XDG_CONFIG_HOME"]
        guard setenv("XDG_CONFIG_HOME", directory.path, 1) == 0 else {
            throw SandboxError.environment
        }
        defer {
            if let saved {
                setenv("XDG_CONFIG_HOME", saved, 1)
            } else {
                unsetenv("XDG_CONFIG_HOME")
            }
            try? FileManager.default.removeItem(at: directory)
        }
        try body()
    }

    private func withZenzaiSandbox(
        _ body: (ZenzaiSandbox, HazkeyServerConfig) throws -> Void
    ) throws {
        let directory = try XCTUnwrap(
            FileManager.default.url(
                for: .itemReplacementDirectory, in: .userDomainMask,
                appropriateFor: URL(fileURLWithPath: NSTemporaryDirectory()), create: true))
        let models = directory.appendingPathComponent("models", isDirectory: true)
        let managed = directory.appendingPathComponent(
            "hazkey-community/zenzai", isDirectory: true)
        try FileManager.default.createDirectory(at: models, withIntermediateDirectories: true)
        try FileManager.default.createDirectory(at: managed, withIntermediateDirectories: true)

        let environment = ProcessInfo.processInfo.environment
        let savedDataHome = environment["XDG_DATA_HOME"]
        let savedConfigHome = environment["XDG_CONFIG_HOME"]
        let savedModelOverride = environment["HAZKEY_ZENZAI_MODEL"]
        guard setenv("XDG_DATA_HOME", directory.path, 1) == 0,
            setenv("XDG_CONFIG_HOME", directory.appendingPathComponent("config").path, 1) == 0,
            unsetenv("HAZKEY_ZENZAI_MODEL") == 0
        else {
            throw SandboxError.environment
        }
        defer {
            restore("XDG_DATA_HOME", savedDataHome)
            restore("XDG_CONFIG_HOME", savedConfigHome)
            restore("HAZKEY_ZENZAI_MODEL", savedModelOverride)
            try? FileManager.default.removeItem(at: directory)
        }

        let sandbox = ZenzaiSandbox(
            directory: directory, modelsDirectory: models,
            managedSymlink: managed.appendingPathComponent("zenzai.gguf"))
        try body(sandbox, HazkeyServerConfig())
    }

    private func restore(_ name: String, _ value: String?) {
        if let value {
            setenv(name, value, 1)
        } else {
            unsetenv(name)
        }
    }

    private func saveAndReload(
        _ profiles: [Hazkey_Config_Profile]
    ) throws -> Hazkey_Config_Profile {
        let config = HazkeyServerConfig()
        try config.saveConfig(profiles)
        return try XCTUnwrap(HazkeyServerConfig.loadConfig().first)
    }

    private static func zenzaiWeightURL<T>(of mode: T) -> URL? {
        Mirror(reflecting: mode).children.first { $0.label == "weightURL" }?.value as? URL
    }
}
