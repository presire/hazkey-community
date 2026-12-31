import KanaKanjiConverterModule

/// 英字の名前を直接入力に置き換えた組成の写しと、写しの位置から元の組成の位置への対応
///
/// 利用者の打鍵列は書き換えず、変換の要求ごとに写しを作り直す
///
/// 変換エンジンの候補の消費数は写しの位置のため、必ず[consumption(for:)]で元の組成の消費数に直して使用する
final class RomanNameConversion {
    /// 名前を直接入力に置き換えた組成 (変換エンジンへ渡す)
    let composing: ComposingText
    /// 要求の全体を消費する、元の組成の消費数
    var fullCount: ComposingCount { origins[origins.count - 1] ?? .inputCount(0) }

    private let original: ComposingText
    /// 写しの入力要素の境界ごとの、元の組成の消費数 (名前の途中の境界はnil)
    private let origins: [ComposingCount?]
    /// 組成が名前で始まるかどうか
    let startsWithName: Bool
    /// 置き換えた名前の表記と、元の打鍵と、写しの入力要素での範囲 (左から順。直前に挿入した区切りを範囲に含む)
    private let names: [(surface: String, keys: [ComposingText.InputElement], range: Range<Int>)]

    /// 元の組成の消費数と、消費した後に残る読み
    struct Consumption {
        let count: ComposingCount
        let remainingReading: String
    }
    /// 計算済みの対応 (多くの候補が同じ消費数を持つ)
    private var consumptions: [(source: ComposingCount, result: Consumption?)] = []

    /// 日本語としても読める綴りの、2通りの読み
    struct Reading {
        let entry: RomanNameDictionary.Entry
        /// 名前の前後の読み
        let before: String
        let after: String
        /// 名前の表記 (直後の数字を含む)
        let surface: String
        /// 全体を日本語として読んだ場合の読み
        let japanese: String

        /// 名前にした場合の読み
        var name: String { before + surface + after }
    }

    /// 名前の方が文脈に合う度合いを返す処理 (0より大きい場合は名前の方が合う。判定できない場合はnil)
    typealias NameScore = (Reading) -> Float?

    /// 日本語を選んだ場合に、名前を2番目に出す度合いの範囲
    static let offeredScoreMargin: Float = 6

    /// 日本語か名前かの判定に使用する、綴りの後ろの読みの文字数
    ///
    /// 判定の結果を使い回せるように、これより後ろを入力しても判定を変えない
    static let maxFollowingReadingLength = 8

    /// 見つけた名前
    private struct Match {
        /// 要求の組成での入力要素の範囲
        let range: Range<Int>
        /// 表記 (直後の数字を含む)
        let surface: String
        /// 直前の未確定の[n]を[ん]に確定する区切りが必要かどうか
        let needsSeparator: Bool
        /// 日本語としても読める綴りかどうか
        let isAmbiguous: Bool
    }

    /// 要求の組成から名前を探して作った写し
    struct Selection {
        /// 1番目に出す変換の写し (名前にしない場合はnil)
        let chosen: RomanNameConversion?
        /// 選ばなかった方を2番目に出すかどうか (入力中は常にfalse)
        let hasAlternative: Bool
        /// 選ばなかった方の写し (日本語のみの場合はnil)
        let alternative: RomanNameConversion?
    }

