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
        XCTAssertEqual(normalized.autoConvertMinChars, 2)
        XCTAssertEqual(normalized.numSuggestions, 3)
        XCTAssertEqual(normalized.numCandidatesPerPage, 9)
        XCTAssertEqual(normalized.zenzaiInferLimit, 10)
        XCTAssertTrue(normalized.hasZenzaiGpuKeepalive)
        XCTAssertFalse(normalized.zenzaiGpuKeepalive)
        XCTAssertTrue(normalized.hasZenzaiGpuKeepaliveSeconds)
        XCTAssertEqual(normalized.zenzaiGpuKeepaliveSeconds, 3)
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

    /// 半角カタカナのoptionalフィールドがない旧プロファイルは既定の有効値を明示する
    func testNormalizeProfileEnablesMissingHalfwidthKatakanaSetting() throws {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.specialConversionMode.clearHalfwidthKatakana()

        let normalized = try HazkeyServerConfig.normalizeProfile(profile)

        XCTAssertTrue(normalized.specialConversionMode.hasHalfwidthKatakana)
        XCTAssertTrue(normalized.specialConversionMode.halfwidthKatakana)
    }

    /// 安全に解釈できないenum値と数値を永続化前に拒否する
    func testNormalizeProfileRejectsUnknownEnumAndInvalidNumericValues() {
        var unknownEnum = HazkeyServerConfig.genDefaultConfig()
        unknownEnum.autoConvertMode = .UNRECOGNIZED(99)
        var invalidNumber = HazkeyServerConfig.genDefaultConfig()
        invalidNumber.zenzaiInferLimit = 101
        var zeroKeepaliveSeconds = HazkeyServerConfig.genDefaultConfig()
        zeroKeepaliveSeconds.zenzaiGpuKeepaliveSeconds = 0
        var tooLongKeepaliveSeconds = HazkeyServerConfig.genDefaultConfig()
        tooLongKeepaliveSeconds.zenzaiGpuKeepaliveSeconds = 61

        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(unknownEnum))
        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(invalidNumber))
        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(zeroKeepaliveSeconds))
        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(tooLongKeepaliveSeconds))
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

    /// 拡張絵文字は既定で有効になり、明示的な無効化は保持される
    func testExtendedEmojiDefaultsAndExplicitValues() throws {
        let factory = HazkeyServerConfig.genDefaultConfig()
        XCTAssertTrue(factory.specialConversionMode.extendedEmoji)
        XCTAssertTrue(factory.extendedEmojiEffective)

        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.specialConversionMode.clearExtendedEmoji()
        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        XCTAssertTrue(normalizedMissing.specialConversionMode.hasExtendedEmoji)
        XCTAssertTrue(normalizedMissing.specialConversionMode.extendedEmoji)
        XCTAssertTrue(normalizedMissing.extendedEmojiEffective)

        var disabled = HazkeyServerConfig.genDefaultConfig()
        disabled.specialConversionMode.extendedEmoji = false
        let normalizedDisabled = try HazkeyServerConfig.normalizeProfile(disabled)
        XCTAssertTrue(normalizedDisabled.specialConversionMode.hasExtendedEmoji)
        XCTAssertFalse(normalizedDisabled.specialConversionMode.extendedEmoji)
        XCTAssertFalse(normalizedDisabled.extendedEmojiEffective)
    }

    /// 住所辞書・工学用語辞書・誤字訂正は欠落時に無効が既定となり、明示値は保持される
    func testNormalizeProfileDefaultsMissingFeatureFlagsAndPreservesExplicitValues() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearUseAddressDictionary()
        missing.clearUseEngineeringDictionary()
        missing.clearUseTypoCorrection()
        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        let missingFlags: [(name: String, has: Bool, value: Bool, effective: Bool)] = [
            ("address", normalizedMissing.hasUseAddressDictionary,
             normalizedMissing.useAddressDictionary, normalizedMissing.useAddressDictionaryEffective),
            ("engineering", normalizedMissing.hasUseEngineeringDictionary,
             normalizedMissing.useEngineeringDictionary, normalizedMissing.useEngineeringDictionaryEffective),
            ("typo", normalizedMissing.hasUseTypoCorrection,
             normalizedMissing.useTypoCorrection, normalizedMissing.useTypoCorrectionEffective),
        ]
        for flag in missingFlags {
            XCTAssertTrue(flag.has, flag.name)
            XCTAssertFalse(flag.value, flag.name)
            XCTAssertFalse(flag.effective, flag.name)
        }

        var enabled = HazkeyServerConfig.genDefaultConfig()
        enabled.useAddressDictionary = true
        enabled.useEngineeringDictionary = true
        enabled.useTypoCorrection = true
        let normalizedEnabled = try HazkeyServerConfig.normalizeProfile(enabled)
        let enabledFlags: [(name: String, value: Bool, effective: Bool)] = [
            ("address", normalizedEnabled.useAddressDictionary, normalizedEnabled.useAddressDictionaryEffective),
            ("engineering", normalizedEnabled.useEngineeringDictionary,
             normalizedEnabled.useEngineeringDictionaryEffective),
            ("typo", normalizedEnabled.useTypoCorrection, normalizedEnabled.useTypoCorrectionEffective),
        ]
        for flag in enabledFlags {
            XCTAssertTrue(flag.value, flag.name)
            XCTAssertTrue(flag.effective, flag.name)
        }

        var disabled = HazkeyServerConfig.genDefaultConfig()
        disabled.useAddressDictionary = false
        let normalizedDisabled = try HazkeyServerConfig.normalizeProfile(disabled)
        XCTAssertTrue(normalizedDisabled.hasUseAddressDictionary)
        XCTAssertFalse(normalizedDisabled.useAddressDictionary)
        XCTAssertFalse(normalizedDisabled.useAddressDictionaryEffective)
    }

    // MARK: - 右文脈

    /// 右文脈は欠落時に無効が既定となり、明示的な有効化は保持される
    func testNormalizeProfileDefaultsMissingZenzaiRightContextAndPreservesExplicitTrue() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearZenzaiRightContext()
        XCTAssertFalse(missing.hasZenzaiRightContext)
        XCTAssertFalse(missing.zenzaiRightContextEffective)

        var enabled = HazkeyServerConfig.genDefaultConfig()
        enabled.zenzaiRightContext = true

        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        let normalizedEnabled = try HazkeyServerConfig.normalizeProfile(enabled)

        XCTAssertTrue(normalizedMissing.hasZenzaiRightContext)
        XCTAssertFalse(normalizedMissing.zenzaiRightContext)
        XCTAssertFalse(normalizedMissing.zenzaiRightContextEffective)
        XCTAssertTrue(normalizedEnabled.zenzaiRightContext)
        XCTAssertTrue(normalizedEnabled.zenzaiRightContextEffective)
    }

    /// 右文脈の明示的な有効化は保存と読み直しの往復後も保持される
    func testSavedZenzaiRightContextSurvivesReload() throws {
        try withSandbox {
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.zenzaiRightContext = true
            let reloaded = try saveAndReload([profile])

            XCTAssertTrue(reloaded.hasZenzaiRightContext)
            XCTAssertTrue(reloaded.zenzaiRightContext)
            XCTAssertTrue(reloaded.zenzaiRightContextEffective)
        }
    }

    /// 右文脈フィールドを持たない旧config.jsonは例外なく読み込め、右文脈は無効へ縮退する
    func testDecodingLegacyConfigWithoutZenzaiRightContextYieldsFalseWithoutError() throws {
        try withSandbox {
            try writeLegacyConfig()
            let profile = try XCTUnwrap(HazkeyServerConfig.loadConfig().first)

            XCTAssertEqual(profile.profileName, "Legacy")
            XCTAssertFalse(profile.zenzaiRightContext)
            XCTAssertFalse(profile.zenzaiRightContextEffective)
        }
    }

    // MARK: - アラインメント区切り

    /// アラインメント区切りは欠落時に無効が既定となり、明示的な有効化は保持される
    func testNormalizeProfileDefaultsMissingZenzaiAlignmentSeparatorAndPreservesExplicitTrue() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearZenzaiAlignmentSeparator()

        var enabled = HazkeyServerConfig.genDefaultConfig()
        enabled.zenzaiAlignmentSeparator = true

        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        let normalizedEnabled = try HazkeyServerConfig.normalizeProfile(enabled)

        XCTAssertTrue(normalizedMissing.hasZenzaiAlignmentSeparator)
        XCTAssertFalse(normalizedMissing.zenzaiAlignmentSeparator)
        XCTAssertTrue(normalizedEnabled.zenzaiAlignmentSeparator)
        XCTAssertTrue(normalizedEnabled.zenzaiAlignmentSeparatorEffective)
    }

    /// CPUのタイル化行列積は欠落時に無効が既定となり、明示的な有効化は保持される
    func testNormalizeProfileDefaultsMissingZenzaiCpuTiledMatmulAndPreservesExplicitTrue() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearZenzaiCpuTiledMatmul()
        var enabled = HazkeyServerConfig.genDefaultConfig()
        enabled.zenzaiCpuTiledMatmul = true

        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        let normalizedEnabled = try HazkeyServerConfig.normalizeProfile(enabled)

        XCTAssertTrue(normalizedMissing.hasZenzaiCpuTiledMatmul)
        XCTAssertFalse(normalizedMissing.zenzaiCpuTiledMatmulEffective)
        XCTAssertTrue(normalizedEnabled.zenzaiCpuTiledMatmulEffective)
    }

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

    /// アラインメント区切りの明示的な有効化は保存と読み直しの往復後も保持される
    func testSavedZenzaiAlignmentSeparatorSurvivesReload() throws {
        try withSandbox {
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.zenzaiAlignmentSeparator = true
            let reloaded = try saveAndReload([profile])

            XCTAssertTrue(reloaded.hasZenzaiAlignmentSeparator)
            XCTAssertTrue(reloaded.zenzaiAlignmentSeparator)
            XCTAssertTrue(reloaded.zenzaiAlignmentSeparatorEffective)
        }
    }

    /// アラインメント区切りフィールドを持たない旧config.jsonは例外なく読み込み、区切りを無効へ縮退する
    func testDecodingLegacyConfigWithoutZenzaiAlignmentSeparatorYieldsFalseWithoutError() throws {
        try withSandbox {
            try writeLegacyConfig()
            let profile = try XCTUnwrap(HazkeyServerConfig.loadConfig().first)

            XCTAssertEqual(profile.profileName, "Legacy")
            XCTAssertFalse(profile.zenzaiAlignmentSeparatorEffective)
        }
    }

    // MARK: - 候補選択中の数字キー

    /// 数字キーの動作は欠落と未指定が既定の選択して確定になり、明示したカーソル移動は保持される
    func testNormalizeProfileDefaultsMissingAndUnspecifiedCandidateDigitKeyActionAndPreservesMoveCursor() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearCandidateDigitKeyAction()
        var unspecified = HazkeyServerConfig.genDefaultConfig()
        unspecified.candidateDigitKeyAction = .unspecified
        var moveCursor = HazkeyServerConfig.genDefaultConfig()
        moveCursor.candidateDigitKeyAction = .candidateDigitMoveCursor

        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        let normalizedUnspecified = try HazkeyServerConfig.normalizeProfile(unspecified)
        let normalizedMoveCursor = try HazkeyServerConfig.normalizeProfile(moveCursor)

        XCTAssertTrue(normalizedMissing.hasCandidateDigitKeyAction)
        XCTAssertEqual(normalizedMissing.candidateDigitKeyAction, .candidateDigitSelectAndCommit)
        XCTAssertEqual(normalizedUnspecified.candidateDigitKeyAction, .candidateDigitSelectAndCommit)
        XCTAssertEqual(normalizedMoveCursor.candidateDigitKeyAction, .candidateDigitMoveCursor)
    }

    /// 未知の数字キー動作は項目名つきで拒否する
    func testNormalizeProfileRejectsUnrecognizedCandidateDigitKeyAction() {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.candidateDigitKeyAction = .UNRECOGNIZED(99)
        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(profile)) { error in
            guard case ConfigError.unrecognizedEnum(let field, let raw) = error else {
                return XCTFail("Unexpected error: \(error)")
            }
            XCTAssertEqual(field, "candidateDigitKeyAction")
            XCTAssertEqual(raw, 99)
        }
    }

    /// カーソル移動の選択は保存と読み直しの往復後も保持される
    func testSavedCandidateDigitMoveCursorSurvivesReload() throws {
        try withSandbox {
            var profile = HazkeyServerConfig.genDefaultConfig()
            profile.candidateDigitKeyAction = .candidateDigitMoveCursor
            let reloaded = try saveAndReload([profile])

            XCTAssertTrue(reloaded.hasCandidateDigitKeyAction)
            XCTAssertEqual(reloaded.candidateDigitKeyAction, .candidateDigitMoveCursor)
        }
    }

    /// 数字キー動作を持たない旧config.jsonは選択して確定へ縮退する
    func testDecodingLegacyConfigWithoutCandidateDigitKeyActionSelectsAndCommits() throws {
        try withSandbox {
            try writeLegacyConfig()
            let profile = try XCTUnwrap(HazkeyServerConfig.loadConfig().first)

            XCTAssertEqual(profile.candidateDigitKeyAction, .candidateDigitSelectAndCommit)
        }
    }

    // MARK: - テンキー入力

    /// テンキー入力は欠落と未指定がIME素通りになり、半角・全角は実効値を含めて保持される
    func testNormalizeProfileDefaultsMissingAndUnspecifiedKeypadInputModeAndPreservesExplicitValues() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearKeypadInputMode()
        var unspecified = HazkeyServerConfig.genDefaultConfig()
        unspecified.keypadInputMode = .unspecified
        var halfwidth = HazkeyServerConfig.genDefaultConfig()
        halfwidth.keypadInputMode = .keypadInputHalfwidth
        var fullwidth = HazkeyServerConfig.genDefaultConfig()
        fullwidth.keypadInputMode = .keypadInputFullwidth

        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        let normalizedUnspecified = try HazkeyServerConfig.normalizeProfile(unspecified)

        XCTAssertTrue(normalizedMissing.hasKeypadInputMode)
        XCTAssertEqual(normalizedMissing.keypadInputMode, .keypadInputPassthrough)
        XCTAssertEqual(normalizedMissing.keypadInputModeEffective, .keypadInputPassthrough)
        XCTAssertEqual(normalizedUnspecified.keypadInputMode, .keypadInputPassthrough)

        let explicit: [(mode: Hazkey_Config_Profile.KeypadInputMode, raw: Hazkey_Config_Profile)] = [
            (.keypadInputHalfwidth, halfwidth), (.keypadInputFullwidth, fullwidth),
        ]
        for row in explicit {
            let normalized = try HazkeyServerConfig.normalizeProfile(row.raw)
            XCTAssertTrue(normalized.hasKeypadInputMode)
            XCTAssertEqual(normalized.keypadInputMode, row.mode)
            XCTAssertEqual(normalized.keypadInputModeEffective, row.mode)
        }
    }

    /// 未知のテンキー入力は項目名つきで拒否する
    func testNormalizeProfileRejectsUnrecognizedKeypadInputMode() {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.keypadInputMode = .UNRECOGNIZED(99)
        XCTAssertThrowsError(try HazkeyServerConfig.normalizeProfile(profile)) { error in
            guard case ConfigError.unrecognizedEnum(let field, let raw) = error else {
                return XCTFail("Unexpected error: \(error)")
            }
            XCTAssertEqual(field, "keypadInputMode")
            XCTAssertEqual(raw, 99)
        }
    }

    /// 半角と全角のテンキー入力は保存と読み直しの往復後も保持される
    func testSavedKeypadInputModesSurviveReload() throws {
        try withSandbox {
            for mode in [Hazkey_Config_Profile.KeypadInputMode.keypadInputHalfwidth, .keypadInputFullwidth] {
                var profile = HazkeyServerConfig.genDefaultConfig()
                profile.keypadInputMode = mode
                let reloaded = try saveAndReload([profile])

                XCTAssertTrue(reloaded.hasKeypadInputMode)
                XCTAssertEqual(reloaded.keypadInputMode, mode)
            }
        }
    }

    /// テンキー入力を持たない旧config.jsonはIME素通りへ縮退する
    func testDecodingLegacyConfigWithoutKeypadInputModePassesThroughKeymap() throws {
        try withSandbox {
            try writeLegacyConfig()
            let profile = try XCTUnwrap(HazkeyServerConfig.loadConfig().first)

            XCTAssertTrue(profile.hasKeypadInputMode)
            XCTAssertEqual(profile.keypadInputMode, .keypadInputPassthrough)
        }
    }

    // MARK: - 郵便番号変換と記号変換

    /// 郵便番号変換と記号変換は欠落時に無効で、有効化と無効化の往復を保持し、旧config.jsonでは無効へ縮退する
    func testPostalAndSymbolConversionDefaultsAndPersistence() throws {
        var missingPostal = HazkeyServerConfig.genDefaultConfig()
        missingPostal.clearUsePostalCodeConversion()
        var missingSymbol = HazkeyServerConfig.genDefaultConfig()
        missingSymbol.specialConversionMode.clearSymbol()
        var missingMode = HazkeyServerConfig.genDefaultConfig()
        missingMode.clearSpecialConversionMode()

        let normalizedPostal = try HazkeyServerConfig.normalizeProfile(missingPostal)
        XCTAssertTrue(normalizedPostal.hasUsePostalCodeConversion)
        XCTAssertFalse(normalizedPostal.usePostalCodeConversion)
        XCTAssertFalse(normalizedPostal.usePostalCodeConversionEffective)

        let normalizedSymbol = try HazkeyServerConfig.normalizeProfile(missingSymbol)
        XCTAssertTrue(normalizedSymbol.specialConversionMode.hasSymbol)
        XCTAssertFalse(normalizedSymbol.specialConversionMode.symbol)
        XCTAssertFalse(normalizedSymbol.symbolConversionEffective)

        let normalizedMode = try HazkeyServerConfig.normalizeProfile(missingMode)
        XCTAssertTrue(normalizedMode.hasSpecialConversionMode)
        XCTAssertTrue(normalizedMode.specialConversionMode.hasSymbol)
        XCTAssertFalse(normalizedMode.specialConversionMode.symbol)
        XCTAssertFalse(normalizedMode.symbolConversionEffective)

        var postal = HazkeyServerConfig.genDefaultConfig()
        postal.usePostalCodeConversion = true
        var symbol = HazkeyServerConfig.genDefaultConfig()
        symbol.specialConversionMode.symbol = true
        let normalizedPostalOn = try HazkeyServerConfig.normalizeProfile(postal)
        let normalizedSymbolOn = try HazkeyServerConfig.normalizeProfile(symbol)
        XCTAssertTrue(normalizedPostalOn.usePostalCodeConversion)
        XCTAssertTrue(normalizedPostalOn.usePostalCodeConversionEffective)
        XCTAssertTrue(normalizedSymbolOn.specialConversionMode.symbol)
        XCTAssertTrue(normalizedSymbolOn.symbolConversionEffective)

        try withSandbox {
            for value in [true, false] {
                var saved = HazkeyServerConfig.genDefaultConfig()
                saved.usePostalCodeConversion = value
                saved.specialConversionMode.symbol = value
                let reloaded = try saveAndReload([saved])
                XCTAssertTrue(reloaded.hasUsePostalCodeConversion)
                XCTAssertEqual(reloaded.usePostalCodeConversion, value)
                XCTAssertEqual(reloaded.usePostalCodeConversionEffective, value)
                XCTAssertTrue(reloaded.specialConversionMode.hasSymbol)
                XCTAssertEqual(reloaded.specialConversionMode.symbol, value)
                XCTAssertEqual(reloaded.symbolConversionEffective, value)
            }

            try FileManager.default.createDirectory(
                at: HazkeyServerConfig.getConfigDirectory(), withIntermediateDirectories: true)
            try Data("""
                [{"profileName": "Legacy", "unknownFutureField": 42,
                  "specialConversionMode": {"extendedEmoji": true}}]
                """.utf8).write(
                to: HazkeyServerConfig.getConfigDirectory().appendingPathComponent("config.json"))
            let legacy = try XCTUnwrap(HazkeyServerConfig.loadConfig().first)
            XCTAssertFalse(legacy.usePostalCodeConversionEffective)
            XCTAssertFalse(legacy.symbolConversionEffective)
        }
    }

    // MARK: - 確定取消

    /// 確定取消のホットキーは欠落時に既定値が入り、明示した空文字列は無効として保持される
    func testNormalizeProfileDefaultsMissingUndoCommitHotkeyAndPreservesEmpty() throws {
        var missing = HazkeyServerConfig.genDefaultConfig()
        missing.clearUndoCommitHotkey()

        let normalizedMissing = try HazkeyServerConfig.normalizeProfile(missing)
        XCTAssertEqual(normalizedMissing.undoCommitHotkey, "Control+Alt+U")

        var empty = HazkeyServerConfig.genDefaultConfig()
        empty.undoCommitHotkey = ""
        let normalizedEmpty = try HazkeyServerConfig.normalizeProfile(empty)
        XCTAssertTrue(normalizedEmpty.hasUndoCommitHotkey)
        XCTAssertEqual(normalizedEmpty.undoCommitHotkey, "")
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

    private func writeLegacyConfig() throws {
        let directory = HazkeyServerConfig.getConfigDirectory()
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try Data("""
            [{"profileName": "Legacy", "unknownFutureField": 42}]
            """.utf8).write(to: directory.appendingPathComponent("config.json"))
    }

    private static func zenzaiWeightURL<T>(of mode: T) -> URL? {
        Mirror(reflecting: mode).children.first { $0.label == "weightURL" }?.value as? URL
    }
}
