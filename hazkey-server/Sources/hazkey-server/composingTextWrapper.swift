import KanaKanjiConverterModule

/// 変換中のテキストを参照型ボックスで保持する
///
/// KanaKanjiConverterModuleのComposingTextは値型のため、接続ごとの入力状態を参照共有できるよう包んで保持する
///
/// 接続ごとに1つ用意しHazkeyServerStateの入力状態として直接差し替える
final class ComposingTextBox {
    /// 保持している変換中のテキスト本体
    ///
    /// 空で初期化され、入力の進行に合わせて差し替えられる
    public var value: ComposingText {
        didSet {
            // 部分確定や編集で名前が残っていない場合は、以降の確定を学習できるように捨てる
            if !value.input.contains(where: { $0.inputStyle == .direct }) { pinnedNames = [] }
        }
    }
    /// 候補の固定で英字の直接入力に置き換えた名前 (左から順)
    ///
    /// 残っている間の確定は、名前の候補の確定と同じく学習しない
    var pinnedNames: [PinnedRomanName] = []
    /// 空の変換テキストで箱を初期化する
    init() {
        self.value = ComposingText()
    }

    /// 固定を解除した範囲の名前を、元の打鍵に戻す
    ///
    /// 名前か、名前より前を編集した場合は戻さない
    ///
    /// - Parameter readingLength: 固定が残る先頭の読みの文字数
    func restorePinnedNames(after readingLength: Int) {
        var elements = value.input
        var kept: [PinnedRomanName] = []
        for name in pinnedNames.reversed() {
            if name.readingStart >= readingLength, elements.starts(with: name.leading) {
                elements.replaceSubrange(name.start..<name.leading.count, with: name.keys)
            } else {
                kept.insert(name, at: 0)
            }
        }
        guard kept.count < pinnedNames.count else { return }
        var restored = ComposingText()
        restored.insertAtCursorPosition(elements)
        guard !HazkeyServerState.exceedsComposingLimit(restored) else { return }
        _ = restored.moveCursorFromCursorPosition(count: value.convertTargetCursorPosition - value.convertTarget.count)
        pinnedNames = kept
        value = restored
    }
}
