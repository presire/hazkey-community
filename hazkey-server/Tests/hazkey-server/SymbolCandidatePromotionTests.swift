import KanaKanjiConverterModule
import XCTest

@testable import hazkey_server

/// 記号候補の繰り上げ (SymbolCandidatePromotion.apply(...)) の純関数テスト
///
/// 実測した候補列の形 (した・かど・うえ・あける・やじるし) を、先頭3件の保護だけでは通らない位置に置いて検証する
final class SymbolCandidatePromotionTests: XCTestCase {
    /// 既定の読みの長さ (候補の全読みの判定に使う)
    private static let readingLength = 3
    /// 既定のカーソル後の残りの読み
    private static let remaining = "を"

    /// 候補列の1要素
    private struct Entry {
        let client: Hazkey_Commands_CandidatesResult.Candidate
        let server: DisplayedCandidate
    }

    /// コンバータ由来の候補を作る
    private func converter(
        _ text: String, nodes: Int = 1, rubyCount: Int = readingLength, learned: Bool = false
    ) -> Entry {
        var counts = Array(repeating: rubyCount / nodes, count: nodes)
        counts[nodes - 1] += rubyCount - (rubyCount / nodes) * nodes
        let data = counts.map {
            DicdataElement(
                word: text, ruby: String(repeating: "ア", count: $0), cid: CIDData.一般名詞.cid,
                mid: MIDData.一般.mid, value: 0)
        }
        var client = Hazkey_Commands_CandidatesResult.Candidate()
        client.text = text
        client.hasLearningEntry_p = learned
        return Entry(
            client: client,
            server: .fromConverter(
                Candidate(
                    text: text, value: 0, composingCount: .surfaceCount(rubyCount), lastMid: MIDData.一般.mid,
                    data: data)))
    }

    /// 誤字訂正の候補を作る
    private func typo(_ text: String) -> Entry {
        var entry = converter(text)
        guard case .fromConverter(let candidate) = entry.server else { return entry }
        var client = entry.client
        client.isTypoCorrection = true
        entry = Entry(
            client: client,
            server: .fromTypoCorrection(
                candidate: candidate, correctedReading: "アアア", originalPrefixCount: 3, containsName: false))
        return entry
    }

    /// 絵文字の注入候補を作る
    private func emoji(_ text: String) -> Entry {
        var client = Hazkey_Commands_CandidatesResult.Candidate()
        client.text = text
        return Entry(client: client, server: .fromEmoji(word: text, composingCount: .surfaceCount(3)))
    }

    /// 相対日付の注入候補を作る
    private func date(_ text: String) -> Entry {
        var client = Hazkey_Commands_CandidatesResult.Candidate()
        client.text = text
        return Entry(client: client, server: .fromDateProvider(word: text, composingCount: .surfaceCount(3)))
    }

    /// 繰り上げを適用する
    private func promote(
        _ entries: [Entry], live: Int32 = -1, pageSize: Int = 9, tier: SymbolTier, dictionary: [String] = []
    ) -> SymbolCandidatePromotion.Result {
        let result = SymbolCandidatePromotion.apply(
            clientCandidates: entries.map(\.client),
            serverCandidates: entries.map(\.server),
            liveTextIndex: live,
            readingLength: Self.readingLength,
            remainingReading: Self.remaining,
            pageSize: pageSize,
            tier: tier,
            dictionarySymbols: dictionary)
        // クライアント向けの候補とサーバ側の候補は常に同じ位置で対応する
        XCTAssertEqual(result.clientCandidates.map(\.text), result.serverCandidates.map(Self.text))
        return result
    }

    private static func text(_ candidate: DisplayedCandidate) -> String {
        switch candidate {
        case .fromConverter(let candidate): candidate.text
        case .fromTypoCorrection(let candidate, _, _, _): candidate.text
        case .fromNameConversion(let candidate, _, _): candidate.text
        case .fromUserDict(let word, _), .fromDateProvider(let word, _), .fromKanaNumberProvider(let word, _), .fromEmoji(let word, _),
            .fromPostalCode(let word, _), .fromSymbol(let word, _):
            word
        }
    }

    private static func isSymbolEntry(_ candidate: DisplayedCandidate) -> Bool {
        if case .fromSymbol = candidate { return true }
        return false
    }

    private func words(_ texts: [String]) -> [Entry] { texts.map { converter($0) } }

    // MARK: 件数と保護範囲

