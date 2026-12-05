import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// 補助記号辞書の読み込み (SymbolDictionaryProvider) のテスト
final class SymbolDictionaryProviderTests: HazkeyTestCase {

    /// 内容をファイルへ書いて読み込む
    private func load(_ contents: String) throws -> SymbolDictionaryProvider? {
        let url = try XCTUnwrap(temporaryDirectory).appendingPathComponent("symbol_dictionary.tsv")
        try Data(contents.utf8).write(to: url)
        return SymbolDictionaryProvider(tsvURL: url)
    }

    /// 3列のTSVから、読みごとのtierと記号を行順で読み込み、りーだー (長音符を含む読み) も受け付ける
    func testLoadsTiersAndSymbolsInRowOrder() throws {
        let provider = try XCTUnwrap(
            try load("やじるし\t→\tA\r\nやじるし\t←\tA\nした\t↓\tB\nりーだー\t…\tA\nやじるし\t→\tA\n"))
        XCTAssertEqual(provider.readingCount, 3)
        XCTAssertEqual(provider.entry(forReading: "やじるし"), .init(tier: .a, symbols: ["→", "←"]))
        XCTAssertEqual(provider.entry(forReading: "した"), .init(tier: .b, symbols: ["↓"]))
        XCTAssertEqual(provider.entry(forReading: "りーだー"), .init(tier: .a, symbols: ["…"]))
        // 辞書に無い読みはnilで、呼び出し側がBティアとして扱う
        XCTAssertNil(provider.entry(forReading: "みぎ"))
    }

    /// 同じ読みでtierが食い違う辞書は、全体を拒否する
    func testRejectsConflictingTiers() throws {
        XCTAssertNil(try load("まる\t○\tB\nまる\t●\tA\n"))
    }

    /// 不正な行・有効な行の無い辞書・UTF-8として読めない辞書・上限を超える辞書・通常ファイル以外は拒否する
    func testFileSizeLimitAndNonRegularFiles() throws {
        let invalidRows = [
            "どすう\t°C\tA", "どすう\t℃\tA", "ヤジルシ\t→\tA", "や\t→\tB", "やじるし1\t→\tA", "まる\t○\tC",
            "まる\t○", "まる\t○\tB\textra", "まる\tまる\tB", "まる\t\tB", "まる\t●\tB",
        ]
        let rows = try XCTUnwrap(try load(invalidRows.joined(separator: "\n")))
        XCTAssertEqual(rows.readingCount, 2)
        XCTAssertEqual(rows.entry(forReading: "どすう")?.symbols, ["℃"])
        XCTAssertEqual(rows.entry(forReading: "まる")?.symbols, ["●"])

        XCTAssertNil(try load("ヤジルシ\t→\tA\n"))
        let broken = try XCTUnwrap(temporaryDirectory).appendingPathComponent("broken.tsv")
        try Data([0xE3, 0x81, 0x09, 0xFF, 0x0A]).write(to: broken)
        XCTAssertNil(SymbolDictionaryProvider(tsvURL: broken))

        let row = "やじるし\t→\tA\n"
        let filler = SymbolDictionaryProvider.maxFileSize - row.utf8.count
        // 空行は読み飛ばされるため、改行で上限ちょうどまで埋める
        let exact = row + String(repeating: "\n", count: filler)
        XCTAssertNotNil(try load(exact))
        XCTAssertNil(try load(exact + "\n"))

        let fifo = try XCTUnwrap(temporaryDirectory).appendingPathComponent("fifo.tsv")
        XCTAssertEqual(mkfifo(fifo.path, 0o600), 0)
        XCTAssertNil(SymbolDictionaryProvider(tsvURL: fifo))
        XCTAssertNil(
            SymbolDictionaryProvider(tsvURL: try XCTUnwrap(temporaryDirectory).appendingPathComponent("missing.tsv")))
    }

    /// リポジトリの生成物は全行が有効で、Aティアの代表的な読みを含む
    func testRepositoryDictionaryLoads() throws {
        let url = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("SymbolDictionary/symbol_dictionary.tsv")
        let provider = try XCTUnwrap(SymbolDictionaryProvider(tsvURL: url))
        XCTAssertEqual(provider.entry(forReading: "やじるし")?.tier, .a)
        XCTAssertEqual(provider.entry(forReading: "やじるし")?.symbols.first, "→")
        XCTAssertEqual(provider.entry(forReading: "かぎかっこ")?.symbols.first, "「」")
        XCTAssertEqual(provider.entry(forReading: "した")?.tier, .b)
    }
}
