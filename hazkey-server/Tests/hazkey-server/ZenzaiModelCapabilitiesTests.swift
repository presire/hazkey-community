import XCTest
import Foundation

@testable import hazkey_server

final class ZenzaiModelCapabilitiesTests: XCTestCase {
    private struct Case {
        let name: String?
        let expected: Bool
    }

    private let cases: [Case] = [
        Case(name: "zenz-v3.2-small.gguf", expected: true),
        Case(name: "zenz-v3.2-xsmall.gguf", expected: true),
        Case(name: "zenz-v3.5-xsmall.gguf", expected: true),
        Case(name: "zenz-v3.1-small.gguf", expected: false),
        Case(name: "zenz-v3-small.gguf", expected: false),
        Case(name: "zenz-v2-small.gguf", expected: false),
        Case(name: "zenz-v4.0-small.gguf", expected: true),
        Case(name: "jinen-v2-small-Q5_K_M.gguf", expected: false),
        Case(name: "my-custom-model.gguf", expected: true),
        Case(name: "zenzai.gguf", expected: true),
        Case(name: nil, expected: false),
        Case(name: "ZENZ-V3.2-SMALL.GGUF", expected: true),
    ]

    private let alignmentCases: [Case] = [
        Case(name: "zenz-v3.2-small.gguf", expected: true),
        Case(name: "zenz-v3.2-xsmall.gguf", expected: true),
        Case(name: "zenz-v3.5-xsmall.gguf", expected: true),
        Case(name: "zenz-v3.2-small", expected: true),
        Case(name: "zenz-v4.0-small.gguf", expected: true),
        Case(name: "zenz-v3.1-small.gguf", expected: false),
        Case(name: "zenz-v3-small.gguf", expected: false),
        Case(name: "zenz-v2-small.gguf", expected: false),
        Case(name: "jinen-v2-small-Q5_K_M.gguf", expected: false),
        Case(name: "my-custom.gguf", expected: false),
        Case(name: "zenzai.gguf", expected: false),
        Case(name: nil, expected: false),
    ]

    func testSupportsRightContextTable() {
        for testCase in cases {
            let url: URL? = testCase.name.map { URL(fileURLWithPath: "/x/y/\($0)") }
            let actual = ZenzaiModelCapabilities.supportsRightContext(modelURL: url)
            XCTAssertEqual(
                actual,
                testCase.expected,
                "supportsRightContext(\(testCase.name ?? "nil")) should be \(testCase.expected)"
            )
        }
    }

    func testSupportsAlignmentSeparatorTable() {
        for testCase in alignmentCases {
            let url: URL? = testCase.name.map { URL(fileURLWithPath: "/x/y/\($0)") }
            let actual = ZenzaiModelCapabilities.supportsAlignmentSeparator(modelURL: url)
            XCTAssertEqual(
                actual,
                testCase.expected,
                "supportsAlignmentSeparator(\(testCase.name ?? "nil")) should be \(testCase.expected)"
            )
        }
    }

    private struct GGUFFixture {
        private(set) var bytes: [UInt8] = []

        mutating func header(version: UInt32 = 3, kvCount: UInt64, tensorCount: UInt64 = 0) {
            appendUInt32(0x4655_4747)  // "GGUF"
            appendUInt32(version)
            appendUInt64(tensorCount)
            appendUInt64(kvCount)
        }

        mutating func appendStringKV(key: String, value: String) {
            appendString(key)
            appendUInt32(8)
            appendString(value)
        }

        mutating func appendLongStringValueKV(key: String, valueByteCount: Int) {
            appendString(key)
            appendUInt32(8)
            appendUInt64(UInt64(valueByteCount))
            bytes.append(contentsOf: [UInt8](repeating: UInt8(ascii: "a"), count: valueByteCount))
        }

        mutating func appendStringArrayKV(key: String, values: [String]) {
            appendString(key)
            appendUInt32(9)
            appendUInt32(8)
            appendUInt64(UInt64(values.count))
            for value in values {
                appendString(value)
            }
        }

        mutating func appendRawKeyLength(_ keyLength: UInt64, type: UInt32) {
            appendUInt64(keyLength)
            appendUInt32(type)
        }

        mutating func appendStringValueWithRawLength(key: String, valueLength: UInt64) {
            appendString(key)
            appendUInt32(8)
            appendUInt64(valueLength)
        }

        private mutating func appendString(_ value: String) {
            let utf8 = Array(value.utf8)
            appendUInt64(UInt64(utf8.count))
            bytes.append(contentsOf: utf8)
        }

