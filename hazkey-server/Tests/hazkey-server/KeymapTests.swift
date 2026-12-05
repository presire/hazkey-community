import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// 従来の全角記号キーマップと分割したキーマップの互換性を検証する
///
/// ローマ字入力での記号の組成と、有効リストの後ろを優先する合成を確認する
final class KeymapTests: HazkeyTestCase {

    /// 分割した各キーマップの内容が仕様どおりである
    func testSplitKeymapsHaveExactContents() {
        let tables: [(name: String, map: Keymap, expected: [Character: Character])] = [
            ("Fullwidth Basic Symbol", fullwidthBasicSymbolMap, [
                "!": "！", "#": "＃", "$": "＄", "%": "％", "&": "＆", "@": "＠", "*": "＊",
                ":": "：", ";": "；", "?": "？", "^": "＾", "<": "＜", ">": "＞", "=": "＝",
                "+": "＋", "_": "＿", "~": "\u{301C}", "|": "｜",
            ]),
            ("Fullwidth Quotation", fullwidthQuotationMap, [
                "\"": "\u{FF02}", "'": "\u{FF07}", "`": "\u{FF40}",
            ]),
            ("Typographic Quotation", typographicQuotationMap, [
                "\"": "\u{201D}", "'": "\u{2019}", "`": "\u{2018}",
            ]),
            ("Japanese Bracket", japaneseBracketMap, [
                "(": "（", ")": "）", "[": "「", "]": "」", "{": "｛", "}": "｝",
            ]),
            ("Fullwidth Bracket", fullwidthBracketMap, [
                "(": "（", ")": "）", "[": "\u{FF3B}", "]": "\u{FF3D}", "{": "｛", "}": "｝",
            ]),
            ("Halfwidth Bracket", halfwidthBracketMap, [
                "(": "(", ")": ")", "[": "[", "]": "]", "{": "{", "}": "}",
            ]),
        ]
        for table in tables {
            XCTAssertEqual(Set(table.map.keys), Set(table.expected.keys), table.name)
            for (key, value) in table.expected {
                XCTAssertEqual(table.map[key]?.0, value, "\(table.name) intention for \(key)")
                XCTAssertNil(table.map[key]?.1, "\(table.name) unexpected override for \(key)")
            }
        }
    }

    /// 波括弧と引用符は全角記号として組成へ入る
    func testBraceAndQuoteInputComposesFullwidth() {
        XCTAssertEqual(fullwidthSymbolMap["{"]?.0, "｛")
        XCTAssertEqual(fullwidthSymbolMap["}"]?.0, "｝")
        XCTAssertEqual(fullwidthSymbolMap["\""]?.0, "＂")
        XCTAssertEqual(fullwidthSymbolMap["'"]?.0, "＇")

        let state = HazkeyServerState()
        defer { state.close() }
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in ["{", "}", "\"", "'"] {
            XCTAssertEqual(state.inputChar(inputString: character).status, .success)
        }
        XCTAssertEqual(state.composingText.value.convertTarget, "｛｝＂＇")
    }

    /// 組み込みのキーマップ名から分割したマップを読み込める
    func testLoadKeymapResolvesEveryNewBuiltIn() {
        let config = HazkeyServerConfig()
        let maps: [(String, Keymap)] = [
            ("Fullwidth Basic Symbol", fullwidthBasicSymbolMap),
            ("Fullwidth Quotation", fullwidthQuotationMap),
            ("Typographic Quotation", typographicQuotationMap),
            ("Japanese Bracket", japaneseBracketMap),
            ("Fullwidth Bracket", fullwidthBracketMap),
            ("Halfwidth Bracket", halfwidthBracketMap),
        ]
        for (name, map) in maps {
            config.currentProfile.enabledKeymaps = enabledKeymaps(named: [name])
            let loaded = config.loadKeymap()
            XCTAssertEqual(Set(loaded.keys), Set(map.keys), name)
            for (key, value) in map {
                XCTAssertEqual(loaded[key]?.0, value.0, "\(name) intention for \(key)")
                XCTAssertEqual(loaded[key]?.1, value.1, "\(name) override for \(key)")
            }
        }
    }

