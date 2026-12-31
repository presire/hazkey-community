import Foundation
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// 誤字訂正 (TypoCorrector) の純粋ロジックを変換器なしで検証するテストスイート
///
/// トリガー検出 訂正候補 (variant) の生成と優先順位 表示条件 変換候補からの完全一致選択
/// 訂正用オプションの構築を対象にする
///
/// 実際の変換スコアによる閾値の較正は TypoCorrectionCalibrationTests が担う
final class TypoCorrectorTests: XCTestCase {
    /// テスト用に登録するローマ字入力テーブルの名前 (本番と同じ文節区切り表 + ローマ字表)
    private static let tableName = "typo-corrector-tests"

    /// テストクラス全体で使うローマ字入力テーブルを登録する
    override class func setUp() {
        super.setUp()
        InputStyleManager.registerInputStyle(
            table: InputTable(
                tables: [compositionSeparatorTable, romajiTable], order: .lastInputWins),
            for: tableName)
    }

    /// 登録済みの tableName を使う mapped 入力スタイルを返す
    private static var mappedStyle: InputStyle { .mapped(id: .tableName(tableName)) }

    /// ローマ字の打鍵列から組成テキストを作る
    ///
    /// - Parameters:
    ///   - romaji: 1文字ずつ入力する打鍵列
    ///   - separator: 変換時と同じく末尾に文節区切りを入れる (末尾のnを ん へ確定させる)
    private func compose(_ romaji: String, separator: Bool = true) -> ComposingText {
        var text = ComposingText()
        for character in romaji {
            text.insertAtCursorPosition([
                .init(piece: .character(character), inputStyle: Self.mappedStyle)
            ])
        }
        if separator {
            text.insertAtCursorPosition([
                .init(piece: .compositionSeparator, inputStyle: Self.mappedStyle)
            ])
        }
        return text
    }

    /// 1文字ずつ入力した組成テキストから そのままの読みを取り出す
    private func readingInput(_ reading: String) -> ComposingText {
        var text = ComposingText()
        text.insertAtCursorPosition(
            reading.map { .init(piece: .character($0), inputStyle: .mapped(id: .empty)) })
        return text
    }

    /// ローマ字の打鍵列から得られる訂正候補の読み一覧を返す
    private func readings(of romaji: String) -> [String] {
        let text = compose(romaji)
        return TypoCorrector.variants(of: text, triggers: TypoCorrector.triggers(in: text.convertTarget))
            .map(\.reading)
    }

    /// 組成テキストから生成した訂正候補を返す
    private func variants(of text: ComposingText, allowsTrailingRomaji: Bool = false) -> [TypoCorrector.Variant] {
        TypoCorrector.variants(
            of: text,
            triggers: TypoCorrector.triggers(
                in: text.convertTarget, allowsTrailingRomaji: allowsTrailingRomaji),
            allowsTrailingRomaji: allowsTrailingRomaji)
    }

    // MARK: - トリガー

    /// 連打 残留 ASCII 撥音の欠落などのトリガー検出を表で検証する
    ///
    /// 末尾の残留ローマ字は入力途中として扱い 許可した場合だけかな直後の英字を検出する
    func testTriggersDetectRepeatedSokuonAndN() {
        let cases: [(reading: String, allowsTrailingRomaji: Bool, ranges: [Range<Int>])] = [
            ("しっっぱいした", false, [1..<3]),
            ("こんんにちは", false, [1..<3]),
            ("すーーぱー", false, [1..<3]),
            ("こんにゃゃく", false, [3..<5]),
            ("きょょう", false, [1..<3]),
            ("しゅゅみ", false, [1..<3]),
            ("しっっ", false, [1..<3]),
            ("しっっっ", false, [1..<3, 2..<4]),
            ("えっあの", false, [1..<3]),
            ("あっんと", false, [1..<3]),
            ("あっーと", false, [1..<3]),
            ("ありgたおう", false, [2..<3]),
            ("でsqうね", false, [1..<3]),
            ("mちがい", false, [0..<1]),
            ("gあいう", false, [0..<1]),
            ("きにょうび", false, [1..<3]),
            ("こにゃく", false, [1..<3]),
            ("こんにゃく", false, []),
            ("にゅうりょく", false, []),
            ("しっぱいしt", false, []),
            ("しっぱいsh", false, []),
            ("mch", false, []),
            ("ありがtp", true, [3..<5]),
            ("にほんg", true, [3..<4]),
            ("まt", true, [1..<2]),
            ("おはyp", true, [2..<4]),
            ("hello", true, []),
            ("123abc", true, []),
        ]
        for testCase in cases {
            XCTAssertEqual(
                TypoCorrector.triggers(in: testCase.reading, allowsTrailingRomaji: testCase.allowsTrailingRomaji)
                    .map(\.range),
                testCase.ranges,
                testCase.reading)
        }
    }

