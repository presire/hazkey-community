import Foundation
import Glibc
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// テンキーの文字 (bypass_keymap) がキーマップを迂回し、入力テーブルと変換は従来どおり働くことを検証する
///
/// フロントエンドはテンキーの設定 (半角・全角) に従って文字を決めて送るため、サーバはキーマップ (全角数字・和字記号・JISかな等) を適用しない
///
/// 入力テーブルの要素として挿入するため、未確定のローマ字の確定、郵便番号変換・漢数字・誤字訂正・記号変換は通常の入力と同じく動作する
final class KeypadInputTests: HazkeyTestCase {
    override var sandboxEnvironmentOverrides: [String: String] {
        [
            "HAZKEY_POSTAL_CODE_DICTIONARY": temporaryDirectory
                .appendingPathComponent("postal_codes.tsv").path,
            "HAZKEY_SYMBOL_DICTIONARY": Self.repositoryRoot.appendingPathComponent(
                "hazkey-server/SymbolDictionary/symbol_dictionary.tsv"
            ).path,
        ]
    }

    override func prepareSandbox() throws {
        try Data("1000001\t\(Self.chiyodaAddress)\n".utf8)
            .write(to: temporaryDirectory.appendingPathComponent("postal_codes.tsv"))
    }

    private static let chiyodaAddress = "東京都千代田区千代田"

    // MARK: - 補助

    private struct Key {
        let text: String
        let bypassKeymap: Bool
    }

    private static func typed(_ text: String) -> [Key] {
        text.map { Key(text: String($0), bypassKeymap: false) }
    }

    private static func keypad(_ text: String) -> [Key] {
        text.map { Key(text: String($0), bypassKeymap: true) }
    }

    private func makeShared(
        _ configure: (inout Hazkey_Config_Profile) -> Void = { _ in }
    ) -> HazkeySharedResources {
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.zenzaiEnable = false
        configure(&profile)
        shared.serverConfig.currentProfile = profile
        shared.reinitializeConfiguration()
        return shared
    }

    private func input(_ state: HazkeyServerState, _ keys: [Key]) {
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for key in keys {
            XCTAssertEqual(
                state.inputChar(inputString: key.text, bypassKeymap: key.bypassKeymap).status,
                .success, key.text)
        }
    }

    private func composition(_ shared: HazkeySharedResources, _ keys: [Key]) -> String {
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        input(state, keys)
        return state.composingText.value.convertTarget
    }

    private func candidates(
        _ shared: HazkeySharedResources, _ keys: [Key],
        prepare: (HazkeyServerState) -> Void = { _ in }
    ) -> Hazkey_Commands_CandidatesResult {
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        prepare(state)
        input(state, keys)
        let response = state.getCandidates(is_suggest: false)
        XCTAssertEqual(response.status, .success)
        return response.candidates
    }

    private static func enabledKeymap(_ name: String) -> Hazkey_Config_Profile.EnabledKeymap {
        Hazkey_Config_Profile.EnabledKeymap.with {
            $0.name = name
            $0.isBuiltIn = true
            $0.filename = name
        }
    }

    // MARK: - キーマップの迂回

    /// 通常のキーはキーマップの全角文字になり、テンキーの文字は送ったとおりに入る
    ///
    /// 全角数字、和字記号、JISかなの各キーマップを同じ規則で扱う
    func testKeypadDigitsAndSymbolsBypassKeymaps() {
        let rows: [(profile: (inout Hazkey_Config_Profile) -> Void, typed: String, typedResult: String,
                    keypad: String, keypadResult: String)] = [
            ({ _ in }, "123", "１２３", "123", "123"),
            ({ _ in }, ".", "。", ".", "."),
            ({ _ in }, ".", "。", "+-*/", "+-*/"),
            ({ profile in
                profile.enabledKeymaps = [Self.enabledKeymap("JIS Kana")]
                profile.enabledTables = [
                    Hazkey_Config_Profile.EnabledInputTable.with {
                        $0.name = "Kana"
                        $0.isBuiltIn = true
                        $0.filename = "Kana"
                    },
                ]
            }, "1", "ぬ", "1", "1"),
        ]
        for row in rows {
            let shared = makeShared(row.profile)
            XCTAssertEqual(composition(shared, Self.typed(row.typed)), row.typedResult)
            XCTAssertEqual(composition(shared, Self.keypad(row.keypad)), row.keypadResult)
        }
        let shared = makeShared()
        XCTAssertEqual(composition(shared, Self.keypad("１２３")), "１２３")
        XCTAssertEqual(composition(shared, Self.keypad("．＋－＊／")), "．＋－＊／")
    }

    // MARK: - 入力テーブル

    /// 未確定のnはテンキーの数字で「ん」に確定し、数字は送ったとおりに入る
    func testPendingNIsResolvedByKeypadDigit() {
        let shared = makeShared()
        XCTAssertEqual(composition(shared, Self.typed("kan") + Self.keypad("1")), "かん1")
        XCTAssertEqual(composition(shared, Self.typed("kan") + Self.keypad("１")), "かん１")
    }

