import Foundation
import XCTest

@testable import hazkey_server

/// 動詞の読みからCIDを推定する処理と、活用形のdicdata要素への展開を検証する
final class VerbConjugatorTests: XCTestCase {
    /// 語尾の規則ごとに推定するCIDを確認する
    ///
    /// かな1文字の読み、非動詞、カ変として保留する読みも同じ表で扱う
    func testDetectBaseCidTable() {
        let rows: [(reading: String, cid: Int?)] = [
            ("する", 583),
            ("かく", 679),
            ("かう", 802),
            ("はしる", 619),
            ("おきる", 619),
            ("たべる", 619),
            ("みる", 619),
            ("よむ", 762),
            ("はなつ", 738),
            ("しぬ", 746),
            ("あそぶ", 754),
            ("およぐ", 723),
            ("くる", nil),
            ("つくる", nil),
            ("ねこ", nil),
            ("る", 772),
        ]
        for row in rows {
            XCTAssertEqual(VerbConjugator.detectBaseCid(hiraganaReading: row.reading), row.cid, row.reading)
        }
    }

    /// はしるは直前のかながイ段のため一段と誤分類される既知の曖昧性を持つ
    ///
    /// 一段と五段の区別は読みだけでは決まらず、この推定は一段へ寄る
    func testDetectHashiru() {
        XCTAssertEqual(VerbConjugator.detectBaseCid(hiraganaReading: "はしる"), 619)
    }

    /// 推定した品詞の活用形を展開し、形態数と基本形のCIDを確認する
    ///
    /// カ変として保留した読みは単一要素へ縮退する
    func testExpandDicdataElements() {
        let rows: [(word: String, reading: String, count: Int, cid: Int)] = [
            ("走る", "はしる", 9, 619),
            ("書く", "かく", 8, 679),
            ("する", "する", 9, 583),
            ("食べる", "たべる", 9, 619),
            ("起きる", "おきる", 9, 619),
            ("読む", "よむ", 8, 762),
            ("買う", "かう", 7, 802),
        ]
        for row in rows {
            let forms = VerbConjugator.dicdataElements(word: row.word, hiraganaReading: row.reading)
            XCTAssertEqual(forms.count, row.count, row.word)
            XCTAssertTrue(
                forms.contains { $0.lcid == row.cid && $0.rcid == row.cid }, row.word)
        }

        let kuru = VerbConjugator.dicdataElements(word: "来る", hiraganaReading: "くる")
        XCTAssertEqual(kuru.count, 1)
        XCTAssertEqual(kuru.first?.lcid, 772)
        XCTAssertEqual(kuru.first?.rcid, 772)
    }

    /// 五段カ行の連用タ接続と連用形は対応するCIDと表記で展開される
    func testExpandKakuKeepsConnectionCids() throws {
        let forms = VerbConjugator.dicdataElements(word: "書く", hiraganaReading: "かく")

        let taiSetsuzoku = try XCTUnwrap(forms.first { $0.lcid == 687 })
        XCTAssertEqual(taiSetsuzoku.word, "書い")
        let renyoukei = try XCTUnwrap(forms.first { $0.lcid == 689 })
        XCTAssertEqual(renyoukei.word, "書き")
    }

    /// 全形態はMID 501と値-5を持ち、読みはカタカナになる
    func testAllFormsHaveMid501AndKatakanaRuby() {
        let forms = VerbConjugator.dicdataElements(word: "書く", hiraganaReading: "かく")
        XCTAssertFalse(forms.isEmpty)
        for form in forms {
            XCTAssertEqual(form.mid, 501, form.word)
            XCTAssertEqual(form.value(), -5, form.word)
            let hasHiragana = form.ruby.unicodeScalars.contains { scalar in
                (0x3040...0x309F).contains(scalar.value)
            }
            XCTAssertFalse(hasHiragana, form.ruby)
        }
    }
}