    /// 既定プロファイルは[Basic]タブの並びで分割マップを使う
    func testDefaultProfileUsesSplitKeymapsInBasicTabOrder() {
        let profile = HazkeyServerConfig.genDefaultConfig()
        let expectedNames = [
            "Fullwidth Number", "Fullwidth Basic Symbol", "Fullwidth Quotation",
            "Japanese Bracket", "Fullwidth Space", "Japanese Symbol",
        ]
        XCTAssertEqual(profile.enabledKeymaps.map(\.name), expectedNames)
        XCTAssertEqual(profile.enabledKeymaps.map(\.filename), expectedNames)
        XCTAssertTrue(profile.enabledKeymaps.allSatisfy { $0.isBuiltIn })
    }

    /// 既定プロファイルの全ASCII文字の対応は従来の構成と一致する
    func testDefaultProfileKeymapMatchesLegacyForEveryPrintableASCIICharacter() throws {
        let config = HazkeyServerConfig()
        config.currentProfile = HazkeyServerConfig.genDefaultConfig()
        let currentMap = config.loadKeymap()
        config.currentProfile.enabledKeymaps = enabledKeymaps(named: [
            "Fullwidth Number", "Fullwidth Symbol", "Japanese Symbol", "Fullwidth Space",
        ])
        let legacyMap = config.loadKeymap()

        for value in UInt32(0x20)...UInt32(0x7E) {
            let character = Character(String(try XCTUnwrap(UnicodeScalar(value))))
            XCTAssertEqual(currentMap[character]?.0, legacyMap[character]?.0, "Intention differs for ASCII \(value)")
            XCTAssertEqual(currentMap[character]?.1, legacyMap[character]?.1, "Override differs for ASCII \(value)")
        }
    }

    /// 有効リストの後ろのマップが前のマップの対応を上書きし、無い場合はASCIIのまま残る
    ///
    /// 括弧と引用符の各形式、日本記号との競合、未確定のnの解決を同じ規則で扱う
    func testHalfwidthBracketInputCancelsJapaneseSymbolMapping() {
        let rows: [(input: String, keymaps: [String], expected: String)] = [
            ("()[]{}", ["Halfwidth Bracket", "Japanese Symbol"], "()[]{}"),
            ("()[]{}", ["Fullwidth Bracket", "Japanese Symbol"], "（）［］｛｝"),
            ("()[]{}", ["Japanese Bracket", "Japanese Symbol"], "（）「」｛｝"),
            ("\"'`", ["Typographic Quotation", "Japanese Symbol"], "”’‘"),
            ("\"'`", ["Fullwidth Quotation", "Japanese Symbol"], "＂＇｀"),
            ("\"'`", ["Japanese Symbol"], "\"'`"),
            ("([{", ["Halfwidth Bracket", "Fullwidth Symbol", "Japanese Symbol"], "([{"),
            ("n'", ["Typographic Quotation", "Japanese Symbol"], "ん’"),
        ]
        for row in rows {
            assertComposition(row.input, enabledKeymaps: row.keymaps, equals: row.expected)
        }
    }

    /// 組版の閉じ引用符から開き引用符を変換候補として選べる
    func testTypographicClosingQuoteOffersOpeningQuoteCandidate() {
        let state = HazkeyServerState()
        defer { state.close() }
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.enabledKeymaps = enabledKeymaps(named: ["Typographic Quotation", "Japanese Symbol"])
        profile.zenzaiEnable = false
        state.serverConfig.currentProfile = profile
        state.reinitializeConfiguration()
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        XCTAssertEqual(state.inputChar(inputString: "\"").status, .success)

        let response = state.getCandidates(is_suggest: false)
        XCTAssertEqual(response.status, .success)
        guard case .candidates(let result)? = response.payload else {
            return XCTFail("Expected candidates response")
        }
        let texts = result.candidates.map(\.text)
        XCTAssertTrue(texts.contains("“"), "Opening quote missing: \(texts)")
    }

    // MARK: - ヘルパー

    private func enabledKeymaps(named names: [String]) -> [Hazkey_Config_Profile.EnabledKeymap] {
        names.map { name in
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = name
                $0.isBuiltIn = true
                $0.filename = name
            }
        }
    }

    private func assertComposition(
        _ input: String, enabledKeymaps names: [String], equals expected: String,
        file: StaticString = #filePath, line: UInt = #line
    ) {
        let state = HazkeyServerState()
        defer { state.close() }
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.enabledKeymaps = enabledKeymaps(named: names)
        profile.zenzaiEnable = false
        state.serverConfig.currentProfile = profile
        state.reinitializeConfiguration()
        XCTAssertEqual(state.createComposingTextInstanse().status, .success, file: file, line: line)
        for character in input {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success, file: file, line: line)
        }
        XCTAssertEqual(state.composingText.value.convertTarget, expected, file: file, line: line)
    }
}