    /// 要求の組成から名前を探して写しを作る
    ///
    /// 日本語としても読める綴りがある場合は、選ばなかった方も返す
    ///
    /// - Parameters:
    ///   - request: 変換の対象の組成 ([original]の全体、またはカーソルまでの部分)
    ///   - original: 元の組成の全体
    ///   - dictionary: 名前の辞書
    ///   - inputStyle: 現在の入力テーブルの入力方式 (これ以外の方式の打鍵は照合しない)
    ///   - fixedReadingLength: 先頭に固定した候補の読みの長さ (この範囲から始まる名前は変換しない)
    ///   - isTyping: 入力中の要求かどうか ([Space]等の変換ではfalse)
    ///   - nameScore: 日本語の読みと重なる綴りを文脈で判定する処理 (nilの場合は、日本語では打たない並びの綴りのみを名前にする)
    static func select(
        request: ComposingText, original: ComposingText, dictionary: RomanNameDictionary,
        inputStyle: InputStyle, fixedReadingLength: Int = 0, isTyping: Bool = false, nameScore: NameScore? = nil
    ) -> Selection {
        let typed = restoringTypedKeys(in: request.input, inputStyle: inputStyle)
        func find(offersRejected: Bool) -> [Match] {
            findNames(
                in: typed.elements, dictionary: dictionary, inputStyle: inputStyle,
                fixedReadingLength: fixedReadingLength, isTyping: isTyping, offersRejected: offersRejected,
                nameScore: nameScore, minimumScore: offersRejected ? -offeredScoreMargin : 0)
        }
        func conversion(_ matches: [Match]) -> RomanNameConversion? {
            let matches = matches.map {
                Match(
                    range: typed.positions[$0.range.lowerBound]..<(typed.positions[$0.range.upperBound - 1] + 1),
                    surface: $0.surface, needsSeparator: $0.needsSeparator, isAmbiguous: $0.isAmbiguous)
            }
            return RomanNameConversion(request: request, original: original, matches: matches, inputStyle: inputStyle)
        }
        let matches = find(offersRejected: false)
        let chosen = conversion(matches)
        guard !isTyping else { return Selection(chosen: chosen, hasAlternative: false, alternative: nil) }
        if chosen != nil, matches.contains(where: \.isAmbiguous) {
            let sure = matches.filter { !$0.isAmbiguous }
            return Selection(chosen: chosen, hasAlternative: true, alternative: conversion(sure))
        }
        let offered = find(offersRejected: true)
        let alternative = offered.contains(where: \.isAmbiguous) ? conversion(offered) : nil
        return Selection(chosen: chosen, hasAlternative: alternative != nil, alternative: alternative)
    }

    /// 名前を置き換えた写しを作る
    ///
    /// - Returns: 名前が無い場合や、写しが組成の保持上限を超える場合はnil
    private init?(request: ComposingText, original: ComposingText, matches: [Match], inputStyle: InputStyle) {
        guard !matches.isEmpty else { return nil }

        // カーソルがかなの途中にある要求では、カーソルを含むかなの打鍵が、かなの文字に置き換わっている
        // その範囲の境界は打鍵の数に直せないため、置き換わる前の境界からの文字数で表す
        let commonCount = zip(request.input, original.input).prefix { $0 == $1 }.count
        func origin(_ boundary: Int) -> ComposingCount {
            guard boundary > commonCount else { return .inputCount(boundary) }
            let characterCount = request.input[commonCount..<boundary].filter { $0.piece != .compositionSeparator }.count
            guard characterCount > 0 else { return .inputCount(commonCount) }
            return .composite(lhs: .inputCount(commonCount), rhs: .surfaceCount(characterCount))
        }

        var elements: [ComposingText.InputElement] = []
        var origins: [ComposingCount?] = [origin(0)]
        var names: [(surface: String, keys: [ComposingText.InputElement], range: Range<Int>)] = []
        var index = 0
        for match in matches {
            while index < match.range.lowerBound {
                elements.append(request.input[index])
                index += 1
                origins.append(origin(index))
            }
            let start = elements.count
            if match.needsSeparator {
                elements.append(.init(piece: .compositionSeparator, inputStyle: inputStyle))
                origins.append(origin(index))
            }
            for character in match.surface {
                elements.append(.init(character: character, inputStyle: .direct))
                origins.append(nil)
            }
            index = match.range.upperBound
            origins[origins.count - 1] = origin(index)
            names.append((match.surface, Array(request.input[match.range]), start..<elements.count))
        }
        while index < request.input.count {
            elements.append(request.input[index])
            index += 1
            origins.append(origin(index))
        }

        var composing = ComposingText()
        composing.insertAtCursorPosition(elements)
        guard !HazkeyServerState.exceedsComposingLimit(composing) else { return nil }
        self.composing = composing
        self.original = original
        self.origins = origins
        self.startsWithName = matches[0].range.lowerBound == 0
        self.names = names
    }