    /// 英字の名前の代わりの文字の直後に残ったローマ字は訂正の対象にし、代わりの文字は変えない
    func testStrayRomajiAfterMaskedNameIsCorrectedWithoutEditingTheMask() {
        let mask = String(repeating: TypoCorrector.maskCharacter, count: 3)
        let masked: [ComposingText.InputElement] = mask.map { .init(character: $0, inputStyle: .direct) }
        var text = ComposingText()
        text.insertAtCursorPosition(masked + compose("wtukau").input)
        XCTAssertEqual(text.convertTarget, mask + "wつかう")
        XCTAssertEqual(TypoCorrector.triggers(in: text.convertTarget).map(\.range), [3..<4])

        let results = variants(of: text)
        XCTAssertTrue(results.map(\.reading).contains(mask + "つかう"), "\(results.map(\.reading))")
        for variant in results {
            XCTAssertTrue(variant.reading.hasPrefix(mask), variant.reading)
            XCTAssertEqual(Array(variant.composingText.input.prefix(masked.count)), masked, variant.reading)
        }
    }

    // MARK: - 訂正案

    /// 連打の長い並びがトリガーを消す最小の削除数に縮約されることを検証する
    ///
    /// 促音 撥音 長音符の連打はいずれも先頭の訂正が repeatedKey の1文字削除になる
    func testRepeatedKeyRunCollapsesToTheSmallestFix() {
        let firsts: [(romaji: String, reading: String)] = [
            ("shipppaishita", "しっっぱいした"),
            ("gakkkou", "がっっこう"),
            ("mottto", "もっっと"),
        ]
        for testCase in firsts {
            let text = compose(testCase.romaji)
            XCTAssertEqual(text.convertTarget, testCase.reading, testCase.romaji)
            let variant = variants(of: text).first
            XCTAssertEqual(variant?.edit.kind, .repeatedKey, testCase.romaji)
        }
        XCTAssertEqual(variants(of: compose("shipppaishita")).first?.reading, "しっぱいした")
        XCTAssertEqual(variants(of: compose("gakkkou")).first?.reading, "がっこう")
        XCTAssertEqual(variants(of: compose("mottto")).first?.reading, "もっと")

        let long = variants(of: compose("shippppai"))
        XCTAssertEqual(long.first?.reading, "しっぱい")
        XCTAssertEqual(long.first?.edit.kind, .repeatedKey)
        XCTAssertEqual(long.first?.edit.count, 2)
        XCTAssertEqual(readings(of: "shipppppai").first, "しっぱい")
    }

    /// 離れた複数の連打や重なる連打がまとめて訂正されることを検証する
    func testSeparateRunsAreCorrectedTogether() {
        XCTAssertEqual(compose("suーーpaー").convertTarget, "すーーぱー")
        XCTAssertEqual(readings(of: "suーーpaー").first, "すーぱー")
        XCTAssertEqual(readings(of: "suーーーーーpaー").first, "すーぱー")
        XCTAssertTrue(readings(of: "suーーpaーーー").contains("すーぱー"))
        XCTAssertTrue(readings(of: "yattttaーーーman").contains("やったーまん"))
        XCTAssertTrue(readings(of: "konnnnnnnixyaxyaku").contains("こんにゃく"))
        XCTAssertTrue(readings(of: "shixtuxtupai").contains("しっぱい"))
        XCTAssertTrue(readings(of: "kyoxyou").contains("きょう"))

        // キーをまたいだ重なる連続は 2箇所の縮約をまとめた collapsedRepeats になる
        for romaji in ["chaxyaxyaxtuxtuxtuto", "chaxyaxyatttto", "chalyalyaltultultuto"] {
            let text = compose(romaji)
            XCTAssertEqual(text.convertTarget, "ちゃゃゃっっっと", romaji)
            let variant = variants(of: text).first
            XCTAssertEqual(variant?.reading, "ちゃっと", romaji)
            XCTAssertEqual(variant?.edit.kind, .collapsedRepeats, romaji)
            XCTAssertEqual(variant?.editCount, 2, romaji)
        }
    }