    /// Aティアは最大6件、Bティアは最大3件を、先頭3件の直後へ辞書の行順で入れる
    func testTierLimitsAndDictionaryOrder() {
        let dictionary = ["→", "←", "↑", "↓", "⇒", "⇔", "↔", "↕"]
        let base = words(["矢印", "や印", "ヤジルシ", "野次る"])
        let tierA = promote(base, tier: .a, dictionary: dictionary)
        XCTAssertEqual(
            tierA.clientCandidates.map(\.text).prefix(10),
            ["矢印", "や印", "ヤジルシ", "→", "←", "↑", "↓", "⇒", "⇔", "野次る"])
        let tierB = promote(base, tier: .b, dictionary: dictionary)
        // Bティアは、挿入位置の普通の語 (野次る、1ノード) をさらに飛ばす
        XCTAssertEqual(tierB.clientCandidates.map(\.text), ["矢印", "や印", "ヤジルシ", "野次る", "→", "←", "↑"])
    }

    /// ライブ変換の候補の直後を挿入位置とし、-1や3件未満でも保護範囲を変えない
    func testLiveCandidateIsProtected() {
        let live = promote(words(["a", "b", "c", "d", "e", "live", "f", "↓"]), live: 5, tier: .a, dictionary: ["→"])
        XCTAssertEqual(live.liveTextIndex, 5)
        XCTAssertEqual(live.clientCandidates.map(\.text), ["a", "b", "c", "d", "e", "live", "→", "↓", "f"])

        let noLive = promote(words(["a", "b", "c", "d"]), tier: .a, dictionary: ["→"])
        XCTAssertEqual(noLive.liveTextIndex, -1)
        XCTAssertEqual(noLive.clientCandidates.map(\.text), ["a", "b", "c", "→", "d"])

        let fewer = promote(words(["a", "b"]), live: 0, tier: .b, dictionary: ["↓"])
        XCTAssertEqual(fewer.clientCandidates.map(\.text), ["a", "b", "↓"])
        XCTAssertEqual(fewer.liveTextIndex, 0)
    }

    /// 2つの候補列の長さが異なる場合は、何も変えない
    func testMismatchedListsAreUnchanged() {
        let entries = words(["a", "b", "c", "d"])
        let result = SymbolCandidatePromotion.apply(
            clientCandidates: entries.map(\.client), serverCandidates: Array(entries.map(\.server).dropLast()),
            liveTextIndex: -1, readingLength: 3, remainingReading: "", pageSize: 9, tier: .a, dictionarySymbols: ["→"])
        XCTAssertEqual(result.clientCandidates.map(\.text), ["a", "b", "c", "d"])
    }

    // MARK: 誤字訂正の候補群

    /// 先頭の誤字訂正候補群の後ろへ入れ、群が無ければ先頭3件の直後へ戻り、1件分の余地を優先する
    func testTypoCorrectionGroupIsProtected() {
        let group = [converter("下")] + [typo("訂1"), typo("訂2"), typo("訂3")] + [converter("子た", nodes: 2)]
        let protected = promote(group, live: 0, tier: .b, dictionary: ["↓"])
        XCTAssertEqual(protected.clientCandidates.map(\.text), ["下", "訂1", "訂2", "訂3", "↓", "子た"])
        XCTAssertEqual(protected.liveTextIndex, 0)
        XCTAssertEqual(protected.clientCandidates[Int(protected.liveTextIndex)].text, "下")

        let fallback = promote(words(["下", "訂1", "訂2", "訂3", "舌"]), live: 0, tier: .a, dictionary: ["↓"])
        XCTAssertEqual(fallback.clientCandidates.map(\.text), ["下", "訂1", "訂2", "↓", "訂3", "舌"])

        let roomyEntries = [converter("下")] + [typo("訂1"), typo("訂2"), typo("訂3")] + words(["上位", "下位", "舌"])
        let tight = promote(roomyEntries, live: 0, pageSize: 4, tier: .b, dictionary: ["↓"])
        XCTAssertEqual(tight.clientCandidates.map(\.text).prefix(4), ["下", "訂1", "訂2", "訂3"])
        // 挿入位置4はページの外なので、連続する普通の語を全て飛ばす
        XCTAssertEqual(tight.clientCandidates.map(\.text).suffix(4), ["上位", "下位", "舌", "↓"])
        // 挿入位置4がページ内 (ページサイズ5) なら、普通の語を飛ばさずページ内の最後の枠へ入れる
        let roomy = promote(roomyEntries, live: 0, pageSize: 5, tier: .b, dictionary: ["↓"])
        XCTAssertEqual(roomy.clientCandidates.map(\.text).prefix(5), ["下", "訂1", "訂2", "訂3", "↓"])
    }