    /// ローマ字入力テーブルの規則はテンキーの文字にも適用される
    func testRomajiTableRulesApplyToKeypadCharacters() {
        let shared = makeShared()
        XCTAssertEqual(composition(shared, Self.typed("z") + Self.keypad("．")), "…")
        XCTAssertEqual(composition(shared, Self.typed("z") + Self.keypad(".")), "z.")
        XCTAssertEqual(composition(shared, Self.typed("z.")), "…")
    }

    /// 直接入力のサブモードはテンキーの迂回指定より優先される
    func testDirectInputSubModeTakesPriorityOverKeypadInput() {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        state.inputMode = .direct
        XCTAssertEqual(state.inputChar(inputString: "1", bypassKeymap: true).status, .success)
        XCTAssertEqual(state.composingText.value.convertTarget, "1")
        XCTAssertTrue(state.composingText.value.input.allSatisfy { $0.inputStyle == .direct })
        XCTAssertTrue(state.isSubInputMode)
    }

    /// 全角の直接入力は、キーマップの対象の文字もテンキーの文字も全角の[direct]要素にする
    func testFullwidthDirectInputConvertsCharacters() {
        let shared = makeShared()
        let rows = [
            ("19", "１９"), ("aZ", "ａＺ"), ("!.-", "！．－"), ("~", "〜"), (" ", "　"), ("¥", "￥"),
            ("あア", "あア"),
        ]
        for bypassKeymap in [false, true] {
            for (typed, expected) in rows {
                let state = HazkeyServerState(shared: shared)
                defer { state.close() }
                XCTAssertEqual(state.createComposingTextInstanse().status, .success)
                state.inputMode = .fullwidthDirect
                for character in typed {
                    XCTAssertEqual(
                        state.inputChar(inputString: String(character), bypassKeymap: bypassKeymap).status,
                        .success)
                }
                XCTAssertEqual(state.composingText.value.convertTarget, expected, typed)
                XCTAssertTrue(state.composingText.value.input.allSatisfy { $0.inputStyle == .direct })
            }
        }
    }

