import Foundation
import Glibc
import XCTest

@testable import hazkey_server

/// 相対日付候補の表
///
/// トリガーの検出、日付ターゲット、整形、曜日計算、元号の境界を固定日付で検証する
final class RelativeDateProviderTests: HazkeyTestCase {

    // MARK: - トリガー

    /// すべての読みが対応する漢字とターゲットへ解決される
    ///
    /// おとつい、さきおととい、さきおとついのエイリアスも同じ表で確認する
    func testDetectTriggerTable() {
        let rows: [(reading: String, kanji: String, target: RelativeDateProvider.DateTarget)] = [
            ("きょう", "今日", .day(offset: 0)),
            ("きのう", "昨日", .day(offset: -1)),
            ("おととい", "一昨日", .day(offset: -2)),
            ("おとつい", "一昨日", .day(offset: -2)),
            ("さきおととい", "一昨昨日", .day(offset: -3)),
            ("さきおとつい", "一昨昨日", .day(offset: -3)),
            ("あした", "明日", .day(offset: 1)),
            ("あす", "明日", .day(offset: 1)),
            ("あさって", "明後日", .day(offset: 2)),
            ("しあさって", "明々後日", .day(offset: 3)),
            ("こんげつ", "今月", .month(offset: 0)),
            ("らいげつ", "来月", .month(offset: 1)),
            ("せんげつ", "先月", .month(offset: -1)),
            ("げつまつ", "月末", .monthEnd(offset: 0)),
            ("こんげつまつ", "今月末", .monthEnd(offset: 0)),
            ("らいげつまつ", "来月末", .monthEnd(offset: 1)),
            ("せんげつまつ", "先月末", .monthEnd(offset: -1)),
            ("ことし", "今年", .year(offset: 0)),
            ("らいねん", "来年", .year(offset: 1)),
            ("きょねん", "去年", .year(offset: -1)),
            ("さらいねん", "再来年", .year(offset: 2)),
            ("おととし", "一昨年", .year(offset: -2)),
            ("ねんまつ", "年末", .yearAbsolute(month: 12, day: 31)),
            ("おおみそか", "大晦日", .yearAbsolute(month: 12, day: 31)),
            ("ねんし", "年始", .yearAbsolute(month: 1, day: 1)),
            ("がんじつ", "元日", .yearAbsolute(month: 1, day: 1)),
        ]
        for row in rows {
            let trigger = RelativeDateProvider.detectTrigger(composingHiragana: row.reading)
            XCTAssertNotNil(trigger, "Trigger not found for \(row.reading)")
            XCTAssertEqual(trigger?.kanji, row.kanji, "Wrong kanji for \(row.reading)")
            XCTAssertEqual(trigger?.target, row.target, "Wrong target for \(row.reading)")
        }
    }

    /// 空文字、通常の語、部分一致、非ひらがなはトリガーにならない
    func testDetectTriggerReturnsNilForNonMatch() {
        for reading in ["", "こんにちは", "きょうは", "Kyō"] {
            XCTAssertNil(RelativeDateProvider.detectTrigger(composingHiragana: reading), reading)
        }
    }

    // MARK: - 日付生成