    // MARK: Bティアの普通の語の保護

    /// 保護するのは、全読み・1ノード・かなのみでない・記号でない・学習注釈なしの.fromConverter候補だけ (英字のみを含む)
    func testProtectedOrdinaryWordTruthTable() {
        let cases: [(Entry, Bool, String)] = [
            (converter("下"), true, "漢字1ノード"),
            (converter("ue"), true, "英字1ノード"),
            (converter("シタ"), false, "かな1ノード"),
            (converter("○"), false, "記号1ノード"),
            (converter("下", learned: true), false, "学習注釈あり"),
            (converter("飽ける", nodes: 2), false, "2ノード"),
            (converter("下", rubyCount: 2), false, "部分読み"),
            (typo("下"), false, "誤字訂正"),
            (emoji("👇"), false, "注入候補"),
        ]
        for (entry, expected, label) in cases {
            XCTAssertEqual(
                SymbolCandidatePromotion.isProtectedOrdinaryWord(
                    entry.server, client: entry.client, readingLength: Self.readingLength),
                expected, label)
        }

        // 実測した候補列で、保護しない候補の手前へ記号を入れる位置を固定する
        let behaviors: [(name: String, entries: [Entry], dictionary: [String], expected: [String])] = [
            ("した のかな1ノード", words(["下", "舌", "した", "シタ"]) + [converter("知た", nodes: 2), converter("👇"), converter("↓")],
             ["↓"], ["下", "舌", "した", "↓", "シタ", "知た", "👇"]),
            ("かど のかな表記", words(["角", "門", "過度", "かど"]), ["□"], ["角", "門", "過度", "□", "かど"]),
            ("記号1ノード", words(["丸", "円", "まる", "麻流", "○", "マル"]), ["●"], ["丸", "円", "まる", "麻流", "●", "○", "マル"]),
            ("うえ の英字1ノード", words(["上", "植え", "飢え", "上位", "ue", "ウエ"]), ["↑"], ["上", "植え", "飢え", "上位", "ue", "↑", "ウエ"]),
            ("あける の2ノード", words(["開ける", "明ける", "空ける"]) + [converter("飽ける", nodes: 2)] + words(["アケル"]),
             ["□"], ["開ける", "明ける", "空ける", "□", "飽ける", "アケル"]),
            ("やじるし の2ノード連結", words(["矢印", "野次るし", "ヤジるし"]) + ["や印", "野次る氏"].map { converter($0, nodes: 2) },
             ["→"], ["矢印", "野次るし", "ヤジるし", "→", "や印", "野次る氏"]),
            ("非連続の普通の語", words(["a1", "a2", "a3", "下位", "シタ", "下方"]), ["↓"], ["a1", "a2", "a3", "下位", "↓", "シタ", "下方"]),
        ]
        for behavior in behaviors {
            let result = promote(behavior.entries, tier: .b, dictionary: behavior.dictionary)
            XCTAssertEqual(result.clientCandidates.map(\.text), behavior.expected, behavior.name)
        }
        guard case .fromConverter = promote(behaviors[0].entries, tier: .b, dictionary: ["↓"]).serverCandidates[3] else {
            return XCTFail("全読みの既存候補を移す")
        }
    }

    /// ページ内の挿入位置では1記号分の枠を残すよう飛ばす件数を制限し、ページの外では連続する普通の語を全て飛ばす
    func testFirstPageRoomForPageSizes() {
        let entries = words(["w0", "w1", "w2", "w3", "w4", "w5", "w6", "w7", "w8", "w9", "w10"])
        let expectedIndices: [(pageSize: Int, live: Int32, index: Int)] = [
            (9, -1, 8), (10, -1, 9), (4, -1, 3), (3, -1, 11), (2, -1, 11), (1, -1, 11),
            // ライブ変換の候補がページの外 (index 9) の場合
            (9, 9, 11),
        ]
        for (pageSize, live, index) in expectedIndices {
            let result = promote(entries, live: live, pageSize: pageSize, tier: .b, dictionary: ["↓"])
            XCTAssertEqual(result.clientCandidates.firstIndex { $0.text == "↓" }, index, "pageSize \(pageSize)")
            XCTAssertEqual(result.liveTextIndex, live)
        }
    }

