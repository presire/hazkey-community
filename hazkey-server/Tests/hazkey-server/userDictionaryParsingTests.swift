import Foundation
import XCTest

@testable import hazkey_server

/// ユーザ辞書TSVの行解釈と、品詞からCIDへの対応を検証する
final class UserDictionaryParsingTests: XCTestCase {
    /// 品詞トークンからCID・MID・読みを決める
    ///
    /// 未知のトークンと省略は名詞へ寄せ、大文字小文字は区別しない
    func testPosTableMapsCidAndRuby() {
        let rows: [(line: String, pos: String, lcid: Int, ruby: String, comment: String)] = [
            ("たろう\t太郎\t私の名前\tperson", "person", 1289, "タロウ", "私の名前"),
            ("はし\t橋", "noun", 1288, "ハシ", ""),
            ("なまえ\t名前\t\tplace", "place", 1293, "ナマエ", ""),
            ("なまえ\t名前\t\tPERSON", "person", 1289, "ナマエ", ""),
            ("x\ty\t\txyz", "noun", 1288, "x", ""),
            ("ひらがな\t平仮名", "noun", 1288, "ヒラガナ", ""),
        ]
        for row in rows {
            let entry = UserDictionary.parseLine(row.line)
            XCTAssertEqual(entry?.pos, row.pos, row.line)
            XCTAssertEqual(entry?.comment, row.comment, row.line)
            let element = entry?.toDicdataElement()
            XCTAssertEqual(element?.lcid, row.lcid, row.line)
            XCTAssertEqual(element?.rcid, row.lcid, row.line)
            XCTAssertEqual(element?.mid, 501, row.line)
            XCTAssertEqual(element?.ruby, row.ruby, row.line)
        }
    }

    /// コメント行・空行・1列だけの行は辞書に加えない
    func testParseLineReturnsNilForNonEntries() {
        for line in ["# comment", "", "onlyonecol"] {
            XCTAssertNil(UserDictionary.parseLine(line), line)
        }
    }

    /// 動詞は検出した品詞の活用形を基本形込みで展開する
    ///
    /// 基本形には旧来の固定値772ではなく、検出したCIDを使う
    func testVerbOkiruConjugatesAsIchidan() {
        let entry = UserDictionary.parseLine("おきる\t起きる\t\tverb")

        XCTAssertNotNil(entry)
        XCTAssertEqual(entry?.comment, "")
        let baseElement = entry?.toDicdataElement()
        XCTAssertEqual(baseElement?.lcid, 619)
        XCTAssertEqual(baseElement?.rcid, 619)
        XCTAssertEqual(entry?.expandedDicdataElements().count, 9)
    }

    /// 名詞は活用せず単一の要素へ展開する
    func testNounExpandedProducesSingleElement() {
        let entry = UserDictionary.parseLine("はし\t橋")
        XCTAssertEqual(entry?.expandedDicdataElements().count, 1)
    }

    /// 複数エントリの展開結果を連結する
    ///
    /// 名詞2件と一段と誤分類される動詞1件で11要素になる
    func testUserDictionaryToDicdataElementsFlatMaps() {
        let lines = [
            "はし\t橋",
            "はしる\t走る\t\tverb",
            "ねこ\t猫",
        ]
        let entries = lines.compactMap { UserDictionary.parseLine($0) }
        XCTAssertEqual(entries.count, 3)
        let elements = entries.flatMap { $0.expandedDicdataElements() }
        XCTAssertEqual(elements.count, 11)
    }
}