    /// 候補を固定した後の組成を作る
    ///
    /// 候補の範囲の名前を英字の直接入力に置き換え、範囲より後ろは元の打鍵のまま残す。カーソルの末尾からの文字数は変えない
    ///
    /// - Parameter candidate: 写しを変換した候補
    /// - Returns: 固定後の組成と、解除した時に元の打鍵へ戻す名前 (候補が名前の途中で切れる場合はnil)
    func pinning(_ candidate: Candidate) -> (text: ComposingText, names: [PinnedRomanName])? {
        guard let count = originalCount(for: candidate.composingCount) else { return nil }
        var rest = original
        rest.prefixComplete(composingCount: count)
        var copyRest = composing
        copyRest.prefixComplete(composingCount: candidate.composingCount)

        var text = composing
        text.deleteBackwardFromCursorPosition(count: copyRest.convertTarget.count)
        let pinnedCount = text.input.count
        text.insertAtCursorPosition(rest.input)
        _ = text.moveCursorFromCursorPosition(
            count: original.convertTargetCursorPosition - original.convertTarget.count)
        let pinnedNames = names.filter { $0.range.upperBound <= pinnedCount }.map {
            PinnedRomanName(
                leading: Array(text.input[..<$0.range.upperBound]), start: $0.range.lowerBound, keys: $0.keys)
        }
        return (text, pinnedNames)
    }

    /// 誤字訂正の対象にする組成 (名前を訂正しないように、[TypoCorrector.maskCharacter]に置き換えたもの)
    ///
    /// - Note: 利用者の直接入力を含まない組成のみで使用する
    var typoCorrectionInput: ComposingText {
        var text = ComposingText()
        text.insertAtCursorPosition(composing.input.map {
            $0.inputStyle == .direct ? .init(character: TypoCorrector.maskCharacter, inputStyle: .direct) : $0
        })
        return text
    }

    /// 打ち間違いで、日本語の語の途中が名前の綴りと一致した疑いがあるかどうか ([ousmaseyou]の[うSMAせよう]等)
    ///
    /// 名前の直後の読みが、助詞ではないひらがなで始まるかどうかで判定する
    var mayBeInsideWord: Bool {
        typoCorrectionInput.convertTarget.split(separator: TypoCorrector.maskCharacter).dropFirst(startsWithName ? 0 : 1)
            .contains { following in
                following.first.map(("ぁ"..."ゖ").contains) ?? false
                    && !RomanNameDictionary.Entry.particles.contains { following.hasPrefix($0) }
            }
    }

    /// 名前の代わりに置くもの
    enum NameForm {
        /// 名前の表記
        case surface
        /// 元の打鍵
        case typed
        /// 辞書にある名前 (辞書に無い名前は1文字ずつに分かれて点数が下がるため、日本語の変換と点数を比べる場合に使用する)
        case dictionaryWord
    }

    /// [typoCorrectionInput]や、それを訂正した組成の、名前の部分を元に戻す
    ///
    /// - Parameters:
    ///   - text: 名前を[TypoCorrector.maskCharacter]に置き換えた組成
    ///   - form: 名前の代わりに置くもの
    func restoringNames(in text: ComposingText, as form: NameForm) -> ComposingText {
        var elements: [ComposingText.InputElement] = []
        var remaining = names[...]
        var maskedCount = 0
        for element in text.input {
            guard element.piece == .character(TypoCorrector.maskCharacter), let name = remaining.first else {
                elements.append(element)
                continue
            }
            if maskedCount == 0 {
                switch form {
                case .surface: elements += name.surface.map { .init(character: $0, inputStyle: .direct) }
                case .typed: elements += name.keys
                case .dictionaryWord: elements += "NEC".map { .init(character: $0, inputStyle: .direct) }
                }
            }
            maskedCount += 1
            if maskedCount == name.surface.count {
                remaining = remaining.dropFirst()
                maskedCount = 0
            }
        }
        var restored = ComposingText()
        restored.insertAtCursorPosition(elements)
        return restored
    }