        private mutating func appendUInt32(_ value: UInt32) {
            bytes.append(contentsOf: [
                UInt8(truncatingIfNeeded: value),
                UInt8(truncatingIfNeeded: value >> 8),
                UInt8(truncatingIfNeeded: value >> 16),
                UInt8(truncatingIfNeeded: value >> 24),
            ])
        }

        private mutating func appendUInt64(_ value: UInt64) {
            appendUInt32(UInt32(truncatingIfNeeded: value))
            appendUInt32(UInt32(truncatingIfNeeded: value >> 32))
        }
    }

    // ケースごとにファイル名を変え、パスとサイズと更新時刻のキャッシュを衝突させない
    private func writeGGUF(_ fixture: GGUFFixture, named name: String) throws -> URL {
        let url = try TestTempRoot.make().appendingPathComponent(name)
        try Data(fixture.bytes).write(to: url)
        return url
    }

    func testGGUFArchitectureDetectsRWKV7() throws {
        var fixture = GGUFFixture()
        fixture.header(kvCount: 1)
        fixture.appendStringKV(key: "general.architecture", value: "rwkv7")
        let url = try writeGGUF(fixture, named: "model-Q5_K_M.gguf")

        XCTAssertEqual(ZenzaiModelCapabilities.ggufArchitecture(modelURL: url), "rwkv7")
        XCTAssertTrue(ZenzaiModelCapabilities.supportsRightContext(modelURL: url))
        XCTAssertTrue(ZenzaiModelCapabilities.supportsAlignmentSeparator(modelURL: url))
    }

    func testGGUFArchitectureGPT2KeepsFilenameRules() throws {
        var fixture = GGUFFixture()
        fixture.header(kvCount: 1)
        fixture.appendStringKV(key: "general.architecture", value: "gpt2")
        let url = try writeGGUF(fixture, named: "zenz-v3.1-small.gguf")

        XCTAssertEqual(ZenzaiModelCapabilities.ggufArchitecture(modelURL: url), "gpt2")
        XCTAssertFalse(ZenzaiModelCapabilities.supportsRightContext(modelURL: url))
        XCTAssertFalse(ZenzaiModelCapabilities.supportsAlignmentSeparator(modelURL: url))
    }

    func testGGUFArchitectureReturnsNilForCorruptFile() throws {
        let root = try TestTempRoot.make()
        let truncated = root.appendingPathComponent("truncated.gguf")
        try Data([0x47, 0x47, 0x55, 0x46, 0x03, 0x00, 0x00, 0x00]).write(to: truncated)
        XCTAssertNil(ZenzaiModelCapabilities.ggufArchitecture(modelURL: truncated))

        let wrongMagic = root.appendingPathComponent("wrong-magic.gguf")
        try Data([0x00, 0x01, 0x02, 0x03, 0x03, 0x00, 0x00, 0x00]).write(to: wrongMagic)
        XCTAssertNil(ZenzaiModelCapabilities.ggufArchitecture(modelURL: wrongMagic))
    }

    func testGGUFArchitectureReturnsNilForHugeLength() throws {
        var keyFixture = GGUFFixture()
        keyFixture.header(kvCount: 1)
        keyFixture.appendRawKeyLength(UInt64.max, type: 8)
        let keyURL = try writeGGUF(keyFixture, named: "huge-key.gguf")
        XCTAssertNil(ZenzaiModelCapabilities.ggufArchitecture(modelURL: keyURL))

        var valueFixture = GGUFFixture()
        valueFixture.header(kvCount: 1)
        valueFixture.appendStringValueWithRawLength(key: "general.description", valueLength: UInt64.max)
        let valueURL = try writeGGUF(valueFixture, named: "huge-value.gguf")
        XCTAssertNil(ZenzaiModelCapabilities.ggufArchitecture(modelURL: valueURL))
    }

    func testGGUFArchitectureSkipsLongValuesBeforeArchitecture() throws {
        var fixture = GGUFFixture()
        fixture.header(kvCount: 3)
        fixture.appendLongStringValueKV(key: "general.description", valueByteCount: 4096)
        fixture.appendStringArrayKV(key: "tokenizer.ggml.tokens", values: ["a", "bb", "ccc"])
        fixture.appendStringKV(key: "general.architecture", value: "rwkv7")
        let url = try writeGGUF(fixture, named: "model-long.gguf")

        XCTAssertEqual(ZenzaiModelCapabilities.ggufArchitecture(modelURL: url), "rwkv7")
    }
}