    /// 日単位は6形式を固定の並びで返す
    ///
    /// 明日と明明後日、月と年をまたぐ計算、2日前と3日前の別名を含む
    func testDayGranularityFormats() throws {
        let rows: [(reading: String, now: (Int, Int, Int), expected: [String])] = [
            ("きょう", (2026, 8, 11), [
                "2026年8月11日", "2026-08-11", "2026/08/11",
                "令和8年8月11日", "2026年8月11日(火)", "令和8年8月11日(火)",
            ]),
            ("きのう", (2026, 8, 11), [
                "2026年8月10日", "2026-08-10", "2026/08/10",
                "令和8年8月10日", "2026年8月10日(月)", "令和8年8月10日(月)",
            ]),
            ("あした", (2026, 8, 11), [
                "2026年8月12日", "2026-08-12", "2026/08/12",
                "令和8年8月12日", "2026年8月12日(水)", "令和8年8月12日(水)",
            ]),
            ("しあさって", (2026, 8, 11), [
                "2026年8月14日", "2026-08-14", "2026/08/14",
                "令和8年8月14日", "2026年8月14日(金)", "令和8年8月14日(金)",
            ]),
            ("あした", (2026, 8, 31), [
                "2026年9月1日", "2026-09-01", "2026/09/01",
                "令和8年9月1日", "2026年9月1日(火)", "令和8年9月1日(火)",
            ]),
            ("おととい", (2026, 8, 1), [
                "2026年7月30日", "2026-07-30", "2026/07/30",
                "令和8年7月30日", "2026年7月30日(木)", "令和8年7月30日(木)",
            ]),
            ("おとつい", (2026, 8, 11), [
                "2026年8月9日", "2026-08-09", "2026/08/09",
                "令和8年8月9日", "2026年8月9日(日)", "令和8年8月9日(日)",
            ]),
            ("さきおととい", (2026, 8, 11), [
                "2026年8月8日", "2026-08-08", "2026/08/08",
                "令和8年8月8日", "2026年8月8日(土)", "令和8年8月8日(土)",
            ]),
            ("さきおとつい", (2026, 8, 11), [
                "2026年8月8日", "2026-08-08", "2026/08/08",
                "令和8年8月8日", "2026年8月8日(土)", "令和8年8月8日(土)",
            ]),
        ]
        for row in rows {
            let now = try XCTUnwrap(Self.makeDate(year: row.now.0, month: row.now.1, day: row.now.2))
            let trigger = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: row.reading))
            let result = RelativeDateProvider.generateDateStrings(for: trigger, now: now)
            XCTAssertEqual(result, row.expected, "Wrong date strings for \(row.reading)")
        }
    }

    /// 月単位は4形式で、年をまたぐ計算では日を1として月末の桁あふれを避ける
    func testMonthGranularityFormats() throws {
        let rows: [(reading: String, now: (Int, Int, Int), expected: [String])] = [
            ("こんげつ", (2026, 8, 11), ["2026年8月", "2026-08", "2026/08", "令和8年8月"]),
            ("らいげつ", (2026, 8, 11), ["2026年9月", "2026-09", "2026/09", "令和8年9月"]),
            ("らいげつ", (2026, 12, 15), ["2027年1月", "2027-01", "2027/01", "令和9年1月"]),
            ("らいげつ", (2026, 1, 31), ["2026年2月", "2026-02", "2026/02", "令和8年2月"]),
        ]
        for row in rows {
            let now = try XCTUnwrap(Self.makeDate(year: row.now.0, month: row.now.1, day: row.now.2))
            let trigger = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: row.reading))
            XCTAssertEqual(RelativeDateProvider.generateDateStrings(for: trigger, now: now), row.expected)
        }
    }

    /// 月末は日単位と同じ6形式で、短い月とうるう年の2月を正しく扱う
    func testMonthEndGranularityFormats() throws {
        let rows: [(reading: String, now: (Int, Int, Int), expected: [String])] = [
            ("げつまつ", (2026, 8, 11), [
                "2026年8月31日", "2026-08-31", "2026/08/31",
                "令和8年8月31日", "2026年8月31日(月)", "令和8年8月31日(月)",
            ]),
            ("こんげつまつ", (2026, 8, 11), [
                "2026年8月31日", "2026-08-31", "2026/08/31",
                "令和8年8月31日", "2026年8月31日(月)", "令和8年8月31日(月)",
            ]),
            ("らいげつまつ", (2026, 1, 15), [
                "2026年2月28日", "2026-02-28", "2026/02/28",
                "令和8年2月28日", "2026年2月28日(土)", "令和8年2月28日(土)",
            ]),
            ("らいげつまつ", (2024, 1, 15), [
                "2024年2月29日", "2024-02-29", "2024/02/29",
                "令和6年2月29日", "2024年2月29日(木)", "令和6年2月29日(木)",
            ]),
            ("せんげつまつ", (2026, 8, 11), [
                "2026年7月31日", "2026-07-31", "2026/07/31",
                "令和8年7月31日", "2026年7月31日(金)", "令和8年7月31日(金)",
            ]),
            ("げつまつ", (2026, 12, 15), [
                "2026年12月31日", "2026-12-31", "2026/12/31",
                "令和8年12月31日", "2026年12月31日(木)", "令和8年12月31日(木)",
            ]),
        ]
        for row in rows {
            let now = try XCTUnwrap(Self.makeDate(year: row.now.0, month: row.now.1, day: row.now.2))
            let trigger = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: row.reading))
            XCTAssertEqual(RelativeDateProvider.generateDateStrings(for: trigger, now: now), row.expected)
        }
    }

    /// 年単位は2形式で、再来年と一昨年も和暦へ換算する
    func testYearGranularityFormats() throws {
        let rows: [(reading: String, expected: [String])] = [
            ("ことし", ["2026年", "令和8年"]),
            ("らいねん", ["2027年", "令和9年"]),
            ("きょねん", ["2025年", "令和7年"]),
            ("さらいねん", ["2028年", "令和10年"]),
            ("おととし", ["2024年", "令和6年"]),
        ]
        let now = try XCTUnwrap(Self.makeDate(year: 2026, month: 8, day: 11))
        for row in rows {
            let trigger = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: row.reading))
            XCTAssertEqual(RelativeDateProvider.generateDateStrings(for: trigger, now: now), row.expected)
        }
    }

    /// 年の絶対日付は日単位と同じ6形式で、別名は同じ日付を返す
    func testYearAbsoluteGranularityFormats() throws {
        let now = try XCTUnwrap(Self.makeDate(year: 2026, month: 8, day: 11))
        let nenmatsu = [
            "2026年12月31日", "2026-12-31", "2026/12/31",
            "令和8年12月31日", "2026年12月31日(木)", "令和8年12月31日(木)",
        ]
        let nenshi = [
            "2026年1月1日", "2026-01-01", "2026/01/01",
            "令和8年1月1日", "2026年1月1日(木)", "令和8年1月1日(木)",
        ]
        let rows: [(readings: [String], expected: [String])] = [
            (["ねんまつ", "おおみそか"], nenmatsu),
            (["ねんし", "がんじつ"], nenshi),
        ]
        for row in rows {
            for reading in row.readings {
                let trigger = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: reading))
                XCTAssertEqual(RelativeDateProvider.generateDateStrings(for: trigger, now: now), row.expected)
            }
        }
    }

    // MARK: - 曜日と元号

    /// 既知の日付の曜日を返す
    func testWeekdayCalculationKnownDates() {
        XCTAssertEqual(Self.weekdayString(year: 2024, month: 1, day: 1), "月")
        XCTAssertEqual(Self.weekdayString(year: 2024, month: 1, day: 7), "日")
        XCTAssertEqual(Self.weekdayString(year: 2024, month: 1, day: 6), "土")
        XCTAssertEqual(Self.weekdayString(year: 2026, month: 8, day: 11), "火")
    }

    /// 平成最終日と令和初日、その前日の明日が元号の境界を越える
    func testEraBoundaryHeiseiLastDayToReiwaFirstDay() throws {
        let heisei = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: "きょう"))
        let lastDay = RelativeDateProvider.generateDateStrings(
            for: heisei, now: try XCTUnwrap(Self.makeDate(year: 2019, month: 4, day: 30)))
        XCTAssertEqual(lastDay[0], "2019年4月30日")
        XCTAssertEqual(lastDay[3], "平成31年4月30日")
        XCTAssertEqual(lastDay[4], "2019年4月30日(火)")

        let reiwa = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: "きょう"))
        let firstDay = RelativeDateProvider.generateDateStrings(
            for: reiwa, now: try XCTUnwrap(Self.makeDate(year: 2019, month: 5, day: 1)))
        XCTAssertEqual(firstDay[0], "2019年5月1日")
        XCTAssertEqual(firstDay[3], "令和元年5月1日")
        XCTAssertEqual(firstDay[4], "2019年5月1日(水)")

        let tomorrow = try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: "あした"))
        let crossing = RelativeDateProvider.generateDateStrings(
            for: tomorrow, now: try XCTUnwrap(Self.makeDate(year: 2019, month: 4, day: 30)))
        XCTAssertEqual(crossing[0], "2019年5月1日")
        XCTAssertEqual(crossing[3], "令和元年5月1日")
        XCTAssertEqual(crossing[4], "2019年5月1日(水)")
    }

    // MARK: - 出力の形

    /// 日、月、年の各出力の件数と形が仕様どおりである
    func testOutputCountsAndShapes() throws {
        let now = try XCTUnwrap(Self.makeDate(year: 2026, month: 8, day: 11))

        let day = RelativeDateProvider.generateDateStrings(
            for: try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: "きょう")), now: now)
        XCTAssertEqual(day.count, 6)
        XCTAssertTrue(day[0].contains("年") && day[0].contains("月") && day[0].contains("日"))
        XCTAssertEqual(day[1].split(separator: "-").count, 3)
        XCTAssertEqual(day[2].split(separator: "/").count, 3)
        XCTAssertTrue(day[3].hasPrefix("令和"))
        XCTAssertTrue(day[4].hasSuffix("(火)"))
        XCTAssertTrue(day[5].hasPrefix("令和") && day[5].hasSuffix("(火)"))

        let month = RelativeDateProvider.generateDateStrings(
            for: try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: "こんげつ")), now: now)
        XCTAssertEqual(month.count, 4)
        XCTAssertTrue(month[0].contains("年") && month[0].contains("月"))
        XCTAssertFalse(month[0].contains("日"))
        XCTAssertFalse(month[0].contains("("))

        let year = RelativeDateProvider.generateDateStrings(
            for: try XCTUnwrap(RelativeDateProvider.detectTrigger(composingHiragana: "ことし")), now: now)
        XCTAssertEqual(year.count, 2)
        XCTAssertTrue(year[0].hasSuffix("年"))
        XCTAssertFalse(year[0].contains("月") || year[0].contains("日"))
        XCTAssertTrue(year[1].hasPrefix("令和") && year[1].hasSuffix("年"))
    }

    // MARK: - トリガー表の不変条件

    /// 読みはひらがなだけで空でなく、読みと漢字の組は重複せず、漢字の合成はさきおとついだけである
    func testTriggerTableInvariants() {
        XCTAssertEqual(RelativeDateProvider.triggers.count, 26)
        var seen = Set<String>()
        for trigger in RelativeDateProvider.triggers {
            XCTAssertFalse(trigger.reading.isEmpty)
            XCTAssertFalse(trigger.kanji.isEmpty)
            for scalar in trigger.reading.unicodeScalars {
                XCTAssertTrue((0x3040...0x309F).contains(scalar.value), "Non-hiragana in \(trigger.reading)")
            }
            let key = "\(trigger.reading)|\(trigger.kanji)"
            XCTAssertFalse(seen.contains(key), "Duplicate trigger: \(key)")
            seen.insert(key)
        }
        let flagged = RelativeDateProvider.triggers.filter { $0.synthesizeKanjiWhenMissing }
        XCTAssertEqual(flagged.map(\.reading), ["さきおとつい"])
    }

    // MARK: - 確定

    /// 相対日付候補の確定は読みの接頭辞だけを消費し、未確定の接尾辞は残して学習しない
    func testDatePrefixCompletionRetainsRightSideReading() throws {
        for suffix in ["はいいてんき", ""] {
            let state = Self.makeState()
            defer { state.close() }
            XCTAssertEqual(state.createComposingTextInstanse().status, .success)
            for character in "きょう" + suffix {
                XCTAssertEqual(state.inputChar(inputString: String(character)).status, .success)
            }
            let response = state.getCandidates(is_suggest: false)
            XCTAssertEqual(response.status, .success)
            let boundary = suffix.isEmpty
                ? response.candidates
                : state.adjustClauseBoundary(offset: -suffix.count).clauseBoundaryResult.candidates

            let index = try XCTUnwrap(state.currentCandidateList?.firstIndex {
                if case .fromDateProvider = $0 { return true }
                return false
            })
            let listed = boundary.candidates
            let candidate = try XCTUnwrap(listed.indices.contains(index) ? listed[index] : nil)
            XCTAssertEqual(candidate.subHiragana, suffix)
            XCTAssertFalse(candidate.hasLearningEntry_p)

            state.learningDataNeedsCommit = false
            XCTAssertEqual(state.completePrefix(candidateIndex: index).status, .success)
            XCTAssertEqual(state.composingText.value.toHiragana(), suffix)
            XCTAssertFalse(state.learningDataNeedsCommit)
            if suffix.isEmpty {
                XCTAssertTrue(state.composingText.value.isEmpty)
            }
        }
    }

    // MARK: - ヘルパー

    private static func makeState() -> HazkeyServerState {
        let state = HazkeyServerState()
        state.serverConfig.currentProfile.zenzaiEnable = false
        state.serverConfig.currentProfile.useTypoCorrection = false
        state.serverConfig.currentProfile.specialConversionMode.relativeDate = true
        return state
    }

    private static func makeDate(year: Int, month: Int, day: Int) -> Date? {
        var comps = DateComponents()
        comps.year = year
        comps.month = month
        comps.day = day
        comps.hour = 12
        comps.timeZone = TimeZone(identifier: "Asia/Tokyo")
        return Calendar(identifier: .gregorian).date(from: comps)
    }

    private static func weekdayString(year: Int, month: Int, day: Int) -> String {
        guard let date = makeDate(year: year, month: month, day: day) else { return "" }
        let kanji = ["日", "月", "火", "水", "木", "金", "土"]
        return kanji[Calendar(identifier: .gregorian).component(.weekday, from: date) - 1]
    }
}
