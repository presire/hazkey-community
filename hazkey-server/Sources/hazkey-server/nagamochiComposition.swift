import Foundation
import KanaKanjiConverterModule

/// 1つの組成で確定した部分を集めて、Nagamochiの訂正履歴へ記録する内容を作る値
///
/// 部分確定を1件ずつ記録すると訂正の対象が細切れになるため、組成の終了でまとめて記録する
struct NagamochiComposition {
    /// 記録先 (記録する時点で変わっていた場合は、集めた部分を捨てる)
    struct Destination: Equatable {
        /// 学習の保存先
        let memoryDirectory: URL
        /// モデルの実体のURL
        let modelURL: URL
        /// 消去やモデルの切替で進む、訂正履歴の世代
        let historyGeneration: UInt64
    }

    /// 変換を始めた時点で、組成全体を占めていた候補
    struct Original {
        /// 組成の読み
        let reading: String
        /// 候補の表記
        let surface: String
        /// 候補全体と各単語
        let terms: Set<ZenzaiCheckpointTerm>
    }

    /// 確定した部分
    struct Part {
        /// 組成から消費した読み (特定できない場合はnil)
        let reading: String?
        /// 確定した表記
        let surface: String
        /// 利用者が先頭以外の候補を選んだ場合の、訂正の検索に使用する読み
        var correctionReading: String?
        /// 訂正の検索に使用する語
        var terms: [ZenzaiCheckpointTerm] = []
    }

    /// 訂正履歴へ一度に記録する内容
    struct Batch {
        var records: [KanaKanjiConverter.ZenzaiHistoryRecord] = []
        /// recordsの添字ごとの、訂正で変わった語
        var correctionTerms: [Int: [ZenzaiCheckpointTerm]] = [:]
    }

    let destination: Destination
    /// 最初の部分を確定した時の変換の設定 (左右の文脈と保存先を含む)
    let options: ConvertRequestOptions
    let original: Original?
    /// 確定した順の部分 (記録しない部分はnil)
    private(set) var parts: [Part?] = []
    /// 利用者が候補を選んで確定した部分があるかどうか
    private(set) var hasExplicitSelection = false

    init(destination: Destination, options: ConvertRequestOptions, original: Original?) {
        self.destination = destination
        self.options = options
        self.original = original
    }

    /// 訂正履歴へ記録できる文字列かどうか
    ///
    /// 空の文字列、改行かモデルの制御文字を含む文字列、変換エンジンが検索に使用できない長さの文字列は記録しない
    static func canRecord(_ text: String) -> Bool {
        !text.isEmpty && text.count <= ZenzaiCheckpointTerm.maxTextLength
            && !text.contains(where: \.isNewline)
            && !text.unicodeScalars.contains { (0xEE00...0xEE08).contains($0.value) }
    }

    /// ひらがな・カタカナ・漢字のいずれかを含むかどうか
    private static func containsJapanese(_ text: String) -> Bool {
        text.unicodeScalars.contains { scalar in
            switch scalar.value {
            case 0x3041...0x3096, 0x30A1...0x30FA, 0x31F0...0x31FF, 0xFF66...0xFF9D: true
            default: scalar.properties.isIdeographic
            }
        }
    }

    /// 確定した部分を加える
    ///
    /// - Parameters:
    ///   - part: 確定した部分 (記録しない確定はnil)
    ///   - explicitSelection: 利用者が候補を選んだ確定かどうか
    /// - Note: 記録しない部分もnilとして残し、前後の部分が連結されないようにする
    mutating func append(_ part: Part?, explicitSelection: Bool) {
        hasExplicitSelection = hasExplicitSelection || explicitSelection
        parts.append(part.flatMap {
            Self.canRecord($0.surface) && Self.containsJapanese($0.surface) ? $0 : nil
        })
    }

    /// 記録する内容を作る
    ///
    /// 部分確定を重ねた結果が訂正を含む場合は、全体を1件の訂正にまとめる
    func batch() -> Batch {
        let kept = parts.compactMap { $0 }
        if kept.count == parts.count, kept.count > 1, kept.allSatisfy({ $0.reading != nil }) {
            let reading = kept.compactMap(\.reading).joined()
            let surface = kept.map(\.surface).joined()
            let changesOriginal =
                hasExplicitSelection && original?.reading == reading && original?.surface != surface
            if Self.canRecord(reading), Self.canRecord(surface),
                changesOriginal || kept.contains(where: { $0.correctionReading != nil })
            {
                let unchanged = original?.terms ?? []
                return Batch(
                    records: [.correction(reading: reading, surface: surface)],
                    correctionTerms: [0: kept.flatMap(\.terms).filter { !unchanged.contains($0) }])
            }
        }
        var batch = Batch()
        for part in kept {
            if let reading = part.correctionReading {
                batch.correctionTerms[batch.records.count] = part.terms
                batch.records.append(.correction(reading: reading, surface: part.surface))
            } else {
                batch.records.append(.confirmation(surface: part.surface))
            }
        }
        // 通常の確定のみの場合は記録しない (長く使用した時に訂正の効果が薄れるため)
        return batch.correctionTerms.isEmpty ? Batch() : batch
    }
}
