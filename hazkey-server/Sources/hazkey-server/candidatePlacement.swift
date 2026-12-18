import KanaKanjiConverterModule

/// 通常変換の最終候補列で、補助記号辞書の残りの記号と絵文字の置き場所を決める
///
/// 置き場所は、保護範囲より後ろで、最初の部分読み候補の直前とする
///
/// 部分読み候補は、rubyCountがカーソルまでの読みの文字数未満の.fromConverter候補とする
///
/// - Note: 部分読み候補の判定は表示位置を決めるためだけに使い、確定時の消費量は各候補のcomposingCountに従う
enum CandidatePlacement {
    /// 保護範囲の終わりの位置を返す
    ///
    /// 保護範囲は、先頭SymbolCandidatePromotion.protectedCount件・ライブ変換の候補・先頭の誤字訂正候補群とする
    ///
    /// - Parameters:
    ///   - serverCandidates: サーバ側の候補列
    ///   - liveTextIndex: ライブ変換の候補の位置 (-1は該当なし)
    /// - Returns: 保護範囲の直後の位置 (候補数を超えない)
    static func protectedEnd(of serverCandidates: [DisplayedCandidate], liveTextIndex: Int32) -> Int {
        let count = serverCandidates.count
        var typoGroupEnd = 0
        if let first = serverCandidates.firstIndex(where: isTypoCorrection) {
            typoGroupEnd = first
            while typoGroupEnd < count && isTypoCorrection(serverCandidates[typoGroupEnd]) { typoGroupEnd += 1 }
        }
        let liveEnd = liveTextIndex < 0 ? 0 : Int(liveTextIndex) + 1
        return min(count, max(SymbolCandidatePromotion.protectedCount, liveEnd, typoGroupEnd))
    }

    /// 指定した位置以降で、最初の部分読み候補の位置を返す
    ///
    /// - Parameters:
    ///   - serverCandidates: サーバ側の候補列
    ///   - readingLength: カーソルまでの読みの文字数
    ///   - lowerBound: 探し始める位置
    /// - Returns: 最初の部分読み候補の位置 (無い場合はnil)
    static func firstPartialReadingIndex(
        in serverCandidates: [DisplayedCandidate], readingLength: Int, from lowerBound: Int
    ) -> Int? {
        guard lowerBound < serverCandidates.count else { return nil }
        return (max(0, lowerBound)..<serverCandidates.count).first { index in
            guard case .fromConverter(let candidate) = serverCandidates[index] else { return false }
            return candidate.rubyCount < readingLength
        }
    }

    /// 最初の部分読み候補より後ろにある絵文字を、元の順のまま、その部分読み候補の直前へ移す
    ///
    /// 記号の繰り上げの後に呼ぶため、絵文字は補助記号辞書の残りの記号の後ろになる
    ///
    /// 部分読み候補が無い場合と、2つの候補列の長さが異なる場合は、入力をそのまま返す
    ///
    /// - Parameters:
    ///   - clientCandidates: クライアント向けの候補列
    ///   - serverCandidates: clientCandidatesと同じ位置で対応するサーバ側の候補列
    ///   - liveTextIndex: ライブ変換の候補の位置 (-1は該当なし)
    ///   - readingLength: カーソルまでの読みの文字数
    /// - Returns: 並べ替えた2つの候補列
    /// - Note: 移す先は保護範囲より後ろのため、ライブ変換の候補の位置は変わらない
    static func moveEmojiBeforePartialReadings(
        clientCandidates: [Hazkey_Commands_CandidatesResult.Candidate],
        serverCandidates: [DisplayedCandidate],
        liveTextIndex: Int32,
        readingLength: Int
    ) -> (clientCandidates: [Hazkey_Commands_CandidatesResult.Candidate], serverCandidates: [DisplayedCandidate]) {
        guard clientCandidates.count == serverCandidates.count,
            let boundary = firstPartialReadingIndex(
                in: serverCandidates, readingLength: readingLength,
                from: protectedEnd(of: serverCandidates, liveTextIndex: liveTextIndex))
        else { return (clientCandidates, serverCandidates) }
        let emojiIndices = (boundary..<serverCandidates.count).filter { isEmoji(serverCandidates[$0]) }
        guard !emojiIndices.isEmpty else { return (clientCandidates, serverCandidates) }

        let emojiIndexSet = Set(emojiIndices)
        let order =
            Array(0..<boundary) + emojiIndices
            + (boundary..<serverCandidates.count).filter { !emojiIndexSet.contains($0) }
        return (order.map { clientCandidates[$0] }, order.map { serverCandidates[$0] })
    }

    private static func isTypoCorrection(_ candidate: DisplayedCandidate) -> Bool {
        if case .fromTypoCorrection = candidate { return true }
        return false
    }

    private static func isEmoji(_ candidate: DisplayedCandidate) -> Bool {
        if case .fromEmoji = candidate { return true }
        return false
    }
}