    /// 写しの消費数を、元の組成の消費数と残りの読みに直す
    ///
    /// - Parameter source: 写しを変換した候補の消費数
    /// - Returns: 名前の途中で切れる場合や対応する位置が無い場合はnil
    func consumption(for source: ComposingCount) -> Consumption? {
        if let known = consumptions.first(where: { $0.source == source }) { return known.result }
        let result = originalCount(for: source).map {
            Consumption(count: $0, remainingReading: remainingReading(after: $0))
        }
        consumptions.append((source, result))
        return result
    }

    /// 写しの消費数を、元の組成の消費数に直す
    ///
    /// - Parameter count: 写しを変換した候補の消費数
    /// - Returns: 元の組成の消費数、名前の途中で切れる場合や対応する位置が無い場合はnil
    func originalCount(for count: ComposingCount) -> ComposingCount? {
        var rest = composing
        rest.prefixComplete(composingCount: count)
        if rest.isEmpty { return fullCount }
        let keptCount = zip(rest.input.reversed(), composing.input.reversed()).prefix { $0 == $1 }.count
        guard keptCount < rest.input.count else { return origins[composing.input.count - keptCount] }
        // かなの途中で切れた場合は、残りの先頭の打鍵がかなの文字に置き換わる
        // 切れたかなの始まりの境界と、そこからの文字数で表す
        let cutSurface = composing.convertTarget.count - rest.convertTarget.count
        guard let start = composing.inputIndexToSurfaceIndexMap().filter({ $0.value < cutSurface }).max(by: { $0.key < $1.key }),
            case .inputCount(let inputCount)? = origins[start.key]
        else { return nil }
        return .composite(lhs: .inputCount(inputCount), rhs: .surfaceCount(cutSurface - start.value))
    }

    /// 元の組成を消費した後に残る読みを返す
    ///
    /// - Parameter count: 元の組成の消費数
    func remainingReading(after count: ComposingCount) -> String {
        var rest = original
        rest.prefixComplete(composingCount: count)
        return rest.toHiragana()
    }

    /// 名前を途中で切らずに、先頭の文節と先頭の語を確定する候補を作る
    ///
    /// 変換エンジンの辞書に無い名前は1文字ずつの語になり、文節の候補が名前の途中で切れるため、名前を1語にまとめて作り直す。
    /// 名前で始まる場合は、「の設定」等の助詞で始まる語を助詞の後ろで区切る
    ///
    /// - Parameter candidate: 写しの読み全体を変換した候補
    /// - Returns: 先頭の文節の候補と先頭の語の候補 (読み全体を覆う場合はnil)
    func leadingParts(of candidate: Candidate) -> (clause: Candidate?, word: Candidate?) {
        var words: [DicdataElement] = []
        var pending: DicdataElement?
        var readingLength = 0
        for element in candidate.data {
            readingLength += element.ruby.count
            let word = pending.map {
                DicdataElement(
                    word: $0.word + element.word, ruby: $0.ruby + element.ruby, lcid: $0.lcid, rcid: element.rcid,
                    mid: element.mid, value: $0.value() + element.value())
            } ?? element
            if consumption(for: .surfaceCount(readingLength)) == nil {
                pending = word
            } else {
                pending = nil
                words.append(word)
            }
        }
        func part(_ data: some Collection<DicdataElement>) -> Candidate? {
            let part = Candidate.makePrefixClauseCandidate(data: data)
            return part.rubyCount > 0 && part.rubyCount < candidate.rubyCount ? part : nil
        }
        var clause = Candidate.makePrefixClauseCandidate(data: words).data
        if startsWithName {
            for index in clause.indices.dropFirst() {
                guard let particle = Self.leadingParticle(of: clause[index]) else { continue }
                clause = clause[..<index] + [particle]
                break
            }
        }
        return (part(clause), part(words.prefix(1)))
    }