    // MARK: 同じ表記の扱い

    /// 部分読みだけの同表記は移動も追加もせず、全読みは移して再利用し、保護・注入済みの表記は動かさない
    func testPartialReadingOnlyDuplicateIsSkipped() {
        let partial = promote(words(["a", "b", "c", "d"]) + [converter("↓", rubyCount: 1)], tier: .b, dictionary: ["↓", "↑"])
        XCTAssertEqual(partial.clientCandidates.map(\.text), ["a", "b", "c", "d", "↑", "↓"])
        XCTAssertEqual(partial.serverCandidates.filter(Self.isSymbolEntry).count, 1)

        let full = promote(words(["a", "b", "c", "d", "e"]) + [converter("↓", rubyCount: 1), converter("↓")], tier: .a, dictionary: ["↓"])
        XCTAssertEqual(full.clientCandidates.map(\.text), ["a", "b", "c", "↓", "d", "e", "↓"])
        guard case .fromConverter(let moved) = full.serverCandidates[3] else { return XCTFail("移した候補") }
        XCTAssertEqual(moved.rubyCount, Self.readingLength)

        let skipped = promote(words(["→", "b", "c", "d"]) + [emoji("❤")], tier: .a, dictionary: ["→", "❤", "☆"])
        XCTAssertEqual(skipped.clientCandidates.map(\.text), ["→", "b", "c", "☆", "d", "❤"])

        let headDuplicate = promote(words(["→", "b", "c", "d", "→", "e"]), tier: .a, dictionary: [])
        XCTAssertEqual(headDuplicate.clientCandidates.map(\.text), ["→", "b", "c", "d", "→", "e"])

        let injectedDuplicate = promote(
            words(["a", "b", "c", "d"]) + [date("↓"), converter("↓"), converter("※")], tier: .a, dictionary: [])
        XCTAssertEqual(injectedDuplicate.clientCandidates.map(\.text), ["a", "b", "c", "※", "d", "↓", "↓"])
    }

    /// 新規候補のsubHiraganaは残りの読みと一致し、学習の注釈を持たない
    func testNewCandidatesCarryRemainingReading() {
        let result = promote(words(["a", "b", "c"]), tier: .a, dictionary: ["「」"])
        XCTAssertEqual(result.clientCandidates[3].subHiragana, Self.remaining)
        XCTAssertFalse(result.clientCandidates[3].hasLearningEntry_p)
        guard case .fromSymbol(let word, let count) = result.serverCandidates[3] else { return XCTFail("新規候補") }
        XCTAssertEqual(word, "「」")
        XCTAssertEqual(count, .surfaceCount(Self.readingLength))
    }