    /// 入力の途中で切り替えると、かなと全角の文字が同じ組成に並ぶ
    ///
    /// 直接入力の開始文字を[Shift]と併せて入力しても、全角から半角の直接入力へは移らない
    func testFullwidthDirectInputCanBeMixedWithKana() {
        let shared = makeShared { $0.submodeEntryPointChars = "K" }
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        input(state, Self.typed("dai"))
        XCTAssertEqual(state.toggleFullwidthDirect().status, .success)
        XCTAssertEqual(state.processModifierEvent(modifier: .shift, event: .press).status, .success)
        XCTAssertEqual(state.inputChar(inputString: "K").status, .success)
        XCTAssertEqual(state.inputMode, .fullwidthDirect)
        XCTAssertEqual(state.deleteLeft().status, .success)
        XCTAssertEqual(state.inputChar(inputString: "3").status, .success)
        XCTAssertEqual(state.toggleFullwidthDirect().status, .success)
        for character in "kai" {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        XCTAssertEqual(state.composingText.value.convertTarget, "だい３かい")
    }

    /// 未確定のnは直接入力の文字で「ん」に確定し、nのみの場合と他の未確定の子音は残る
    func testPendingNIsResolvedByDirectInput() {
        let shared = makeShared()
        let rows: [(typed: String, direct: String, halfwidth: String, fullwidth: String)] = [
            ("kan", "1", "かん1", "かん１"),
            ("kann", "1", "かん1", "かん１"),
            ("kat", "1", "かt1", "かt１"),
            ("n", "V", "nV", "nＶ"),
            // 直接入力した[n]は英単語の一部として残る
            ("ka", "in1", "かin1", "かｉｎ１"),
        ]
        for row in rows {
            for (mode, expected) in [
                (Hazkey_Commands_CurrentInputModeInfo.InputMode.direct, row.halfwidth),
                (.fullwidthDirect, row.fullwidth),
            ] {
                let state = HazkeyServerState(shared: shared)
                defer { state.close() }
                input(state, Self.typed(row.typed))
                state.inputMode = mode
                for character in row.direct {
                    XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
                }
                XCTAssertEqual(state.composingText.value.convertTarget, expected, row.typed)
            }
        }
    }

    /// 独自の入力テーブルの区切りでnが「ん」以外になる場合は、未確定のnのまま残す
    func testPendingNIsKeptWhenSeparatorResolvesToOtherText() {
        let shared = makeShared()
        let tableName = "pending-n-\(UUID().uuidString)"
        let customTable = constructInputTable(
            [:],
            additionalMapping: [
                [.piece(.character("n")), .piece(.compositionSeparator)]: [
                    .character("な"), .character("ん"),
                ]
            ])
        InputStyleManager.registerInputStyle(
            table: InputTable(tables: [romajiTable, customTable], order: .lastInputWins),
            for: tableName)
        shared.currentTableName = tableName
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        input(state, Self.typed("kan"))
        state.inputMode = .direct
        XCTAssertEqual(state.inputChar(inputString: "1").status, .success)
        XCTAssertEqual(state.composingText.value.convertTarget, "かn1")
    }

    /// 直接入力へ切り替えたのみでは未確定のnを確定せず、かなに戻って続きを入力できる
    func testSwitchingInputModeKeepsPendingN() {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        input(state, Self.typed("kan"))
        XCTAssertEqual(state.toggleFullwidthDirect().status, .success)
        XCTAssertEqual(state.toggleFullwidthDirect().status, .success)
        XCTAssertEqual(state.inputChar(inputString: "a").status, .success)
        XCTAssertEqual(state.composingText.value.convertTarget, "かな")
    }

    /// 直接入力の文字で確定した「ん」を含む読みが変換され、途中までの確定で残りの読みが保たれる
    func testCandidatesAndPartialCommitAfterDirectInputResolvesN() throws {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        input(state, Self.typed("kan"))
        state.inputMode = .direct
        XCTAssertEqual(state.inputChar(inputString: "1").status, .success)
        state.inputMode = .normal
        for character in "kai" {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        XCTAssertEqual(state.composingText.value.convertTarget, "かん1かい")

        let candidates = state.getCandidates(is_suggest: false).candidates.candidates
        XCTAssertFalse(try XCTUnwrap(candidates.first).text.contains("n"))
        let index = try XCTUnwrap(candidates.firstIndex { $0.subHiragana == "1かい" })
        XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
        XCTAssertEqual(state.composingText.value.convertTarget, "1かい")
    }

    /// テンキーの文字は直接入力ではなく入力テーブルの要素として挿入される
    func testKeypadInputIsInsertedAsInputTableElement() {
        let shared = makeShared()
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        input(state, Self.keypad("1"))
        XCTAssertFalse(state.composingText.value.input.contains { $0.inputStyle == .direct })
    }

    // MARK: - 変換

    /// 郵便番号変換は半角・全角・区切り付きのテンキー入力で同じ住所を返す
    func testPostalCodeConversionWorksWithKeypadDigits() {
        let shared = makeShared { $0.usePostalCodeConversion = true }
        for keys in [Self.keypad("1000001"), Self.keypad("１０００００１"), Self.keypad("100-0001")] {
            let result = candidates(shared, keys)
            XCTAssertEqual(
                result.candidates.dropFirst().first?.text, Self.chiyodaAddress,
                keys.map(\.text).joined())
        }
    }

    /// 数字と漢数字の候補はテンキーの数字でも同じように出る
    func testKeypadNumberCandidates() {
        let shared = makeShared()
        let thousands = candidates(shared, Self.keypad("1000")).candidates.map(\.text)
        XCTAssertEqual(thousands.first, "1000")
        XCTAssertTrue(thousands.contains("１０００"), "\(thousands)")
        XCTAssertTrue(thousands.contains("1,000"), "\(thousands)")
        XCTAssertTrue(thousands.contains("千"), "\(thousands)")
        let hundreds = candidates(shared, Self.keypad("123")).candidates.map(\.text)
        XCTAssertTrue(hundreds.contains("百二十三"), "\(hundreds)")
    }

    /// 誤字訂正はキーマップを迂回した入力でも同じ候補を出し、数字を挟んでも働く
    func testTypoCorrectionWorksWhenLettersBypassKeymap() {
        let shared = makeShared { $0.useTypoCorrection = true }
        let prepare: (HazkeyServerState) -> Void = { state in
            state.typoTimeBudget = .seconds(10)
            state.typoEvaluationBudget = .seconds(10)
        }
        _ = candidates(shared, Self.typed("shipppaishita"), prepare: prepare)

        let typed = candidates(shared, Self.typed("shipppaishita"), prepare: prepare)
        let bypassed = candidates(shared, Self.keypad("shipppaishita"), prepare: prepare)
        XCTAssertTrue(typed.candidates.contains(where: \.isTypoCorrection))
        XCTAssertEqual(
            bypassed.candidates.filter(\.isTypoCorrection).map(\.text),
            typed.candidates.filter(\.isTypoCorrection).map(\.text))

        _ = candidates(shared, Self.typed("shipppaishita"), prepare: prepare)
        let withDigit = candidates(shared, Self.typed("shipppaishita") + Self.keypad("1"), prepare: prepare)
        XCTAssertTrue(
            withDigit.candidates.contains { $0.isTypoCorrection && $0.text == "失敗した1" },
            "\(withDigit.candidates.map(\.text))")
    }

    /// 記号変換の繰り上げは記号の読みを迂回しても同じ並びになる
    func testSymbolConversionIsUnchangedWhenLettersBypassKeymap() {
        let shared = makeShared { $0.specialConversionMode.symbol = true }
        let typed = candidates(shared, Self.typed("yajirusi")).candidates.map(\.text)
        let bypassed = candidates(shared, Self.keypad("yajirusi")).candidates.map(\.text)
        XCTAssertTrue(typed.prefix(9).contains("→"), "\(typed)")
        XCTAssertEqual(bypassed, typed)
    }
}
