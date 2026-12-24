import Foundation
import SwiftProtobuf
import XCTest

@testable import hazkey_server

/// ホットキー設定のJSON永続化境界での扱いを検証する
final class ProfileAutoConvertHotkeyTests: XCTestCase {
    /// fcitx5のキー文字列を正確に保持したままJSONラウンドトリップする
    ///
    /// Qtの表示形式ではなく、サーバとクライアントがやり取りする文字列を保存する
    func testHotkeyJSONRoundTrip() throws {
        let rows: [(name: String, set: (inout Hazkey_Config_Profile) -> Void, read: (Hazkey_Config_Profile) -> String)] = [
            ("autoConvertHotkey", { $0.autoConvertHotkey = "Control+Shift+L" }, { $0.autoConvertHotkey }),
            ("deleteLearningHotkey", { $0.deleteLearningHotkey = "Control+Delete" }, { $0.deleteLearningHotkey }),
            ("acceptPredictionHotkey", { $0.acceptPredictionHotkey = "F5" }, { $0.acceptPredictionHotkey }),
            ("unpinCandidateHotkey", { $0.unpinCandidateHotkey = "Shift+F5" }, { $0.unpinCandidateHotkey }),
            ("zenzaiToggleHotkey", { $0.zenzaiToggleHotkey = "Control+Alt+Z" }, { $0.zenzaiToggleHotkey }),
        ]
        for row in rows {
            var profile = Hazkey_Config_Profile()
            row.set(&profile)
            let decoded = try Hazkey_Config_Profile(jsonUTF8Data: profile.jsonUTF8Data())
            XCTAssertEqual(row.read(decoded), row.read(profile), row.name)
        }
    }

    /// 省略したJSONオブジェクトはフィールドを明示設定済みにせずにデコードする
    ///
    /// 未設定時のアクセサは空文字列を返すため、存在確認にはhasアクセサを使う
    func testHotkeyDecodesToNilWhenOmitted() throws {
        let jsonData = try XCTUnwrap("{\"profileName\": \"Test\"}".data(using: .utf8))
        let decoded = try Hazkey_Config_Profile(jsonUTF8Data: jsonData)

        let rows: [(name: String, present: Bool)] = [
            ("autoConvertHotkey", decoded.hasAutoConvertHotkey),
            ("deleteLearningHotkey", decoded.hasDeleteLearningHotkey),
            ("acceptPredictionHotkey", decoded.hasAcceptPredictionHotkey),
            ("unpinCandidateHotkey", decoded.hasUnpinCandidateHotkey),
        ]
        for row in rows {
            XCTAssertFalse(row.present, row.name)
        }
    }
}