    /// 「の設定」等の助詞で始まる1語から、助詞の部分を取り出す
    ///
    /// - Returns: 助詞で始まらない場合や、「ではなく」等のひらがなのみの語の場合はnil
    private static func leadingParticle(of element: DicdataElement) -> DicdataElement? {
        // 「のご」等の接頭辞で終わる語 (品詞ID 560) は、ひらがなのみでも後ろの語へ続く
        guard element.rcid == 560 || element.word.unicodeScalars.contains(where: { !(0x3041...0x3096).contains($0.value) }),
            let particle = RomanNameDictionary.Entry.particles
                .filter({ element.word.hasPrefix($0) && element.ruby.hasPrefix($0.toKatakana()) })
                .max(by: { $0.count < $1.count }),
            particle.count < element.word.count, particle.count < element.ruby.count
        else { return nil }
        return DicdataElement(
            word: particle, ruby: particle.toKatakana(), cid: element.lcid, mid: element.mid, value: element.value())
    }

    /// 途中の編集で変換エンジンが変えた打鍵を、最初から打った場合の打鍵に戻す
    ///
    /// 編集した位置の区切りを除き、かなに置き換わった[ん]を[n]に戻す (読みが変わる場合は戻さない)
    ///
    /// - Returns: 戻した打鍵と、それぞれの元の位置
    private static func restoringTypedKeys(
        in input: [ComposingText.InputElement], inputStyle: InputStyle
    ) -> (elements: [ComposingText.InputElement], positions: [Int]) {
        var elements = input
        var positions = Array(input.indices)
        // 途中の編集で変換エンジンが使用する入力方式
        let frozen = InputStyle.mapped(id: .empty)
        guard input.contains(where: { $0.inputStyle == frozen }) else { return (elements, positions) }

        let end = ComposingText.InputElement(piece: .compositionSeparator, inputStyle: inputStyle)
        // ローマ字の1かなは8打鍵より短いため、前後の8打鍵のみを比べる
        func keepsReading(at index: Int, replacedWith replacement: [ComposingText.InputElement]) -> Bool {
            let before = elements[max(0, index - 8)..<index]
            let after = elements[(index + 1)..<min(elements.count, index + 9)] + [end]
            return reading(of: before + [elements[index]] + after) == reading(of: before + replacement + after)
        }
        for index in elements.indices.reversed()
        where elements[index] == .init(piece: .compositionSeparator, inputStyle: frozen) && keepsReading(at: index, replacedWith: []) {
            elements.remove(at: index)
            positions.remove(at: index)
        }
        let n = ComposingText.InputElement(character: "n", inputStyle: inputStyle)
        for index in elements.indices.reversed() where elements[index] == .init(character: "ん", inputStyle: frozen) {
            // 後ろの文字もかなに置き換わった場合 ([nwo]の[んを]等) は、区切りで[ん]に確定する
            guard let keys = [[n], [n, end]].first(where: { keepsReading(at: index, replacedWith: $0) }) else { continue }
            elements.replaceSubrange(index...index, with: keys)
            positions.replaceSubrange(index...index, with: keys.map { _ in positions[index] })
        }
        return (elements, positions)
    }