    /// 上限外の補助記号は最初の部分読み候補の直前 (無ければ先頭ページの後ろ) へ回し、他の注入候補は動かさず順序を保つ
    func testLeftoversGoBeforeFirstPartialReading() {
        let dictionary = (0..<12).map { String(Unicode.Scalar(0x2190 + $0)!) }
        let partial = converter("p", rubyCount: 2)
        let result = promote(words(["a", "b", "c", "d"]) + [partial, emoji("😀")], tier: .a, dictionary: dictionary)
        XCTAssertEqual(
            result.clientCandidates.map(\.text),
            ["a", "b", "c"] + dictionary.prefix(6) + ["d"] + dictionary.suffix(6) + ["p", "😀"])

        // 保護範囲の中の部分読み候補は境界にしない
        let protectedPartial = promote(
            [converter("x", rubyCount: 1)] + words(["a", "b", "c", "d"]) + [partial], tier: .a, dictionary: dictionary)
        XCTAssertEqual(
            protectedPartial.clientCandidates.map(\.text),
            ["x", "a", "b"] + dictionary.prefix(6) + ["c", "d"] + dictionary.suffix(6) + ["p"])

        // 部分読み候補が1ページ目にあれば、上限外の記号と絵文字もページの中で、その直前に入れる
        let inPage = promote(
            words(["a", "b", "c", "d"]) + [partial, converter("q", rubyCount: 1), emoji("😀")],
            pageSize: 12, tier: .a, dictionary: dictionary)
        let placed = CandidatePlacement.moveEmojiBeforePartialReadings(
            clientCandidates: inPage.clientCandidates, serverCandidates: inPage.serverCandidates,
            liveTextIndex: -1, readingLength: Self.readingLength)
        XCTAssertEqual(placed.clientCandidates.map(\.text), placed.serverCandidates.map(Self.text))
        XCTAssertEqual(
            placed.clientCandidates.map(\.text),
            ["a", "b", "c"] + dictionary.prefix(6) + ["d"] + dictionary.suffix(6) + ["😀", "p", "q"])

        // 部分読み候補が無い場合は、先頭ページより後ろかつ最初の絵文字の前に入れる
        let fullOnly = promote(
            words(["a", "b", "c", "d", "e", "f", "g", "h", "i"]) + [emoji("😀")], tier: .a, dictionary: dictionary)
        XCTAssertEqual(
            fullOnly.clientCandidates.map(\.text),
            ["a", "b", "c"] + dictionary.prefix(6) + ["d", "e", "f", "g", "h", "i"] + dictionary.suffix(6) + ["😀"])

        // 部分読み候補が無ければ、絵文字が早い位置にあっても、上限外の記号はページの外 (index 9以降) に入れる
        let earlyEmoji = [emoji("😀")] + words(["a", "b", "c", "d", "e", "f", "g", "h"])
        let early = promote(earlyEmoji, tier: .a, dictionary: dictionary).clientCandidates.map(\.text)
        XCTAssertEqual(early.firstIndex(of: dictionary[6]), 9)
        XCTAssertEqual(Array(early.prefix(9)), ["😀", "a", "b"] + dictionary.prefix(6))

        // 繰り上げ後の候補数がページサイズ未満の場合は、上限外の補助記号を足さない
        let belowPage = promote(words(["a", "b"]), tier: .a, dictionary: dictionary)
        XCTAssertEqual(belowPage.clientCandidates.map(\.text), ["a", "b"] + dictionary.prefix(6))

        // 辞書に無いコンバータ由来の記号は辞書の記号の後ろへ元の順で入れ、上限外は元の順序を保つ
        let converterSymbols = promote(words(["a", "b", "c", "d", "※", "e", "♪", "☆"]), tier: .b, dictionary: ["→"])
        XCTAssertEqual(converterSymbols.clientCandidates.map(\.text), ["a", "b", "c", "d", "→", "※", "♪", "e", "☆"])

        // 他の注入候補は動かさず、相互の順序を保つ
        let injected = promote(
            words(["今日", "京", "きょう"]) + [date("2026年11月16日"), date("2026-11-16")] + words(["→"]),
            tier: .b, dictionary: ["☆"])
        XCTAssertEqual(
            injected.clientCandidates.map(\.text), ["今日", "京", "きょう", "☆", "→", "2026年11月16日", "2026-11-16"])
    }

    // MARK: 絵文字の位置

    /// 絵文字は元の順のまま最初の部分読み候補の直前へ移り、部分読み候補が無ければ動かない
    func testEmojiMovesBeforeFirstPartialReading() {
        func place(_ entries: [Entry], live: Int32 = -1) -> [String] {
            let result = CandidatePlacement.moveEmojiBeforePartialReadings(
                clientCandidates: entries.map(\.client), serverCandidates: entries.map(\.server),
                liveTextIndex: live, readingLength: Self.readingLength)
            XCTAssertEqual(result.clientCandidates.map(\.text), result.serverCandidates.map(Self.text))
            return result.clientCandidates.map(\.text)
        }
        let partials = [converter("p", rubyCount: 2), converter("q", rubyCount: 1)]
        XCTAssertEqual(
            place(words(["a", "b", "c", "d"]) + partials + [emoji("😀"), emoji("😺")]),
            ["a", "b", "c", "d", "😀", "😺", "p", "q"])

        // 先頭3件の中の部分読み候補は境界にせず、1ページ目でも保護範囲の後ろの部分読み候補の直前へ移す
        XCTAssertEqual(
            place([partials[0]] + words(["a", "b"]) + [partials[1], emoji("😀")]),
            ["p", "a", "b", "😀", "q"])

        // ライブ変換の候補までは保護する
        XCTAssertEqual(
            place(words(["a", "b", "c"]) + [partials[0]] + words(["d"]) + [partials[1], emoji("😀")], live: 4),
            ["a", "b", "c", "p", "d", "😀", "q"])

        // 部分読み候補が無ければ動かさない
        XCTAssertEqual(place(words(["a", "b", "c", "d"]) + [emoji("😀")]), ["a", "b", "c", "d", "😀"])
    }
}
