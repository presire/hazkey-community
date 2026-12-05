import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// 住所辞書トグルのエンドツーエンドテスト
///
/// 補助ソースはconverterの構築時に接続され、"Profile.use_address_dictionary"で有効化を制御する
/// これらのテストはコミット済みの"hazkey-address-dictionary"アセットを用いて、実際のサーバ状態を検証する
final class AddressDictionaryServerTests: HazkeyTestCase {
    override var sandboxEnvironmentOverrides: [String: String] {
        ["HAZKEY_ADDRESS_DICTIONARY": Self.addressDictionaryURL.path]
    }

    override func prepareSandbox() throws {
        guard
            FileManager.default.isReadableFile(
                atPath: Self.addressDictionaryURL.appendingPathComponent("louds/charID.chid").path)
        else {
            throw XCTSkip("AddressDictionary is not checked out")
        }
    }

    private static var addressDictionaryURL: URL {
        Self.repositoryRoot.appendingPathComponent(
            "hazkey-address-dictionary/AddressDictionary", isDirectory: true)
    }

    private func candidateWords(
        _ shared: HazkeySharedResources, reading: String, isSuggest: Bool = false
    ) -> [String] {
        let state = HazkeyServerState(shared: shared)
        defer { state.close() }
        XCTAssertEqual(state.createComposingTextInstanse().status, .success)
        for character in reading {
            XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
        }
        let response = state.getCandidates(is_suggest: isSuggest)
        XCTAssertEqual(response.status, .success)
        guard case .candidates(let result)? = response.payload else {
            XCTFail("Expected candidates response")
            return []
        }
        return result.candidates.map(\.text)
    }

    private func makeSharedResources(useAddressDictionary: Bool) -> HazkeySharedResources {
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        shared.serverConfig.currentProfile.zenzaiEnable = false
        shared.serverConfig.currentProfile.useAddressDictionary = useAddressDictionary
        shared.syncConverterAddressDictionary()
        return shared
    }

    func testAddressDictionaryIsDiscoveredFromTheEnvironment() {
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        XCTAssertEqual(
            shared.serverConfig.addressDictionaryPath?.standardizedFileURL.path,
            Self.addressDictionaryURL.standardizedFileURL.path)
        XCTAssertTrue(shared.converter.isSupplementalDictionaryAvailable)
    }

    func testUnsetEnvironmentFallsBackToTheSystemResourcePath() {
        unsetenv("HAZKEY_ADDRESS_DICTIONARY")
        let shared = HazkeySharedResources(emojiDictionaryURL: nil)
        let systemPath = URL(fileURLWithPath: systemResourcePath).appendingPathComponent(
            "AddressDictionary", isDirectory: true)
        XCTAssertEqual(
            shared.serverConfig.addressDictionaryPath,
            HazkeyServerConfig.existingDirectoryURL(systemPath, fileManager: FileManager()))
    }

    func testHardPlaceNameIsOfferedWhenEnabled() {
        let shared = self.makeSharedResources(useAddressDictionary: true)
        XCTAssertTrue(
            self.candidateWords(shared, reading: "ひとつや").contains("一ツ家"),
            "一ツ家 missing from candidates")
    }

    func testDistrictPrefixedMunicipalityIsOfferedWhenEnabled() {
        let shared = self.makeSharedResources(useAddressDictionary: true)
        XCTAssertTrue(
            self.candidateWords(shared, reading: "あいらぐんゆうすいちょう").contains("姶良郡湧水町"),
            "姶良郡湧水町 missing from candidates")
    }

    func testHardPlaceNameIsWithheldWhenDisabled() {
        let shared = self.makeSharedResources(useAddressDictionary: false)
        XCTAssertFalse(
            self.candidateWords(shared, reading: "ひとつや").contains("一ツ家"),
            "一ツ家 leaked into candidates while the address dictionary was off")
    }

    /// "上伊那郡辰野町"は、base converterが単独で先頭に出せるため、収録基準どおり住所辞書には入れていない
    /// トグルOFFでも同じ先頭候補が出ることが、基準が守られている証拠になる
    /// (住所辞書ONでは部分読みに対する候補が下位に増えるため、候補列全体の一致は要求しない)
    func testBaseConvertibleDistrictNameIsOfferedRegardlessOfTheToggle() {
        let reading = "かみいなぐんたつのまち"
        let enabled = self.candidateWords(self.makeSharedResources(useAddressDictionary: true), reading: reading)
        let disabled = self.candidateWords(self.makeSharedResources(useAddressDictionary: false), reading: reading)
        XCTAssertEqual(enabled.first, "上伊那郡辰野町")
        XCTAssertEqual(disabled.first, "上伊那郡辰野町")
    }

    func testToggleTakesEffectWithoutRebuildingTheConverter() {
        let shared = self.makeSharedResources(useAddressDictionary: false)
        XCTAssertFalse(self.candidateWords(shared, reading: "ひとつや").contains("一ツ家"))

        shared.serverConfig.currentProfile.useAddressDictionary = true
        shared.syncConverterAddressDictionary()
        XCTAssertTrue(self.candidateWords(shared, reading: "ひとつや").contains("一ツ家"))
    }

    func testMissingAssetLeavesNormalConversionWorking() {
        XCTAssertEqual(
            setenv("HAZKEY_ADDRESS_DICTIONARY", "/nonexistent/hazkey-address-dictionary", 1), 0)
        let shared = self.makeSharedResources(useAddressDictionary: true)
        XCTAssertNil(shared.serverConfig.addressDictionaryPath)
        XCTAssertFalse(shared.converter.isSupplementalDictionaryAvailable)
        XCTAssertFalse(self.candidateWords(shared, reading: "ひとつや").contains("一ツ家"))
        XCTAssertFalse(self.candidateWords(shared, reading: "へんかん").isEmpty)
    }
}