    /// 左から順に、同じ位置では長い名前を優先して、重ならない名前を探す
    ///
    /// - Parameter offersRejected: 僅差で日本語を選んだ綴りと、単独で打った日本語の語と同じ綴りも名前に含めるかどうか
    private static func findNames(
        in input: [ComposingText.InputElement], dictionary: RomanNameDictionary,
        inputStyle: InputStyle, fixedReadingLength: Int, isTyping: Bool, offersRejected: Bool, nameScore: NameScore?,
        minimumScore: Float
    ) -> [Match] {
        let keys = input.map { key(of: $0, inputStyle: inputStyle) }
        let end = input.lastIndex { $0.piece != .compositionSeparator }.map { $0 + 1 } ?? 0
        var matches: [Match] = []
        var index = 0
        search: while index < end {
            for entry in dictionary.matches(in: keys, from: index) {
                let upperBound = index + entry.spelling.utf8.count
                // 日本語としても読める綴りかどうかと、文脈で判定するかどうか
                let isAmbiguous: Bool
                let needsJudgement: Bool
                let isAlone = index == 0 && upperBound == end
                switch entry.placement {
                case .second:
                    guard !isAlone || offersRejected else { continue }
                    isAmbiguous = true
                    needsJudgement = !isAlone
                case .skip:
                    index = upperBound
                    continue search
                case .whole:
                    isAmbiguous = true
                    needsJudgement = !isAlone
                case .tail:
                    isAmbiguous = upperBound < end && keys[upperBound].map("aiueoy".utf8.contains) ?? false
                    needsJudgement = isAmbiguous
                case .first:
                    isAmbiguous = false
                    needsJudgement = false
                }
                guard let needsSeparator = separatorRequirement(
                    before: entry, reading: ArraySlice(input[(matches.last?.range.upperBound ?? 0)..<index]),
                    inputStyle: inputStyle),
                    fixedReadingLength == 0 || reading(of: input[..<index]).count >= fixedReadingLength
                else { continue }
                let digits = trailingDigits(in: input, from: upperBound, inputStyle: inputStyle)
                let range = index..<(upperBound + digits.count)
                let match: Match
                if entry.placement == .first {
                    match = Match(range: range, surface: entry.surface + digits, needsSeparator: needsSeparator, isAmbiguous: false)
                } else {
                    let judged = input[..<judgedEnd(in: input[..<end], after: range.upperBound)]
                    // 日本語では打たない打鍵の並びになる場合は、文脈によらず名前とする
                    let isUnreadable = needsJudgement
                        && leavesRomanLetter(range, in: judged[(matches.last?.range.upperBound ?? 0)...], inputStyle: inputStyle)
                    match = Match(
                        range: range, surface: entry.surface + digits,
                        needsSeparator: needsSeparator, isAmbiguous: isAmbiguous && !isUnreadable)
                    let reading = reading(of: entry, as: match, in: judged, after: matches, inputStyle: inputStyle)
                    guard canStandAsWord(reading) else { continue }
                    if needsJudgement {
                        guard !hasBetterRival(
                            than: reading, startingIn: index..<upperBound, keys: keys, input: judged, after: matches,
                            dictionary: dictionary, inputStyle: inputStyle, nameScore: nameScore)
                        else { continue }
                    }
                    if needsJudgement, !isUnreadable, !isFollowedByObjectParticle(range, in: keys[..<judged.endIndex]) {
                        // 入力中に日本語の読みが打ちかけのローマ字で終わる場合 ([yoros]の[よろs]) は、続きの打鍵を待つ
                        guard !isTyping || !endsWithRomanLetter(reading.japanese),
                            let score = nameScore?(reading), score > minimumScore
                        else { continue }
                    }
                }
                matches.append(match)
                index = upperBound + digits.count
                continue search
            }
            index += 1
        }
        return matches
    }

    /// 名前にした場合と日本語にした場合の読みを作る
    private static func reading(
        of entry: RomanNameDictionary.Entry, as match: Match, in input: ArraySlice<ComposingText.InputElement>,
        after matches: [Match], inputStyle: InputStyle
    ) -> Reading {
        Reading(
            entry: entry,
            before: reading(of: input[..<match.range.lowerBound], replacing: matches, inputStyle: inputStyle),
            after: reading(of: input[match.range.upperBound...], replacing: [], inputStyle: inputStyle),
            surface: match.surface,
            japanese: reading(of: input, replacing: matches, inputStyle: inputStyle))
    }

    /// 名前の前後の読みが、語の切れ目になり得るかどうかを調べる
    ///
    /// 日本語の語は[ん]や小さいかなで始まらず、名前の前の語は[っ]で終わらない ([canonnzou]の[ンゾウ]等を除く)
    private static func canStandAsWord(_ reading: Reading) -> Bool {
        let after = reading.after
        return reading.before.last != "っ"
            && !(after.first.map("んゃゅょぁぃぅぇぉゎー".contains) ?? false)
            && !["にゃ", "にょ"].contains(String(after.prefix(2)))
    }