    /// 先頭と途中の母音の打ち忘れが母音挿入で復元されることを検証する
    ///
    /// 他の編集で枠が埋まっていても母音挿入の全候補が評価される
    func testMissingVowelInsertionRestoresTheSkippedKana() {
        XCTAssertEqual(compose("mchigai").convertTarget, "mちがい")
        XCTAssertTrue(readings(of: "mchigai").contains("まちがい"))
        XCTAssertTrue(readings(of: "mchigaeru").contains("みちがえる"))

        XCTAssertEqual(compose("matgaeru").convertTarget, "まtがえる")
        let allVowels = readings(of: "matgaeru")
        for reading in ["またがえる", "まちがえる", "まつがえる", "まてがえる", "まとがえる"] {
            XCTAssertTrue(allVowels.contains(reading), "\(reading): \(allVowels)")
        }

        for testCase in [("arigtou", "ありgとう"), ("argatou", "あrがとう")] {
            let text = compose(testCase.0)
            XCTAssertEqual(text.convertTarget, testCase.1)
            XCTAssertTrue(
                variants(of: text).contains { $0.edit.kind == .missingVowel && $0.reading == "ありがとう" })
        }
    }

    /// 母音の代わりに隣の子音キーを打った入力が その子音を母音へ置き換えて訂正されることを検証する
    func testAdjacentKeySubstitutionRestoresMistypedVowel() {
        let cases = [
            ("arigatpu", "ありがtぷ", "ありがとう"),
            ("sayonsra", "さよんsら", "さよなら"),
            ("shitsumkn", "しつmkん", "しつもん"),
        ]
        for (romaji, reading, expected) in cases {
            let text = compose(romaji)
            XCTAssertEqual(text.convertTarget, reading, romaji)
            let found = variants(of: text)
            XCTAssertTrue(
                found.contains { $0.edit.kind == .adjacentKey && $0.reading == expected },
                "\(romaji): \(found.map(\.reading))")
            for variant in found {
                XCTAssertFalse(variant.reading.contains { $0.isASCII && $0.isLetter }, "\(romaji) -> \(variant.reading)")
            }
        }
    }

    /// ん を打ち忘れて にゃ にゅ にょ になった入力に ん を補う訂正が提示されることを検証する
    func testMissingNInsertionRestoresNBeforeYaRow() {
        let cases = [
            ("kinyoubi", "きにょうび", "きんようび"),
            ("konyaku", "こにゃく", "こんやく"),
            ("hanyou", "はにょう", "はんよう"),
        ]
        for (romaji, reading, expected) in cases {
            let text = compose(romaji)
            XCTAssertEqual(text.convertTarget, reading, romaji)
            XCTAssertTrue(
                variants(of: text).contains { $0.edit.kind == .missingN && $0.reading == expected },
                "\(romaji): \(variants(of: text).map(\.reading))")
        }
    }

    /// 最良の訂正から1編集分のペナルティ以上離れた訂正が除かれることを検証する
    func testCompetitiveKeepsOnlyCorrectionsNearTheBest() {
        let best = 38.2
        let values = [best, best - TypoCorrector.competitiveMargin + 0.1, best - TypoCorrector.competitiveMargin, 13.1]
        XCTAssertEqual(TypoCorrector.competitive(values, adjustedValue: { $0 }), Array(values.prefix(2)))
        XCTAssertTrue(TypoCorrector.competitive([Double](), adjustedValue: { $0 }).isEmpty)
    }

