import Foundation
import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// タイポ訂正の編集ペナルティが陽性例とトリガ付き陰性例を分離することを較正するテスト
///
/// 編集ペナルティ (1編集目12、追加編集ごと+8) を実測マージンに対して固定し
/// 陽性フィクスチャが提示され続け、トリガ付き陰性フィクスチャが抑制されることを検証する
final class TypoCorrectionCalibrationTests: XCTestCase {
    /// この較正テスト専用の入力スタイル名
    ///
    /// [InputStyleManager.registerInputStyle] へ登録するテーブル名として使う
    private static let tableName = "typo-correction-calibration-tests"

    /// 提示され続けるべき陽性フィクスチャの組を固定する
    ///
    /// 各要素は (タイポ入力, 期待する訂正後の表記) の組である
    /// いずれも訂正候補が提示され、表記が期待値と一致することを検証する
    private static let positiveFixtures: [(input: String, expected: String)] = [
        ("kittto", "きっと"),
        ("yatttaーーーman", "ヤッターマン"),
        ("arigatpu", "ありがとう"),
        ("kinyoubi", "金曜日"),
    ]

    /// 最良の訂正に2編集を要する入力の集合
    ///
    /// [positiveFixtures] の部分集合であり、訂正の編集数が2であることを検証する
    private static let multiEditFixtures = ["yatttaーーーman"]

    /// トリガを持たない通常の読みの集合
    ///
    /// タイポ訂正のトリガが発生せず、訂正候補の変種も生成されないことを検証する
    private static let negativeNoTriggerFixtures = ["わたしはがくせいです", "ありがとうございます"]
    /// トリガを持つが訂正がペナルティを下回る入力の集合
    ///
    /// 訂正候補は生成されるが、実測マージンが編集ペナルティを下回るため
    /// 提示されないことを検証する
    private static let triggeredNegativeFixtures = ["うんん"]
    /// トリガを持つが訂正がペナルティを下回る、ローマ字入力の集合
    ///
    /// ん を補う訂正 (missingN) は入力側の [n][y] の並びを必要とするため、読みではなくローマ字で組成する
    private static let triggeredNegativeRomajiFixtures = ["kinyuu"]

    /// 較正テストで使用する入力スタイルを登録する
    ///
    /// 解決された [compositionSeparatorTable] と [romajiTable] を
    /// [tableName] の名前で [InputStyleManager] へ登録する
    override class func setUp() {
        super.setUp()
        InputStyleManager.registerInputStyle(
            table: InputTable(
                tables: [compositionSeparatorTable, romajiTable], order: .lastInputWins),
            for: tableName)
    }

    /// 較正テストが使うマップ済み入力スタイル
    ///
    /// [tableName] を参照する [InputStyle] を返す
    private static var mappedStyle: InputStyle { .mapped(id: .tableName(tableName)) }