    /// 途中から始まる名前や短い名前の方が文脈に合うかどうかを調べる ([atarashiimac]の[iMac]に対する[Mac]、[cdno]の[CDN]に対する[CD]等)
    private static func hasBetterRival(
        than chosen: Reading, startingIn starts: Range<Int>, keys: [UInt8?], input: ArraySlice<ComposingText.InputElement>,
        after matches: [Match], dictionary: RomanNameDictionary, inputStyle: InputStyle, nameScore: NameScore?
    ) -> Bool {
        starts.contains { start in
            dictionary.matches(in: keys, from: start).contains { entry in
                let upperBound = start + entry.spelling.utf8.count
                guard entry.placement != .skip, upperBound <= input.endIndex,
                    start > starts.lowerBound || entry.spelling.utf8.count < chosen.entry.spelling.utf8.count,
                    let needsSeparator = separatorRequirement(
                        before: entry, reading: input[(matches.last?.range.upperBound ?? 0)..<start],
                        inputStyle: inputStyle)
                else { return false }
                let match = Match(
                    range: start..<upperBound, surface: entry.surface, needsSeparator: needsSeparator, isAmbiguous: true)
                let reading = reading(of: entry, as: match, in: input, after: matches, inputStyle: inputStyle)
                guard canStandAsWord(reading), let score = nameScore?(reading), let chosenScore = nameScore?(chosen)
                else { return false }
                return score > chosenScore
            }
        }
    }

    /// 日本語か名前かの判定に使用する打鍵の終わりを返す
    ///
    /// 末尾の未確定のローマ字は、次の打鍵で変わるため含めない
    private static func judgedEnd(in input: ArraySlice<ComposingText.InputElement>, after start: Int) -> Int {
        var following = ComposingText()
        var end = start
        for index in start..<max(start, input.endIndex) {
            following.insertAtCursorPosition([input[index]])
            guard !endsWithRomanLetter(following.convertTarget) else { continue }
            guard following.convertTarget.count <= maxFollowingReadingLength else { break }
            end = index + 1
        }
        return end
    }

    /// 綴りを日本語として読むと、読みの途中にローマ字が残るかどうかを調べる ([nttni]の[んっtに]等)
    ///
    /// 末尾に残るローマ字は打ちかけと区別できないため、数えない
    ///
    /// - Parameters:
    ///   - range: 綴りの範囲
    ///   - input: 綴りの前後を含む打鍵
    ///   - inputStyle: 現在の入力テーブルの入力方式
    private static func leavesRomanLetter(
        _ range: Range<Int>, in input: ArraySlice<ComposingText.InputElement>, inputStyle: InputStyle
    ) -> Bool {
        func letterCount(_ reading: String) -> Int {
            let letters = reading.map { $0.isASCII && $0.isLetter }
            return letters[..<((letters.lastIndex(of: false) ?? -1) + 1)].count { $0 }
        }
        let separator = ComposingText.InputElement(piece: .compositionSeparator, inputStyle: inputStyle)
        // 綴りの前後に元から残るローマ字 (打ち間違い等) は、綴りの根拠にしない
        let before = reading(of: input[..<range.lowerBound] + [separator]).count { $0.isASCII && $0.isLetter }
        return letterCount(reading(of: input)) > before + letterCount(reading(of: input[range.upperBound...]))
    }

    /// 子音で終わる綴りの直後に[wo]が続くかどうかを調べる
    ///
    /// 日本語として読むと小さい[ぉ]になる ([raidwo]の[らいどぉ]等) が、日本語の[ふぉ]等は[fo]等と打つため、助詞の[を]とみなす
    private static func isFollowedByObjectParticle(_ range: Range<Int>, in keys: ArraySlice<UInt8?>) -> Bool {
        guard let last = keys[range.upperBound - 1], "dfghkqst".utf8.contains(last) else { return false }
        return keys[range.upperBound...].starts(with: "wo".utf8.map(Optional.some))
    }

    private static func endsWithRomanLetter(_ reading: String) -> Bool {
        reading.last.map { $0.isASCII && $0.isLetter } ?? false
    }

    /// 名前を表記に置き換えた読みを返す (末尾の[n]は[ん]に確定する)
    private static func reading(
        of input: ArraySlice<ComposingText.InputElement>, replacing matches: [Match], inputStyle: InputStyle
    ) -> String {
        let separator = ComposingText.InputElement(piece: .compositionSeparator, inputStyle: inputStyle)
        var elements: [ComposingText.InputElement] = []
        var index = input.startIndex
        for match in matches {
            elements += input[index..<match.range.lowerBound]
            if match.needsSeparator { elements.append(separator) }
            elements += match.surface.map { .init(character: $0, inputStyle: .direct) }
            index = match.range.upperBound
        }
        return reading(of: elements + input[index...] + [separator])
    }