    /// 読みに残った英字だけを削除する訂正が先頭に提示されることを検証する
    ///
    /// 入れ替えによる訂正は削除の後ろに回り どの候補にも半角英字は残らない
    func testStrayRomajiDeletionRemovesOnlyTheLetterLeftInTheReading() {
        XCTAssertEqual(compose("arigaqtou").convertTarget, "ありがqとう")
        let stray = variants(of: compose("arigaqtou"))
        XCTAssertEqual(stray.first?.reading, "ありがとう")
        XCTAssertEqual(stray.first?.edit.kind, .strayRomaji)

        let swap = variants(of: compose("arigtaou"))
        XCTAssertEqual(swap.first?.edit.kind, .strayRomaji)
        XCTAssertTrue(swap.contains { $0.edit.kind == .adjacentSwap && $0.reading == "ありがとう" })

        // トリガーを消せない編集は提示せず 全候補でトリガーが消える
        let residual = variants(of: compose("shitsumkon"))
        XCTAssertEqual(residual.first?.reading, "しつこん")
        XCTAssertFalse(residual.contains { $0.edit.kind == .adjacentSwap })
        for variant in residual {
            XCTAssertTrue(TypoCorrector.triggers(in: variant.reading).isEmpty, variant.reading)
        }

        for romaji in ["argatou", "arigtou", "arigtaou", "arigaqtou", "shitsumkon"] {
            for variant in variants(of: compose(romaji)) {
                XCTAssertFalse(variant.reading.contains { $0.isASCII && $0.isLetter }, "\(romaji) -> \(variant.reading)")
            }
        }

        // 末尾の残留ローマ字は文節区切り付きで削除すると直前の n が ん へ確定する
        let trailing = compose("nihons", separator: true)
        XCTAssertTrue(
            variants(of: trailing, allowsTrailingRomaji: true)
                .contains { $0.reading == "にほん" && $0.edit.kind == .strayRomaji })
    }