    /// azooKey の辞書ディレクトリの URL
    ///
    /// このテストファイルの位置から3階層上り、azooKey_dictionary_storage 配下の
    /// Dictionary ディレクトリを組み立てる
    private static var dictionaryURL: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("azooKey_dictionary_storage/Dictionary", isDirectory: true)
    }

    /// 入力文字列または読み文字列を組成テキストへ変換する
    ///
    /// 各文字を [mappedStyle] で挿入した後、末尾に合成区切りを挿入する
    ///
    /// - Parameter input: 変換対象の入力文字列
    /// - Returns: 組み立てた [ComposingText]
    private func compose(_ input: String) -> ComposingText {
        var text = ComposingText()
        for character in input {
            text.insertAtCursorPosition([
                .init(piece: .character(character), inputStyle: Self.mappedStyle)
            ])
        }
        text.insertAtCursorPosition([
            .init(piece: .compositionSeparator, inputStyle: Self.mappedStyle)
        ])
        return text
    }

    /// 入力テキストに対する最良の完全一致候補を返す
    ///
    /// 直前の組成を停止してから候補を要求し、読み長と rubyCount が一致する先頭の候補を選ぶ
    ///
    /// - Parameters:
    ///   - text: 候補を要求する組成テキスト
    ///   - converter: 候補生成に使う変換器
    ///   - options: 変換要求オプション
    /// - Returns: 最良の完全一致候補 一致する候補がなければ nil
    private func bestExact(
        _ text: ComposingText,
        converter: KanaKanjiConverter,
        options: ConvertRequestOptions
    ) -> Candidate? {
        converter.stopComposition()
        return TypoCorrector.bestExactMatch(
            in: converter.requestCandidates(text, options: options).mainResults,
            readingLength: text.convertTarget.count)
    }

    /// ペナルティ適用後のスコアが最大になる訂正候補を返す
    ///
    /// [TypoCorrector.variants] が生成した変種のそれぞれについて [bestExact] の候補を求め
    /// 候補値から [TypoCorrector.penalty] を引いたスコアが最大のものを選ぶ
    ///
    /// - Parameters:
    ///   - text: 候補を要求する組成テキスト
    ///   - converter: 候補生成に使う変換器
    ///   - options: 変換要求オプション
    ///   - allowsTrailingRomaji: 読み末尾の残留ローマ字もトリガーとみなすか
    ///   - allowsTriggerlessVowelTransposition: トリガーが無い時に母音の入れ替わりと [ん] の抜けを試すか
    ///   - isSuggest: サジェストの条件 (母音の入れ替わりは末尾の1箇所、ペナルティは [TypoCorrector.typoEditPenalty]) で評価するか
    ///   - kind: 指定した場合は、この種別の訂正案だけから選ぶ
    /// - Returns: 最良の訂正候補とその編集数 候補がなければ nil
    private func bestCorrection(
        _ text: ComposingText,
        converter: KanaKanjiConverter,
        options: ConvertRequestOptions,
        allowsTrailingRomaji: Bool = false,
        allowsTriggerlessVowelTransposition: Bool = false,
        isSuggest: Bool = false,
        kind: TypoCorrector.EditKind? = nil
    ) -> (candidate: Candidate, editCount: Int, kind: TypoCorrector.EditKind)? {
        let variants = TypoCorrector.variants(
            of: text,
            triggers: TypoCorrector.triggers(in: text.convertTarget, allowsTrailingRomaji: allowsTrailingRomaji),
            allowsTrailingRomaji: allowsTrailingRomaji,
            allowsTriggerlessVowelTransposition: allowsTriggerlessVowelTransposition, isSuggest: isSuggest)
        var best: (candidate: Candidate, editCount: Int, kind: TypoCorrector.EditKind)?
        var bestScore: Double?
        for variant in variants where kind == nil || variant.edit.kind == kind {
            guard let candidate = self.bestExact(
                variant.composingText, converter: converter, options: options)
            else { continue }
            let score = Double(candidate.value)
                - TypoCorrector.penalty(editCount: variant.editCount, kind: variant.edit.kind, isSuggest: isSuggest)
            if let current = bestScore, score <= current { continue }
            bestScore = score
            best = (candidate, variant.editCount, variant.edit.kind)
        }
        return best
    }

    /// 較正に使う変換器と変換要求オプションを用意する
    ///
    /// 学習を無効にし、一時ディレクトリを記憶領域として使う
    ///
    /// - Parameter memory: 学習データの保存先として渡す一時ディレクトリ
    /// - Returns: 変換器と、誤字の訂正の評価と同じ条件の変換要求オプション
    private func makeConverter(memory: URL) -> (KanaKanjiConverter, ConvertRequestOptions) {
        let converter = KanaKanjiConverter(dictionaryURL: Self.dictionaryURL)
        let base = ConvertRequestOptions(
            N_best: 9, requireJapanesePrediction: .manualMix, requireEnglishPrediction: .disabled,
            keyboardLanguage: .none, fullWidthRomanCandidate: true, learningType: .nothing,
            memoryDirectoryURL: memory, sharedContainerURL: memory, textReplacer: .empty,
            specialCandidateProviders: [CalendarSpecialCandidateProvider()],
            typoCorrectionMode: .disabled, metadata: nil)
        return (converter, TypoCorrector.correctionOptions(from: base))
    }

    /// 編集ペナルティが陽性例とトリガ付き陰性例を分離することを検証する
    ///
    /// 陽性フィクスチャは提示され、トリガを持たない陰性フィクスチャは変種を生成せず
    /// トリガ付き陰性フィクスチャはペナルティにより抑制されることを確かめる
    ///
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    func testTypoEditPenaltySeparatesPositiveAndTriggeredNegativeFixtures() throws {
        // 実測境界 最小の単一編集陽性マージンは 15.611 (kittto) トリガ付き
        // 陰性の うんん のマージンは 10.644 (編集数1 ペナルティ12を下回る) ペナルティは1編集目12
        // に追加編集ごと8を加算する (2編集では20) 複数編集の陽性 yatttaーーーman
        // マージン 34.754 konnnnnnnixyaxyaku マージン 63.488 suーーpaーーー マージン 23.477 はいずれも
        // 編集数2で選択され提示され続ける 最良の変種はペナルティ適用後のスコアで選ばれ
        // 本番と一致する うんんうんん ふーーんふーーん
        // 隣接キー (adjacentKey) の実測マージンは arigatpu 44.543 sayonsra 50.153 shitsumkn 53.559
        // ん の補完 (missingN) は kinyoubi 28.364 konyaku 22.825 hanyou 14.478 で、いずれもペナルティ12を上回る
        // 正しい語が基準になる kinyuu (記入→金融 1.461) kanyuu (加入→勧誘 -1.716) shinyou (屎尿→信用 3.629) は下回る
        // うんんふーーん の変種ごとのプローブでは編集数1の変種のみが生成され (最良マージン 21.512 13.543
        // 12.605 はいずれも提示) 提示されない2編集の変種はフィクスチャとして固定できない
        guard FileManager.default.isReadableFile(
            atPath: Self.dictionaryURL.appendingPathComponent("louds/charID.chid").path)
        else { throw XCTSkip("azooKey_dictionary_storage is not checked out") }

        let memory = FileManager.default.temporaryDirectory.appendingPathComponent(
            "typo-calibration-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: memory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: memory) }

        let (converter, options) = makeConverter(memory: memory)
        XCTAssertGreaterThan(TypoCorrector.typoEditPenalty, 0)

        for fixture in Self.positiveFixtures {
            let text = compose(fixture.input)
            let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), fixture.input)
            let corrected = try XCTUnwrap(bestCorrection(text, converter: converter, options: options), fixture.input)
            XCTAssertEqual(corrected.candidate.text, fixture.expected, fixture.input)
            if Self.multiEditFixtures.contains(fixture.input) {
                XCTAssertEqual(corrected.editCount, 2, fixture.input)
            }
            XCTAssertTrue(
                TypoCorrector.shouldOffer(
                    variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                    editCount: corrected.editCount, kind: corrected.kind),
                fixture.input)
        }

        for reading in Self.negativeNoTriggerFixtures {
            let text = compose(reading)
            XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget).isEmpty, reading)
            XCTAssertTrue(
                TypoCorrector.variants(
                    of: text, triggers: TypoCorrector.triggers(in: text.convertTarget)).isEmpty,
                reading)
        }

        let triggeredNegatives =
            Self.triggeredNegativeFixtures.map { ($0, compose($0)) }
            + Self.triggeredNegativeRomajiFixtures.map { ($0, compose($0)) }
        for (reading, text) in triggeredNegatives {
            XCTAssertFalse(TypoCorrector.triggers(in: text.convertTarget).isEmpty, reading)
            let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), reading)
            let corrected = try XCTUnwrap(bestCorrection(text, converter: converter, options: options), reading)
            let margin = Double(corrected.candidate.value) - Double(baseline.value)
            XCTAssertLessThan(
                margin, TypoCorrector.penalty(editCount: corrected.editCount, kind: corrected.kind), reading)
            XCTAssertFalse(
                TypoCorrector.shouldOffer(
                    variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                    editCount: corrected.editCount, kind: corrected.kind),
                reading)
        }
    }

    /// 母音の入れ替わりのペナルティが、誤字の入力と正しい語の入力を分離することを検証する
    ///
    /// 誤字の入力は訂正が提示され、正しい語の入力は訂正案が無いか、ペナルティにより抑制されることを確かめる
    ///
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    func testVowelTranspositionPenaltySeparatesTyposFromValidWords() throws {
        guard FileManager.default.isReadableFile(
            atPath: Self.dictionaryURL.appendingPathComponent("louds/charID.chid").path)
        else { throw XCTSkip("azooKey_dictionary_storage is not checked out") }

        let memory = FileManager.default.temporaryDirectory.appendingPathComponent(
            "typo-transposition-calibration-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: memory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: memory) }
        let (converter, options) = makeConverter(memory: memory)

        // 実測のスコア差 (訂正案 − 元の読み): yorosikuonegiasimasu +57.28、gosasyuukudasia +10.31
        // 正しい語の入力: gia +2.53 (外)、taoru +0.07、aria -0.12、kiai -1.21、kao -2.97、mieru -3.11、hairu -4.57、piano -5.03
        // shiai と shiawase は、shia を shai へ入れ替えると読みの文字数が変わる (しあ → しゃい) ため訂正案が出ない
        // ごさしゅう は学習なしの辞書順で「ごサ終」が先頭になるため、入れ替わりを戻した「ください」の部分だけを照合する
        let positives: [(input: String, expectedSuffix: String)] = [
            ("yorosikuonegiasimasu", "よろしくお願いします"),
            ("gosasyuukudasia", "ください"),
        ]
        for fixture in positives {
            let text = compose(fixture.input)
            XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget).isEmpty, fixture.input)
            let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), fixture.input)
            let corrected = try XCTUnwrap(
                bestCorrection(text, converter: converter, options: options, allowsTriggerlessVowelTransposition: true),
                fixture.input)
            XCTAssertTrue(corrected.candidate.text.hasSuffix(fixture.expectedSuffix), fixture.input)
            XCTAssertEqual(corrected.kind, .vowelTransposition, fixture.input)
            XCTAssertTrue(
                TypoCorrector.shouldOffer(
                    variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                    editCount: corrected.editCount, kind: corrected.kind),
                fixture.input)
        }

        let negatives = ["gia", "taoru", "aria", "kiai", "kao", "mieru", "hairu", "piano", "shiai", "shiawase"]
        for input in negatives {
            let text = compose(input)
            XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget).isEmpty, input)
            guard let corrected = bestCorrection(
                text, converter: converter, options: options, allowsTriggerlessVowelTransposition: true)
            else { continue }
            let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), input)
            XCTAssertFalse(
                TypoCorrector.shouldOffer(
                    variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                    editCount: corrected.editCount, kind: corrected.kind),
                input)
        }
    }

    /// サジェストの母音の入れ替わりのペナルティが、入力途中の誤字と、打鍵途中の正しい語を分離することを検証する
    ///
    /// サジェストは末尾の1箇所だけを試し、ペナルティは通常の [TypoCorrector.typoEditPenalty] を使う
    ///
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    func testSuggestionTranspositionPenaltySeparatesTyposFromWordsBeingTyped() throws {
        guard FileManager.default.isReadableFile(
            atPath: Self.dictionaryURL.appendingPathComponent("louds/charID.chid").path)
        else { throw XCTSkip("azooKey_dictionary_storage is not checked out") }

        let memory = FileManager.default.temporaryDirectory.appendingPathComponent(
            "typo-suggest-transposition-calibration-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: memory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: memory) }
        let (converter, options) = makeConverter(memory: memory)

        // 実測のスコア差 (訂正案 − 元の読み): onegia +23.52、sitekudasia +16.08、kitekudasia +14.66、tiahen +14.30
        // 打鍵途中の正しい語: kaigiwosia (会議を試合 の途中 → 会議を再) +11.18、pian (ピアノ の途中 → パイン) +8.36
        let positives = ["onegia", "sitekudasia", "kitekudasia", "tiahen"]
        let negatives = ["kaigiwosia", "pian"]
        for input in positives + negatives {
            let text = compose(input)
            XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget).isEmpty, input)
            let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), input)
            let corrected = try XCTUnwrap(
                bestCorrection(
                    text, converter: converter, options: options,
                    allowsTriggerlessVowelTransposition: true, isSuggest: true),
                input)
            XCTAssertEqual(corrected.kind, .vowelTransposition, input)
            XCTAssertEqual(
                TypoCorrector.shouldOffer(
                    variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                    editCount: corrected.editCount, kind: corrected.kind, isSuggest: true),
                positives.contains(input), input)
        }
    }

    /// 較正用の一時領域と変換器を用意して検証処理を実行する
    ///
    /// - Parameter body: 変換器と変換要求オプションを受け取る検証処理
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    private func withCalibrationConverter(
        _ body: (KanaKanjiConverter, ConvertRequestOptions) throws -> Void
    ) throws {
        guard FileManager.default.isReadableFile(
            atPath: Self.dictionaryURL.appendingPathComponent("louds/charID.chid").path)
        else { throw XCTSkip("azooKey_dictionary_storage is not checked out") }

        let memory = FileManager.default.temporaryDirectory.appendingPathComponent(
            "typo-calibration-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: memory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: memory) }

        let (converter, options) = makeConverter(memory: memory)
        try body(converter, options)
    }

    /// 母音キーと残留子音キーの入れ替わりの較正が、誤字の訂正をペナルティを上回って提示することを検証する
    ///
    /// 文中の残留英字はサジェスト、末尾の残留英字は通常変換の条件で訂正が提示されることを確かめる
    ///
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    func testVowelConsonantSwapPenaltySeparatesTyposFromValidWords() throws {
        try withCalibrationConverter { converter, options in
            // 実測のスコア差 (訂正案 − 元の読み): saukra +32.75、waatshi +31.50、desuak +30.95
            let positives: [(input: String, expected: String, allowsTrailingRomaji: Bool)] = [
                ("saukra", "桜", false),
                ("waatshi", "私", false),
                ("desuak", "ですか", true),
            ]
            for fixture in positives {
                let text = compose(fixture.input)
                let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), fixture.input)
                let isSuggest = !fixture.allowsTrailingRomaji
                let corrected = try XCTUnwrap(
                    bestCorrection(
                        text, converter: converter, options: options,
                        allowsTrailingRomaji: fixture.allowsTrailingRomaji, isSuggest: isSuggest),
                    fixture.input)
                XCTAssertEqual(corrected.candidate.text, fixture.expected, fixture.input)
                XCTAssertEqual(corrected.kind, .adjacentSwap, fixture.input)
                XCTAssertTrue(
                    TypoCorrector.shouldOffer(
                        variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                        editCount: corrected.editCount, kind: corrected.kind, isSuggest: isSuggest),
                    fixture.input)
            }
        }
    }

    /// な行の前の [ん] の抜けのペナルティが、誤字と正しい語を分離することを検証する
    ///
    /// トリガー無しの通常変換で誤字の入力は訂正が提示され、正しい語の入力はペナルティにより抑制されることを確かめる
    ///
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    func testMissingNBeforeNaRowPenaltySeparatesTyposFromValidWords() throws {
        try withCalibrationConverter { converter, options in
            // 実測のスコア差 (訂正案 − 元の読み): goanaishimasu +16.10、konichiha +15.75、zanen +12.79
            // 正しい語の入力: kona +6.08、mina +2.84、konaida -12.09
            let positives: [(input: String, expected: String)] = [
                ("goanaishimasu", "ご案内します"),
                ("konichiha", "こんにちは"),
                ("zanen", "残念"),
            ]
            for fixture in positives {
                let text = compose(fixture.input)
                XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget, allowsTrailingRomaji: true).isEmpty, fixture.input)
                let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), fixture.input)
                let corrected = try XCTUnwrap(
                    bestCorrection(
                        text, converter: converter, options: options,
                        allowsTrailingRomaji: true, allowsTriggerlessVowelTransposition: true),
                    fixture.input)
                XCTAssertEqual(corrected.candidate.text, fixture.expected, fixture.input)
                XCTAssertEqual(corrected.kind, .missingNBeforeNaRow, fixture.input)
                XCTAssertTrue(
                    TypoCorrector.shouldOffer(
                        variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                        editCount: corrected.editCount, kind: corrected.kind),
                    fixture.input)
            }

            let negatives = ["kona", "mina", "konaida"]
            for input in negatives {
                let text = compose(input)
                XCTAssertTrue(TypoCorrector.triggers(in: text.convertTarget, allowsTrailingRomaji: true).isEmpty, input)
                let corrected = try XCTUnwrap(
                    bestCorrection(
                        text, converter: converter, options: options,
                        allowsTrailingRomaji: true, allowsTriggerlessVowelTransposition: true,
                        kind: .missingNBeforeNaRow),
                    input)
                let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), input)
                XCTAssertFalse(
                    TypoCorrector.shouldOffer(
                        variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                        editCount: corrected.editCount, kind: corrected.kind),
                    input)
            }
        }
    }

    /// 拗音にならない小書きかなのペナルティが、誤字と陰性例を分離することを検証する
    ///
    /// [x] [l] による誤字の入力は訂正が提示され、スコア差が小さい入力は抑制されることを確かめる
    ///
    /// - Throws: 辞書が未チェックアウトの場合は XCTSkip を送出する
    func testSmallKanaKeyPenaltySeparatesTyposFromNegativeWords() throws {
        try withCalibrationConverter { converter, options in
            // 実測のスコア差 (訂正案 − 元の読み): arigatougoxaimasu +40.88、kanlei +30.82、tolei +27.54
            // 陰性例: kaxi +7.48 (ペナルティ12未満)
            let positives: [(input: String, expected: String)] = [
                ("arigatougoxaimasu", "ありがとうございます"),
                ("kanlei", "関係"),
                ("tolei", "時計"),
            ]
            for fixture in positives {
                let text = compose(fixture.input)
                let baseline = try XCTUnwrap(bestExact(text, converter: converter, options: options), fixture.input)
                let corrected = try XCTUnwrap(bestCorrection(text, converter: converter, options: options), fixture.input)
                XCTAssertEqual(corrected.candidate.text, fixture.expected, fixture.input)
                XCTAssertEqual(corrected.kind, .smallKanaKey, fixture.input)
                XCTAssertTrue(
                    TypoCorrector.shouldOffer(
                        variantValue: Double(corrected.candidate.value), baselineValue: Double(baseline.value),
                        editCount: corrected.editCount, kind: corrected.kind),
                    fixture.input)
            }

            let kaxi = compose("kaxi")
            let kaxiBaseline = try XCTUnwrap(bestExact(kaxi, converter: converter, options: options), "kaxi")
            let kaxiCorrected = try XCTUnwrap(bestCorrection(kaxi, converter: converter, options: options), "kaxi")
            XCTAssertEqual(kaxiCorrected.kind, .smallKanaKey, "kaxi")
            XCTAssertFalse(
                TypoCorrector.shouldOffer(
                    variantValue: Double(kaxiCorrected.candidate.value), baselineValue: Double(kaxiBaseline.value),
                    editCount: kaxiCorrected.editCount, kind: kaxiCorrected.kind),
                "kaxi")
        }
    }
}