    /// 名前の直前の打鍵が、名前を始められる位置かどうかを調べる
    ///
    /// 直前が未確定のローマ字の場合は、別の語の途中 ([trust]の[rust]等) のため名前にしない
    ///
    /// 直前が[n]のみの場合は[ん]として認めるが、名前が母音か[y]で始まる場合は通常の規則 ([nihona]は[にほな]) に合わせて名前にしない
    ///
    /// - Returns: 名前を始められない場合はnil、始められる場合は[n]を確定する区切りが必要かどうか
    private static func separatorRequirement(
        before entry: RomanNameDictionary.Entry, reading input: ArraySlice<ComposingText.InputElement>,
        inputStyle: InputStyle
    ) -> Bool? {
        let before = reading(of: input)
        guard let last = before.last, last.isASCII, last.isLetter else { return false }
        guard last == "n", let first = entry.spelling.utf8.first, !"aiueoy".utf8.contains(first) else { return nil }
        let resolved = reading(of: input + [.init(piece: .compositionSeparator, inputStyle: inputStyle)])
        return resolved == before.dropLast() + "ん" ? true : nil
    }

    /// 名前の直後の数字と、数字に挟まれた小数点を半角で返す
    private static func trailingDigits(
        in input: [ComposingText.InputElement], from start: Int, inputStyle: InputStyle
    ) -> String {
        var digits = ""
        var pendingPoint = false
        for element in input[start...] {
            guard element.inputStyle == inputStyle, let character = typedCharacter(of: element) else { break }
            if character.isASCII, character.isNumber {
                digits += (pendingPoint ? "." : "") + String(character)
                pendingPoint = false
            } else if character == ".", !digits.isEmpty, !pendingPoint {
                pendingPoint = true
            } else {
                break
            }
        }
        return digits
    }

    /// 組成の全体を英字の綴りとして返す
    ///
    /// - Returns: 照合の対象外の打鍵を含む場合はnil
    static func spelling(of composing: ComposingText, inputStyle: InputStyle) -> String? {
        let keys = composing.input.filter { $0.piece != .compositionSeparator }.map { key(of: $0, inputStyle: inputStyle) }
        return keys.contains(nil) ? nil : String(decoding: keys.compactMap { $0 }, as: UTF8.self)
    }

    /// 照合に使用する打鍵を返す
    ///
    /// - Returns: 現在の入力テーブルで打った英小文字と数字とハイフン、それ以外はnil
    private static func key(of element: ComposingText.InputElement, inputStyle: InputStyle) -> UInt8? {
        guard element.inputStyle == inputStyle, let key = typedCharacter(of: element)?.asciiValue,
            RomanNameDictionary.isKey(key),
            !RomanNameDictionary.isLetter(key) || element.piece == .character(Character(Unicode.Scalar(key)))
        else { return nil }
        return key
    }

    private static func typedCharacter(of element: ComposingText.InputElement) -> Character? {
        switch element.piece {
        case .character(let character): character
        case .key(_, let input, _): input
        case .compositionSeparator: nil
        }
    }

    private static func reading(of input: ArraySlice<ComposingText.InputElement>) -> String {
        var text = ComposingText()
        text.insertAtCursorPosition(Array(input))
        return text.convertTarget
    }
}

/// 候補の固定で英字の直接入力に置き換えた名前
struct PinnedRomanName {
    /// 組成の先頭から名前の終わりまでの入力要素
    let leading: [ComposingText.InputElement]
    /// 名前の始まりの入力要素の位置 (直前に挿入した区切りを含む)
    let start: Int
    /// 元の打鍵
    let keys: [ComposingText.InputElement]

    /// 名前より前の読みの文字数
    var readingStart: Int {
        var text = ComposingText()
        text.insertAtCursorPosition(Array(leading[..<start]))
        return text.convertTarget.count
    }
}