    /// トリガーが無い入力では、母音の入れ替わりを許可しない限り訂正候補が生成されないことを検証する
    func testNoTriggerYieldsNoVariant() {
        let text = compose("shippaishita")
        XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget).isEmpty)
        XCTAssertTrue(TypoCorrector.variants(of: text, triggers: []).isEmpty)
    }

    // MARK: - 母音の入れ替わり

    /// 母音の入れ替わりを許可した場合の訂正案を返す
    private func transpositionReadings(of romaji: String) -> [String] {
        TypoCorrector.variants(
            of: compose(romaji), triggers: [], allowsTriggerlessVowelTransposition: true
        ).map(\.reading)
    }

    /// 子音に続く2母音の入れ替わりが戻され、読みの末尾に近い箇所から並ぶことを検証する
    func testVowelTranspositionRestoresSwappedVowelsNearestEndFirst() {
        let found = TypoCorrector.variants(
            of: compose("yorosikuonegiasimasu"), triggers: [], allowsTriggerlessVowelTransposition: true)
        XCTAssertEqual(found.first?.reading, "よろしくおねがいします")
        XCTAssertEqual(found.first?.edit.kind, .vowelTransposition)
        let transpositions = found.filter { $0.edit.kind == .vowelTransposition }
        XCTAssertTrue(transpositions.allSatisfy { $0.editCount == 1 })
        XCTAssertEqual(transpositionReadings(of: "gosasyuukudasia").first, "ごさしゅうください")
    }

    /// 入れ替えの対象外となる並びと、上限・重複の扱いを検証する
    ///
    /// 子音の無い母音の並び、[x] [l] の後の母音、除外する母音の並び (ou / ei)、凍結された読みは対象外とする
    func testVowelTranspositionSkipsExcludedSitesAndCapsSites() {
        XCTAssertTrue(transpositionReadings(of: "aiueo").isEmpty)
        XCTAssertTrue(transpositionReadings(of: "xai").isEmpty)
        XCTAssertTrue(transpositionReadings(of: "kou").isEmpty)
        XCTAssertTrue(transpositionReadings(of: "sei").isEmpty)
        XCTAssertTrue(
            TypoCorrector.variants(
                of: readingInput("ぎあ"), triggers: [], allowsTriggerlessVowelTransposition: true
            ).isEmpty)
        XCTAssertEqual(
            transpositionReadings(of: "kaikaikaikaikaikai").count, TypoCorrector.maxTriggerlessTranspositionSites)
        // トリガーのある読みでは、許可されていても母音の入れ替わりを試さない
        let triggered = compose("shipppaikudasia")
        let triggers = TypoCorrector.triggers(in: triggered.convertTarget)
        XCTAssertFalse(triggers.isEmpty)
        XCTAssertFalse(
            TypoCorrector.variants(of: triggered, triggers: triggers, allowsTriggerlessVowelTransposition: true)
                .contains { $0.edit.kind == .vowelTransposition })
    }

    /// サジェストでは、母音の入れ替わりを読みの末尾に最も近い1箇所だけで試すことを検証する
    ///
    /// その箇所の案を採用しなくても前の箇所へは戻らず、3文字未満の読みでは試さない
    func testSuggestionTranspositionTriesOnlyTheNearestSite() {
        func suggestReadings(_ romaji: String) -> [String] {
            TypoCorrector.variants(
                of: compose(romaji), triggers: [], allowsTriggerlessVowelTransposition: true, isSuggest: true
            ).map(\.reading)
        }
        XCTAssertEqual(suggestReadings("sitekudasia"), ["してください"])
        XCTAssertEqual(suggestReadings("yorosikuonegiasimasu"), ["よろしくおねがいします"])
        // 末尾の [shia] を入れ替えると読みの文字数が変わる (しあ → しゃい) ため、前の [kai] の箇所へは戻らない
        XCTAssertTrue(transpositionReadings(of: "kaishia").contains("きあしあ"))
        XCTAssertTrue(suggestReadings("kaishia").isEmpty)
        XCTAssertEqual(transpositionReadings(of: "gia"), ["がい"])
        XCTAssertTrue(suggestReadings("gia").isEmpty)
    }

    /// 訂正候補が編集種別と位置で優先順位付けされ上限3件に制限されることを検証する
    ///
    /// 全並びをまとめて縮約する collapsedRepeats を先頭に置き その後に左からの連打削除が続く
    func testVariantsArePrioritizedByEditKindThenPositionAndCappedAtThree() {
        let text = compose("arigaqtoushipppaigakkkoumottto")
        let found = variants(of: text)
        XCTAssertEqual(found.count, TypoCorrector.maxVariants)
        XCTAssertEqual(found.map(\.edit.kind), [.collapsedRepeats, .repeatedKey, .repeatedKey])
        XCTAssertEqual(
            found.map(\.reading),
            [
                "ありがqとうしっぱいがっこうもっと",
                "ありがqとうしっぱいがっっこうもっっと",
                "ありがqとうしっっぱいがっこうもっっと",
            ])
        XCTAssertEqual(found.first?.editCount, 3)

        let mixed = variants(of: compose("shipppaiarigaqtou"))
        let kinds = mixed.map(\.edit.kind)
        XCTAssertEqual(kinds.first, .repeatedKey)
        if let strayIndex = kinds.firstIndex(of: .strayRomaji),
            let swapIndex = kinds.firstIndex(of: .adjacentSwap)
        {
            XCTAssertLessThan(strayIndex, swapIndex)
        }
    }

    /// 訂正後の組成テキストが各要素の元の入力スタイルを保つことを検証する
    func testVariantsKeepTheOriginalInputStyleOfEachElement() {
        let text = compose("shipppaishita")
        let variant = variants(of: text).first
        XCTAssertEqual(variant?.composingText.input.count, text.input.count - 1)
        XCTAssertTrue(variant?.composingText.input.allSatisfy { $0.inputStyle == Self.mappedStyle } ?? false)
        XCTAssertTrue(variant?.composingText.isAtEndIndex ?? false)
    }

    /// 直接入力の要素が訂正で削除も入れ替えもされないことを検証する
    func testDirectInputElementsAreNeverEdited() {
        var text = ComposingText()
        text.insertAtCursorPosition("shi".map { .init(piece: .character($0), inputStyle: Self.mappedStyle) })
        text.insertAtCursorPosition("っっ", inputStyle: .direct)
        text.insertAtCursorPosition("pai".map { .init(piece: .character($0), inputStyle: Self.mappedStyle) })
        XCTAssertEqual(text.convertTarget, "しっっぱい")
        XCTAssertFalse(TypoCorrector.triggers(in: text.convertTarget).isEmpty)
        XCTAssertTrue(variants(of: text).isEmpty)
    }

    /// 訂正によって文節区切りの要素が増減しないことを検証する
    func testCompositionSeparatorsAreNeverEdited() {
        var text = ComposingText()
        let separator = ComposingText.InputElement(piece: .compositionSeparator, inputStyle: Self.mappedStyle)
        text.insertAtCursorPosition("shippp".map { .init(piece: .character($0), inputStyle: Self.mappedStyle) })
        text.insertAtCursorPosition([separator, separator])
        text.insertAtCursorPosition("aishita".map { .init(piece: .character($0), inputStyle: Self.mappedStyle) })
        text.insertAtCursorPosition([separator])
        let separatorCount = text.input.filter { $0.piece == .compositionSeparator }.count
        let found = variants(of: text)
        XCTAssertFalse(found.isEmpty)
        for variant in found {
            XCTAssertEqual(
                variant.composingText.input.filter { $0.piece == .compositionSeparator }.count,
                separatorCount)
        }
    }

    /// 凍結された [に][ゃ/ゅ/ょ] でも撥音補完が働くことを検証する
    func testFrozenMissingNReplacesFrozenNiAndSmallKana() {
        for (reading, expected) in [("きにょうび", "きんようび"), ("こにゃく", "こんやく"), ("はにゅう", "はんゆう")] {
            let frozen = readingInput(reading)
            XCTAssertTrue(
                variants(of: frozen).contains { $0.reading == expected && $0.edit.kind == .missingN },
                "\(reading): \(variants(of: frozen).map(\.reading))")
        }

        var direct = ComposingText()
        direct.insertAtCursorPosition("きにょうび", inputStyle: .direct)
        XCTAssertTrue(variants(of: direct).isEmpty)
    }

    // MARK: - 母音と子音の入れ替わり

    /// 残留ローマ字の手前の母音キーを入れ替えてかなを復元することを検証する
    ///
    /// 後ろが [x] の [masuax] では入れ替えず、[okshii] では残留英字の削除と同じ枠を共有して隣接キー置換が押し出されない
    ///
    /// 末尾の残留英字は、別のトリガー ([っあ]) があってもサジェストでは入れ替えない
    func testAdjacentSwapRestoresSwappedVowelAndSharesStraySlot() {
        let swapped = variants(of: compose("desuak"), allowsTrailingRomaji: true)
        XCTAssertTrue(
            swapped.contains { $0.reading == "ですか" && $0.edit.kind == .adjacentSwap })

        let excluded = variants(of: compose("masuax"), allowsTrailingRomaji: true)
        XCTAssertFalse(excluded.contains { $0.edit.kind == .adjacentSwap })

        let shared = variants(of: compose("okshii"))
        XCTAssertTrue(shared.contains { $0.reading == "こしい" && $0.edit.kind == .adjacentSwap })
        XCTAssertTrue(shared.contains { $0.reading == "おいしい" && $0.edit.kind == .adjacentKey })

        let suggestedTrailing = variants(of: compose("maxtuak", separator: false))
        XCTAssertFalse(suggestedTrailing.contains { $0.reading == "まっか" })
        let convertedTrailing = variants(of: compose("maxtuak"), allowsTrailingRomaji: true)
        XCTAssertTrue(convertedTrailing.contains { $0.reading == "まっか" && $0.edit.kind == .adjacentSwap })
    }

    // MARK: - な行の前の「ん」の抜け

    /// な行のかなの前に抜けた [ん] を補う訂正案を通常変換だけで返すことを検証する
    ///
    /// サジェストでは [ん] の抜けを試さない
    func testMissingNBeforeNaRowRestoresNBeforeNaRow() {
        let found = TypoCorrector.variants(
            of: compose("konichiha"), triggers: [], allowsTriggerlessVowelTransposition: true)
        XCTAssertTrue(
            found.contains { $0.reading == "こんにちは" && $0.edit.kind == .missingNBeforeNaRow })

        let suggested = TypoCorrector.variants(
            of: compose("konichiha"), triggers: [], allowsTriggerlessVowelTransposition: true,
            isSuggest: true)
        XCTAssertFalse(suggested.contains { $0.edit.kind == .missingNBeforeNaRow })
    }

    /// な行の前の [ん] 補完が直前が [っ] の箇所を飛ばし、上限で打ち切ることを検証する
    func testMissingNBeforeNaRowSkipsExcludedSitesAndCapsSites() {
        let excluded = TypoCorrector.variants(
            of: compose("axtuna"), triggers: [], allowsTriggerlessVowelTransposition: true)
        XCTAssertFalse(excluded.contains { $0.edit.kind == .missingNBeforeNaRow })

        let capped = TypoCorrector.variants(
            of: compose("kananinanone"), triggers: [], allowsTriggerlessVowelTransposition: true)
        XCTAssertEqual(
            capped.filter { $0.edit.kind == .missingNBeforeNaRow }.count,
            TypoCorrector.maxMissingNBeforeNaRowSites)
    }

    // MARK: - 拗音にならない小書きかな

    /// 拗音にならない小書きかなのキーを隣の子音キーへ置き換える訂正案を検証する
    ///
    /// サジェストでも返し、外来音の [texi] [fuxairu] と同母音の [jaxane] は対象外とする
    func testSmallKanaKeyRestoresSmallKanaVowelAndSkipsForeignSounds() {
        let found = TypoCorrector.variants(
            of: compose("goxaimasu"), triggers: [], allowsTriggerlessVowelTransposition: true)
        XCTAssertEqual(found.first?.reading, "ございます")
        XCTAssertEqual(found.first?.edit.kind, .smallKanaKey)

        let suggested = TypoCorrector.variants(
            of: compose("goxaimasu"), triggers: [], allowsTriggerlessVowelTransposition: true,
            isSuggest: true)
        XCTAssertTrue(
            suggested.contains { $0.reading == "ございます" && $0.edit.kind == .smallKanaKey })

        let afterSingleN = TypoCorrector.variants(
            of: compose("kanlei"), triggers: [], allowsTriggerlessVowelTransposition: true)
        XCTAssertTrue(
            afterSingleN.contains { $0.reading == "かんけい" && $0.edit.kind == .smallKanaKey })

        for romaji in ["texi", "fuxairu", "jaxane"] {
            let excluded = TypoCorrector.variants(
                of: compose(romaji), triggers: [], allowsTriggerlessVowelTransposition: true)
            XCTAssertFalse(excluded.contains { $0.edit.kind == .smallKanaKey }, romaji)
        }
    }

    /// 小書きかなの置き換えの箇所数の上限と、トリガーがある読みでの残り枠の扱いを検証する
    ///
    /// 通常変換は [maxVariants] 箇所、サジェストは末尾に最も近い1箇所だけを試す
    func testSmallKanaKeyCapsSitesAndFillsRemainingSlots() {
        func sites(isSuggest: Bool) -> Set<Int> {
            Set(TypoCorrector.variants(
                of: compose("goxaigoxaigoxaigoxai", separator: !isSuggest), triggers: [], isSuggest: isSuggest
            ).filter { $0.edit.kind == .smallKanaKey }.map(\.edit.position))
        }
        XCTAssertEqual(sites(isSuggest: false).count, TypoCorrector.maxVariants)
        XCTAssertEqual(sites(isSuggest: true).count, 1)

        let withTrigger = variants(of: compose("goxaimaxtua"))
        XCTAssertTrue(withTrigger.contains { $0.edit.kind == .adjacentSwap })
        XCTAssertTrue(withTrigger.contains { $0.reading == "ございまっあ" && $0.edit.kind == .smallKanaKey })

        func sitesWithTrigger(isSuggest: Bool) -> Set<Int> {
            let text = compose("goxaigoxaimotttoda", separator: !isSuggest)
            return Set(TypoCorrector.variants(
                of: text, triggers: TypoCorrector.triggers(in: text.convertTarget), isSuggest: isSuggest
            ).filter { $0.edit.kind == .smallKanaKey }.map(\.edit.position))
        }
        // っっ のトリガーが1枠を使い、通常変換は残り2枠、サジェストは1箇所だけ
        XCTAssertEqual(sitesWithTrigger(isSuggest: false).count, 2)
        XCTAssertEqual(sitesWithTrigger(isSuggest: true).count, 1)
    }

    // MARK: - 表示条件

    /// 表示条件が編集数に応じたペナルティを減算して判定されることを検証する
    func testOfferConditionSubtractsThePenaltyPerEdit() {
        let penalty = Double(TypoCorrector.typoEditPenalty)
        XCTAssertTrue(
            TypoCorrector.shouldOffer(variantValue: -10, baselineValue: -10 - penalty, editCount: 1, kind: .repeatedKey))
        XCTAssertFalse(
            TypoCorrector.shouldOffer(
                variantValue: -10, baselineValue: -10 - penalty + 0.5, editCount: 1, kind: .repeatedKey))
        XCTAssertFalse(
            TypoCorrector.shouldOffer(variantValue: -10, baselineValue: -10 - penalty, editCount: 2, kind: .repeatedKey))

        let transposition = Double(TypoCorrector.triggerlessTranspositionPenalty)
        XCTAssertEqual(TypoCorrector.penalty(editCount: 1, kind: .vowelTransposition), transposition)
        XCTAssertTrue(
            TypoCorrector.shouldOffer(
                variantValue: -10, baselineValue: -10 - transposition, editCount: 1, kind: .vowelTransposition))
        XCTAssertFalse(
            TypoCorrector.shouldOffer(
                variantValue: -10, baselineValue: -10 - transposition + 0.5, editCount: 1, kind: .vowelTransposition))

        XCTAssertEqual(TypoCorrector.penalty(editCount: 1, kind: .missingNBeforeNaRow), penalty)
        XCTAssertEqual(TypoCorrector.penalty(editCount: 1, kind: .smallKanaKey), penalty)
    }

    /// 完全な訂正が提示される場合はトリガーが残る部分的な訂正が除かれることを検証する
    func testPreferringCompleteDropsPartialCorrectionsWhenACompleteOneExists() {
        let partials = ["ちゃゃっっっと", "ちゃゃゃっっと"]
        XCTAssertEqual(
            TypoCorrector.preferringComplete(["ちゃゃっっっと", "ちゃっと"], reading: { $0 }), ["ちゃっと"])
        XCTAssertEqual(TypoCorrector.preferringComplete(partials, reading: { $0 }), partials)
        XCTAssertTrue(TypoCorrector.preferringComplete([String](), reading: { $0 }).isEmpty)
        XCTAssertEqual(
            TypoCorrector.preferringComplete(["ありがt", "ありがと"], allowsTrailingRomaji: true, reading: { $0 }),
            ["ありがと"])
    }

    /// 読み全体を覆わない候補を除外して完全一致する候補を選ぶことを検証する
    func testBestExactMatchIgnoresCandidatesThatDoNotCoverTheWholeReading() {
        func candidate(_ text: String, ruby: String, value: PValue) -> Candidate {
            Candidate(
                text: text, value: value, composingCount: .surfaceCount(ruby.count),
                lastMid: MIDData.一般.mid,
                data: [.init(word: text, ruby: ruby, cid: CIDData.一般名詞.cid, mid: MIDData.一般.mid, value: value)])
        }
        let result = [candidate("失敗", ruby: "シッパイ", value: -5), candidate("失敗した", ruby: "シッパイシタ", value: -9)]
        XCTAssertEqual(TypoCorrector.bestExactMatch(in: result, readingLength: 6)?.text, "失敗した")
        XCTAssertNil(TypoCorrector.bestExactMatch(in: result, readingLength: 7))
    }

    /// 訂正用オプションが不要な変換機能を無効化することを検証する
    func testCorrectionOptionsDisableZenzaiPredictionAndSpecialCandidates() {
        let memory = FileManager.default.temporaryDirectory
        let base = ConvertRequestOptions(
            N_best: 9, requireJapanesePrediction: .manualMix, requireEnglishPrediction: .disabled,
            keyboardLanguage: .none, learningType: .inputAndOutput, memoryDirectoryURL: memory,
            sharedContainerURL: memory, textReplacer: .empty,
            specialCandidateProviders: [CalendarSpecialCandidateProvider()],
            typoCorrectionMode: .disabled, metadata: nil)
        let options = TypoCorrector.correctionOptions(from: base)
        XCTAssertEqual(options.N_best, 1)
        XCTAssertTrue(options.specialCandidateProviders.isEmpty)
        guard case .off = options.zenzaiMode else { return XCTFail("zenzai must be off") }
        guard case .disabled = options.requireJapanesePrediction else {
            return XCTFail("prediction must be disabled")
        }
        guard case .disabled = options.typoCorrectionMode else {
            return XCTFail("classic typo correction must stay disabled")
        }
        XCTAssertEqual(options.learningType, .inputAndOutput)
    }
}
