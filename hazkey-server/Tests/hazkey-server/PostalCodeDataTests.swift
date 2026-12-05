import Foundation
import XCTest

@testable import hazkey_server

/// submoduleの郵便番号辞書 (hazkey-address-dictionary/PostalCode/postal_codes.tsv) の制約と既知の値のテスト
final class PostalCodeDataTests: XCTestCase {
    private static var tsvURL: URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .appendingPathComponent("hazkey-address-dictionary/PostalCode/postal_codes.tsv")
    }

    /// 必須の郵便番号辞書を読み込む
    private func loadLines() throws -> [Substring] {
        let text = try String(contentsOf: Self.tsvURL, encoding: .utf8)
        XCTAssertTrue(text.hasSuffix("\n"))
        return text.split(separator: "\n", omittingEmptySubsequences: false).dropLast().map { $0 }
    }

    func testEveryRowHasTwoColumnsSortedCodesAndCleanAddresses() throws {
        let lines = try loadLines()
        XCTAssertFalse(lines.isEmpty)
        var previousCode = ""
        var seenPairs: Set<Substring> = []
        let forbiddenFragments = ["(", ")", "（", "）", "以下に掲載がない場合", "がくる場合"]
        for (index, line) in lines.enumerated() {
            let columns = line.split(separator: "\t", omittingEmptySubsequences: false)
            XCTAssertEqual(columns.count, 2, "line \(index + 1)")
            guard columns.count == 2 else { continue }
            let code = String(columns[0])
            let address = columns[1]
            XCTAssertTrue(code.utf8.count == 7 && code.utf8.allSatisfy { (0x30...0x39).contains($0) }, "line \(index + 1)")
            XCTAssertFalse(address.isEmpty, "line \(index + 1)")
            XCTAssertLessThanOrEqual(previousCode, code, "line \(index + 1)")
            XCTAssertTrue(seenPairs.insert(line).inserted, "duplicate line \(index + 1)")
            for fragment in forbiddenFragments {
                XCTAssertFalse(address.contains(fragment), "line \(index + 1) contains \(fragment)")
            }
            previousCode = code
        }
    }

    func testKnownCodesResolveToTheirAddresses() throws {
        _ = try loadLines()
        let provider = try XCTUnwrap(PostalCodeProvider(tsvURL: Self.tsvURL))
        XCTAssertEqual(provider.addresses(forKey: "1000001"), ["東京都千代田区千代田"])
        XCTAssertEqual(provider.addresses(forKey: "0600000"), ["北海道札幌市中央区"])
    }

}
