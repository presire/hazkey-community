import Foundation
import KanaKanjiConverterModule
import SwiftUtils

/// 候補リストの各位置に対応するサーバ側の候補エントリ
///
/// クライアントへ送る候補 (Hazkey_Commands_CandidatesResult.Candidate) と同じ位置に並べ、確定・予測受入・学習削除の際に候補の出所を判別する
///
/// 確定処理はHazkeyServerState.completePrefix(candidateIndex:)がこの値で振り分ける
enum DisplayedCandidate {
    /// 変換エンジン (KanaKanjiConverter) が返した候補で、確定時に学習データを更新する
    case fromConverter(Candidate)
    /// 誤字の訂正エンジンが生成した訂正候補
    ///
    /// 打ち間違いを読み替えて得た候補であり、元の入力の読みとは異なる読みを持つ
    ///
    /// 確定では元の入力の先頭 (originalPrefixCount文字) だけを消費し、残りの読みは組成に残す
    ///
    /// 学習は候補の出所に従い、ユーザ辞書由来のデータを含む場合は学習しない (fromConverterと同じ規則)
    ///
    /// - Parameters:
    ///   - candidate: 変換エンジンが返した訂正後の候補
    ///   - correctedReading: カタカナに正規化した訂正後の読み (学習の注釈と削除で使う)
    ///   - originalPrefixCount: 確定で消費する元の入力の先頭文字数
    ///   - containsName: 英字の名前を含むかどうか (含む場合は、[fromNameConversion]と同じく学習しない)
    case fromTypoCorrection(
        candidate: Candidate, correctedReading: String, originalPrefixCount: Int, containsName: Bool)
    /// ユーザ辞書の完全一致の語の候補
    ///
    /// 変換エンジンへ注入せず、読み全体が一致したときだけ候補の先頭へ差し込む
    ///
    /// 確定時は[composingCount]の読みだけを消費して、右側の読みは組成に残す
    ///
    /// 学習は行わず、共有の学習dirtyフラグも変更しない
    ///
    /// 通常の語は変換エンジンへ注入するため、fromConverterとして届く
    case fromUserDict(word: String, composingCount: ComposingCount)
    /// RelativeDateProviderが注入する相対日付候補
    ///
    /// 確定時はカーソルまでの読み (composingCount) のみを消費して、右側の読みは組成に残す
    ///
    /// 学習は行わず、共有の学習dirtyフラグも変更しない
    case fromDateProvider(word: String, composingCount: ComposingCount)
    /// KanaNumberProviderが注入する特殊数値候補 (下付き・上付き・丸囲み・ローマ数字等)
    ///
    /// 確定時はカーソルまでの読み (composingCount) のみを消費して、右側の読みは組成に残す
    ///
    /// 学習は行わず、共有の学習dirtyフラグも変更しない
    case fromKanaNumberProvider(word: String, composingCount: ComposingCount)
    /// EmojiCandidateProviderが注入するEmoji 17.0直接変換候補
    ///
    /// 確定時はカーソルまでの読み (composingCount) のみを消費して、右側の読みは組成に残す
    ///
    /// 学習は行わず、学習削除では削除件数0として扱う
    case fromEmoji(word: String, composingCount: ComposingCount)
    /// PostalCodeProviderが注入する郵便番号の住所候補 (住所・番号付きの住所・〒付きの住所)
    ///
    /// 確定時はカーソルまでの読み (composingCount) のみを消費して、右側の読みは組成に残す
    ///
    /// 学習は行わず、共有の学習dirtyフラグも変更しない
    case fromPostalCode(word: String, composingCount: ComposingCount)
    /// 補助記号辞書 (SymbolDictionaryProvider) の記号候補
    ///
    /// 確定時はカーソルまでの読み (composingCount) のみを消費して、右側の読みは組成に残す
    ///
    /// 学習は行わず、共有の学習dirtyフラグも変更しない
    case fromSymbol(word: String, composingCount: ComposingCount)
    /// 英字の名前を置き換えた写し (RomanNameConversion) を変換した候補
    ///
    /// [composingCount]は元の組成の消費数に直した値で、確定時はその範囲のみを消費する
    ///
    /// 名前の前後の日本語の順位を変えないように学習は行わず、共有の学習dirtyフラグも変更しない
    case fromNameConversion(candidate: Candidate, composingCount: ComposingCount, conversion: RomanNameConversion)

    /// クライアントへ返した候補表記
    ///
    /// CommitCompositionの一致検証で、クライアントが指定した確定文字列と比較する
    ///
    /// - Note: 変換エンジン由来の候補は候補の表記を返し、注入候補は注入した単語を返す
    var surfaceText: String {
        switch self {
        case .fromConverter(let candidate): return candidate.text
        case .fromTypoCorrection(let candidate, _, _, _): return candidate.text
        case .fromNameConversion(let candidate, _, _): return candidate.text
        case .fromUserDict(let word, _),
             .fromDateProvider(let word, _),
             .fromKanaNumberProvider(let word, _),
             .fromEmoji(let word, _),
             .fromPostalCode(let word, _),
             .fromSymbol(let word, _):
            return word
        }
    }
}

/// 郵便番号辞書の読み込み状態
///
/// 読み込みはプロセスで1度だけ試み、失敗した場合も結果を保持して読み込み直さない
enum PostalCodeProviderLoadState {
    /// まだ読み込みを試みていない (郵便番号変換が一度も有効になっていない)
    case notAttempted
    /// 読み込みを試みたが、ファイルが無いか有効な行が無かった
    case failed
    /// 読み込みに成功した
    case loaded(PostalCodeProvider)
}

/// 補助記号辞書の読み込み状態
///
/// 読み込みはプロセスで1度だけ試み、失敗した場合も結果を保持して読み込み直さない
enum SymbolDictionaryLoadState {
    /// まだ読み込みを試みていない (記号変換が一度も有効になっていない)
    case notAttempted
    /// 読み込みを試みたが、ファイルが無いか有効な行が無かった
    case failed
    /// 読み込みに成功した
    case loaded(SymbolDictionaryProvider)
}

/// 学習履歴の列挙・削除で発生するエラー
private enum LearningHistoryError: Error {
    /// 列挙の開始位置が列挙上限 (HazkeySharedResources.learningEnumerationLimit) を超えている
    case invalidOffset
    /// 削除対象のエントリが学習メモリに保存されていない
    case unknownEntry
    /// CID (品詞ID) の値が変換エンジンのInt型で表現できない
    case unsupportedCID
    case tooManyDeletionEntries
}

/// ニューラル変換オプションからクラッシュ記録ガードのデバイス名を決める
///
/// [zenzaiMode]が[.off]の場合はガードを張らずnilを返す
///
/// - Parameters:
///   - zenzaiMode: 変換要求へ渡すニューラル変換オプション
///   - config: バックエンド設定を保持するサーバ設定
/// - Returns: ガード対象にするデバイス名、無効またはCPU実行時はnil
private func gpuCrashGuardDeviceName(
    for zenzaiMode: ConvertRequestOptions.ZenzaiMode,
    config: HazkeyServerConfig
) -> String? {
    if case .off = zenzaiMode {
        return nil
    }
    return config.gpuCrashGuardDeviceName()
}

/// 学習メモリの1エントリを完全に識別するキー
///
/// 学習メモリは読み・表記・左右の品詞ID (CID) の組ごとに1行を保存するため、重複排除と存在確認にこの4要素を使う
private struct LearningHistoryKey: Hashable {
    /// 学習エントリの読み (カタカナ)
    let reading: String
    /// 学習エントリの表記
    let word: String
    /// 左文脈の品詞ID (CID)
    let lcid: UInt32
    /// 右文脈の品詞ID (CID)
    let rcid: UInt32
}

/// ひらがなをカタカナへ変換する
///
/// 学習メモリの読みはカタカナで保存されるため、照合前に組成テキストのひらがな読みを正規化する
///
/// ひらがな (U+3041〜U+3096) 以外の文字はそのまま残す
///
/// - Parameter text: 変換する文字列
/// - Returns: ひらがなをカタカナに置き換えた文字列
func katakanaNormalized(_ text: String) -> String {
    var normalized = String.UnicodeScalarView()
    for scalar in text.unicodeScalars {
        if (0x3041 ... 0x3096).contains(scalar.value),
            let katakanaScalar = Unicode.Scalar(scalar.value + 0x60)
        {
            normalized.append(katakanaScalar)
        } else {
            normalized.append(scalar)
        }
    }
    return String(normalized)
}

/// 学習履歴のエントリが検索クエリに一致するかどうかを判定する
///
/// クエリ・読み・表記をカタカナに正規化して部分一致で比較するため、ひらがなとカタカナのどちらで検索しても一致する
///
/// - Parameters:
///   - query: 設定画面の学習履歴ダイアログで入力された検索文字列
///   - reading: 学習エントリの読み
///   - word: 学習エントリの表記
/// - Returns: クエリが空、または読みか表記にクエリが含まれる場合はtrue
func learningHistoryMatches(query: String, reading: String, word: String) -> Bool {
    let normalizedQuery = katakanaNormalized(query)
    return normalizedQuery.isEmpty
        || katakanaNormalized(reading).contains(normalizedQuery)
        || katakanaNormalized(word).contains(normalizedQuery)
}

/// 変換候補が学習メモリに保存されうる2種類の読み
///
/// 学習メモリのトライは読みの完全一致で引くため、どちらもカタカナに正規化して保持する
///
/// 予測候補は入力済みの範囲より先まで読みが伸びるため、切り詰めた読みでは別のトライノードを指して一致しない
/// そのため、注釈と削除では両方の読みで照会する
struct CandidateLearningReadings {
    /// 候補の位置まで切り詰めた入力読み (通常変換の候補はこの読みで保存される)
    let prefixReading: String
    /// 候補全体の読み (予測候補はこの読みで保存される)
    ///
    /// 候補にdataが無い場合は空
    let fullRuby: String
}

/// 品詞ID (CID) の違いをまたいで学習エントリを識別する、読みと表記の組のキー
///
/// 組成テキストのひらがな読みが学習メモリ内のカタカナの読みに一致するよう、読みをカタカナに正規化する
///
/// 削除可能の注釈と学習削除の処理で同じキーを使用するため、削除可能と表示された候補は必ず削除できる
struct LearningSurfaceKey: Hashable {
    /// カタカナに正規化した読み
    let reading: String
    /// 表記
    let word: String

    /// 読みをカタカナに正規化してキーを生成する
    ///
    /// - Parameters:
    ///   - reading: 読み (ひらがなでもカタカナでもよい)
    ///   - word: 表記
    init(reading: String, word: String) {
        self.reading = katakanaNormalized(reading)
        self.word = word
    }
}

/// Nagamochiの訂正履歴を消せなかった場合のエラー
///
/// 消去が成功するまで、その保存先の訂正履歴は使用されない
struct NagamochiHistoryEraseError: Error, CustomStringConvertible {
    let underlying: any Error

    var description: String {
        "Neural correction history could not be erased and is not used until the erase succeeds. Retry the deletion. (\(underlying))"
    }
}

/// 選び直して確定した学習語と、確定時の左文脈の記録
///
/// 同じ左文脈の変換要求でだけ、Zenzaiにその学習語を保護させる (ConvertRequestOptions.ZenzaiMode.protectedLearnedWords)
/// 全ての要求で保護すると、Zenzai OFF の学習と同じく別の文脈でも表記が固定されるため、左文脈の完全一致に限る
/// 記録はメモリ上だけに持ち、プロセスを終了すると消える
struct ProtectedLearnedWordStore {
    struct Record: Hashable {
        let leftContext: String
        let word: LearningSurfaceKey
    }

    /// 記録の上限 (超えた場合は古い記録から捨てる)
    static let capacity = 256

    /// 古い順の記録
    private(set) var records: [Record] = []

    /// 確定した候補の各要素と、2要素以上なら連結した語を記録する (学習メモリは連結した語も覚えるため)
    mutating func record(leftContext: String, data: [DicdataElement]) {
        guard !leftContext.isEmpty else { return }
        var words = data.map { LearningSurfaceKey(reading: $0.ruby, word: $0.word) }
        if data.count >= 2 {
            words.append(LearningSurfaceKey(reading: data.map(\.ruby).joined(), word: data.map(\.word).joined()))
        }
        for word in words where !word.reading.isEmpty && !word.word.isEmpty {
            let record = Record(leftContext: leftContext, word: word)
            records.removeAll { $0 == record }
            records.append(record)
        }
        if records.count > Self.capacity {
            records.removeFirst(records.count - Self.capacity)
        }
    }

    /// 左文脈が完全に一致する記録の語
    func words(forLeftContext leftContext: String) -> Set<ConvertRequestOptions.ZenzaiMode.ProtectedLearnedWord> {
        guard !leftContext.isEmpty else { return [] }
        return Set(records.lazy.filter { $0.leftContext == leftContext }.map {
            ConvertRequestOptions.ZenzaiMode.ProtectedLearnedWord(ruby: $0.word.reading, word: $0.word.word)
        })
    }

    /// 学習を削除した語の記録を捨てる (読みはひらがなでもカタカナでもよい)
    mutating func remove(_ words: some Sequence<(reading: String, word: String)>) {
        let keys = Set(words.map { LearningSurfaceKey(reading: $0.reading, word: $0.word) })
        records.removeAll { keys.contains($0.word) }
    }

    mutating func removeAll() {
        records.removeAll()
    }
}

/// 全クライアント接続で共有するサーバ全体のリソース
///
/// 変換エンジン (辞書・Zenzaiモデル・学習メモリ・メモ化キャッシュ) は重いため、プロセス全体で1つを共有する
///
/// 変換エンジン内では、組成ごとの状態 (ラティス・確定済みデータ・Zenzaiキャッシュ・予測キャッシュ) のみを変換セッションIDで分離する
///
/// 各ソケット接続には、変換セッションと独自の組成テキスト・候補リストを持つHazkeyServerStateを割り当てる
///
/// - Note: Fcitx 5とIBusを同時に有効化した場合も、ユーザ辞書・学習メモリ・Zenzaiモデルはこのオブジェクトで共有される
class HazkeySharedResources {
    // MARK: 設定と変換エンジン

    /// 設定ファイル (config.json) の読み書きとZenzaiの初期化を担う設定管理
    let serverConfig: HazkeyServerConfig
    /// 全接続で共有するかな漢字変換エンジン
    let converter: KanaKanjiConverter
    /// 変換要求の基本オプション (設定の適用時に作り直す)
    var baseConvertRequestOptions: ConvertRequestOptions

    // MARK: 入力テーブル

    /// 文字キーの入力をローマ字かな変換の意図文字へ対応付けるキーマップ
    var keymap: Keymap
    /// JISかな配列のキーの種類と届いた文字から、入力するかなへの対応表 (「JIS Kana」が無効なら空)
    var jisKanaKeys: JISKanaKeyMap
    /// 現在の入力テーブルの登録名 (設定の適用ごとに新しいUUIDで登録し直す)
    var currentTableName: String

    // MARK: 辞書と特殊候補

    /// ユーザ辞書 (user_dictionary.tsv)
    let userDictionary: UserDictionary = UserDictionary()
    /// ユーザ辞書を変換エンジンへ注入済みかどうか (falseにすると次の候補生成時に再注入する)
    var userDictInjected = false
    /// Emoji 17.0直接変換の候補プロバイダ (プロセスごとに1度だけ構築し、以後は更新しない)
    let emojiProvider: EmojiCandidateProvider?
    /// 住所辞書の補助辞書ソースID
    static let addressDictionarySourceID = "address"
    /// 郵便番号辞書の読み込み状態 (郵便番号変換を有効にした時点で1度だけ読み込む)
    private(set) var postalCodeProviderLoadState: PostalCodeProviderLoadState = .notAttempted
    /// 補助記号辞書の読み込み状態 (記号変換を有効にした時点で1度だけ読み込む)
    private(set) var symbolDictionaryLoadState: SymbolDictionaryLoadState = .notAttempted
    /// 同梱の英字の名前の一覧 (読み込みを試みていない場合はnil、読み込めない場合は空)
    private var bundledRomanNames: RomanNameDictionary?
    /// 同梱の一覧にユーザ辞書の英字の綴りを加えた辞書と、作った時点のユーザ辞書の状態
    private var mergedRomanNames: (dictionary: RomanNameDictionary, userRevision: Int?)?
    /// 工学辞書の補助辞書ソースID
    static let engineeringDictionarySourceID = "engineering"

    // MARK: 学習データ

    /// 永続化していない学習データがあるかどうか (全接続で共有するdirtyフラグ)
    var learningDataNeedsCommit = false
    /// 選び直して確定した学習語と確定時の左文脈 (学習メモリと同じく全接続で共有する)
    var protectedLearnedWords = ProtectedLearnedWordStore()
    /// allLearningMemoryEntries()が1回の走査で列挙する行数の上限
    ///
    /// - Important: HazkeyServerConfig.genBaseConvertRequestOptions()が指定するmaxMemoryCount (保存エントリ数の上限) と同じ値を維持すること
    static let learningEnumerationLimit = 65_536
    /// GUIの1ページ (200行) までを受理し、CID展開後にも有限の上限を設ける
    static let learningDeletionLimit = 200
    static let resolvedLearningDeletionLimit = 4096
    /// 削除可能の注釈と学習削除で使う、読みによるポイント照会の差し替え口 (テスト専用)
    ///
    /// nilの場合は、本番経路 (保存済みの学習と保存前の学習の両方を照会する) を使用する
    ///
    /// 設定した場合は本番経路を丸ごと置き換え、保存前の学習も照会しない
    ///
    /// テストでは失敗するクロージャに差し替え、実際のシャードを破損させずに照会失敗時の縮退動作を検証する
    var learningSurfaceKeyLookup: (([String]) throws -> [PersistedLearningMemoryKey])?
    /// 削除途中のI/O失敗を再現するテスト専用の差し替え口 (nilはconverterへ直接委譲)
    var learningEntryDeleter: ((String, String, Int, Int) throws -> Void)?

    // MARK: 接続セッション

    /// 接続中の全変換セッションID
    ///
    /// 学習削除時は要求元だけでなく全セッションの変換キャッシュを無効化して、削除済みエントリが他のクライアントの候補に再び現れないようにする
    private var liveConversionSessionIDs: Set<KanaKanjiConverter.ConversionSessionID> = []

    /// 弱参照で保持する接続ごとのサーバ状態
    ///
    /// 全接続の保留中確定を一括で解決・破棄するために使う
    ///
    /// - Note: 切断済みの接続を解放できるよう、サーバ状態は強参照で保持しない
    private final class WeakServerState {
        /// 弱参照で保持する接続先のサーバ状態
        weak var value: HazkeyServerState?

        /// サーバ状態を弱参照で保持する
        ///
        /// - Parameter value: 保持するサーバ状態
        init(_ value: HazkeyServerState) { self.value = value }
    }

    /// 接続中の全サーバ状態
    ///
    /// 参照は弱参照のため、切断済みの接続は次の一括処理で取り除かれる
    private var activeStates: [WeakServerState] = []

    // MARK: ログの間引き

    /// 学習メモリ照会の失敗を最後にログへ出力した時刻
    ///
    /// 注釈の照会は打鍵ごとに実行されるため、回復不能な障害をそのまま記録するとキー入力ごとにログが出てしまう
    private var lastLearningLookupFailureLog: ContinuousClock.Instant?
    /// 学習メモリ照会の失敗ログを出力する最短間隔
    private static let learningLookupFailureLogInterval: Duration = .seconds(60)
    /// 学習データの保存失敗を最後にログへ出力した時刻
    private var lastLearningCommitFailureLog: ContinuousClock.Instant?
    /// 学習データの保存失敗ログを出力する最短間隔
    private static let learningCommitFailureLogInterval: Duration = .seconds(60)
    /// Nagamochiの訂正履歴の失敗を最後にログへ出力した時刻
    private var lastNagamochiHistoryFailureLog: ContinuousClock.Instant?
    /// 訂正履歴への記録の差し替え口 (テスト専用、nilはconverterへ直接委譲)
    var nagamochiHistoryRecorder: ((NagamochiComposition.Batch, ConvertRequestOptions) throws -> Bool)?

    /// 変換エンジンに登録する補助辞書ソースの一覧を返す
    ///
    /// 宣言順は固定で、住所辞書 (address) が先、工学辞書 (engineering) が後になる
    ///
    /// - Parameter config: 各辞書のディレクトリパスを提供する設定
    /// - Returns: 変換エンジンの初期化に渡す補助辞書ソースの配列
    /// - Note: ディレクトリが存在しない辞書はdirectoryURLがnilになり、変換エンジン側でその辞書だけが無効になる
    static func supplementalDictionarySources(
        for config: HazkeyServerConfig
    ) -> [SupplementalDictionarySource] {
        [
            SupplementalDictionarySource(
                id: addressDictionarySourceID, directoryURL: config.addressDictionaryPath),
            SupplementalDictionarySource(
                id: engineeringDictionarySourceID, directoryURL: config.engineeringDictionaryPath),
        ]
    }

    /// 補助辞書付きの変換エンジンを生成する
    ///
    /// 補助辞書ソースの一覧が拒否されても変換を停止させず、システム辞書だけの変換エンジンへ縮退する
    ///
    /// - Parameters:
    ///   - dictionaryURL: システム辞書のディレクトリ
    ///   - supplementalDictionaries: 登録する補助辞書ソース (住所辞書・工学辞書)
    /// - Returns: 生成した変換エンジン
    /// - Note: 縮退した場合、住所辞書と工学辞書の切り替えは何も効果を持たない
    static func makeConverter(
        dictionaryURL: URL, supplementalDictionaries: [SupplementalDictionarySource]
    ) -> KanaKanjiConverter {
        do {
            return try KanaKanjiConverter(
                dictionaryURL: dictionaryURL, supplementalDictionaries: supplementalDictionaries)
        } catch {
            hazkeyLog("Supplemental dictionaries rejected (\(error)); continuing without them")
            return KanaKanjiConverter(dictionaryURL: dictionaryURL)
        }
    }

    /// 本番用の絵文字辞書 (Emoji 17.0) で共有リソースを生成する
    convenience init() {
        self.init(emojiDictionaryURL: nil)
    }

    /// 共有リソースを生成して、変換エンジン・入力テーブル・学習メモリを初期化する
    ///
    /// 学習メモリのディレクトリが無い場合は作成して、v0.2.0の保存場所にデータがあれば移動する
    ///
    /// 最後にダミーの変換を1回実行して、変換エンジンに学習設定を読み込ませる
    ///
    /// - Parameter emojiDictionaryURL: テスト用に注入する絵文字辞書 (nilの場合は本番用のEmoji 17.0辞書を使用する)
    init(emojiDictionaryURL: URL?) {
        self.serverConfig = HazkeyServerConfig()
        self.emojiProvider = EmojiCandidateProvider(
            dictionaryURL: emojiDictionaryURL ?? EmojiCandidateProvider.defaultDictionaryURL)

        self.converter = Self.makeConverter(
            dictionaryURL: serverConfig.dictionaryPath,
            supplementalDictionaries: Self.supplementalDictionarySources(for: serverConfig))

        // キーマップとテーブルを初期化
        (self.keymap, self.jisKanaKeys) = serverConfig.loadKeymap()
        self.currentTableName = UUID().uuidString
        serverConfig.loadInputTable(tableName: currentTableName)

        // ユーザ状態ディレクトリ (履歴データ) を作成
        do {
            let memoryDirectory = serverConfig.memoryDirectory()
            if !FileManager.default.fileExists(atPath: memoryDirectory.path) {
                let oldPath = HazkeyServerConfig.getDataDirectory().appendingPathComponent(
                    "memory", isDirectory: true)
                if !serverConfig.currentProfile.useProfileIndependentHistoryEffective,
                    FileManager.default.fileExists(atPath: oldPath.path)
                {
                    // v0.2.0の保存パスからの移動対応
                    try FileManager.default.createDirectory(
                        at: HazkeyServerConfig.getStateDirectory(),
                        withIntermediateDirectories: true)
                    try FileManager.default.moveItem(at: oldPath, to: memoryDirectory)
                } else {
                    try serverConfig.createMemoryDirectoryIfNeeded()
                }
            }
        } catch {
            hazkeyLog("Failed to create user memory directory: \(error.localizedDescription)")
        }

        // ユーザキャッシュディレクトリ (ユーザ辞書) を作成
        do {
            try FileManager.default.createDirectory(
                at: HazkeyServerConfig.getCacheDirectory().appendingPathComponent(
                    "shared", isDirectory: true), withIntermediateDirectories: true)
        } catch {
            hazkeyLog("Failed to create user cache directory: \(error.localizedDescription)")
        }

        // 基本変換オプションを初期化
        self.baseConvertRequestOptions = serverConfig.genBaseConvertRequestOptions()
        syncConverterAddressDictionary()
        loadPostalCodeProviderIfNeeded()
        loadSymbolDictionaryIfNeeded()
        loadRomanNamesIfNeeded()
        var learningInitializationOptions = baseConvertRequestOptions
        learningInitializationOptions.zenzaiMode = .off
        _ = converter.requestCandidates(
            .init(
                convertTargetCursorPosition: 1,
                input: [.init(character: "ア", inputStyle: .direct)],
                convertTarget: "ア"
            ),
            options: learningInitializationOptions
        )
        cleanUpNagamochiLeftovers()
        self.serverConfig.onBeforeSaveConfig = { [weak self] profile in
            self?.prepareNagamochiHistoryForConfigChange(to: profile)
        }
    }

    /// 接続の変換セッションを、学習削除時のキャッシュ無効化対象として登録する
    ///
    /// - Parameter id: 登録する変換セッションID
    func registerConversionSession(_ id: KanaKanjiConverter.ConversionSessionID) {
        liveConversionSessionIDs.insert(id)
    }

    /// 切断した接続の変換セッションを、キャッシュ無効化対象から外す
    ///
    /// - Parameter id: 登録を解除する変換セッションID
    func unregisterConversionSession(_ id: KanaKanjiConverter.ConversionSessionID) {
        liveConversionSessionIDs.remove(id)
    }

    /// 接続セッションを全接続一括解決の対象へ登録する
    ///
    /// 同じ接続が既に登録済みの場合は、重複させずに1件へまとめる
    ///
    /// - Parameter state: 登録する接続のサーバ状態
    func registerServerState(_ state: HazkeyServerState) {
        activeStates.removeAll { $0.value == nil || $0.value === state }
        activeStates.append(WeakServerState(state))
    }

    /// 切断した接続セッションを全接続一括解決の対象から外す
    ///
    /// - Parameter state: 登録を解除する接続のサーバ状態
    func unregisterServerState(_ state: HazkeyServerState) {
        activeStates.removeAll { $0.value == nil || $0.value === state }
    }

    /// 全接続の保留中確定を解決し、保留していた学習を反映する
    ///
    /// 設定の保存・学習履歴の削除・明示的な学習データの保存の前に呼び、確定待ちの学習を取りこぼさない
    ///
    /// - Parameter recordsNagamochi: falseの場合は、訂正履歴への記録を省く (直後に訂正履歴を消す場合)
    /// - Note: 解決済みの接続と切断済みの接続では何もしない
    func settleAllPendingCommits(recordsNagamochi: Bool = true) {
        activeStates.removeAll { $0.value == nil }
        for ref in activeStates {
            ref.value?.settlePendingCommit(recordsNagamochi: recordsNagamochi)
        }
    }

    /// 全接続の保留中確定を学習せず破棄する
    ///
    /// 学習履歴の全削除の前に呼び、削除したはずの学習が確定待ちから書き戻されないようにする
    ///
    /// - Note: 解決済みの接続と切断済みの接続では何もしない
    func discardAllPendingCommits() {
        activeStates.removeAll { $0.value == nil }
        for ref in activeStates {
            ref.value?.discardPendingCommit()
        }
    }

}

// MARK: - 共有設定と学習

/// 共有リソースの設定反映と学習データの管理をまとめた拡張
///
/// 設定の再読み込み・ニューラル変換モデルの再読み込みと、学習メモリの列挙・削除・永続化を提供する
extension HazkeySharedResources {
    /// 設定の変更を共有リソースへ反映する
    ///
    /// キーマップ・入力テーブル・基本オプション・学習メモリのディレクトリを読み込み直して、補助辞書の切り替えとユーザ辞書の再読み込みを行う
    ///
    /// 組成状態は接続ごとに保持されるため、ここでは変更しない
    ///
    /// - Note: 呼び出し後に組成をリセットするのは要求元の接続だけで、他の接続は入力途中の組成を維持する
    /// - Parameter reloadInputMapping: falseのとき、キーマップと入力テーブルを読み直さず、現在のものと登録名をそのまま使う
    ///   ライブ変換だけの保存では、入力途中の要素と新しい打鍵が同じキーマップとテーブルを使うよう据え置く
    func reinitializeConfiguration(reloadInputMapping: Bool = true) {
        // 呼び出し後に自身の組成をリセットするのは要求元接続だけで、他の接続中セッションは入力途中の組成を維持する
        //
        // InputStyleManager.registerInputStyle(table:for:) (KanaKanjiConverterModule) は、
        // 新しい".tableName(UUID)"をキーとするエントリを追加するだけで、以前の登録名を削除しないため安全である
        // したがって、古い".tableName(...)"が付いたComposingText要素も引き続き解決できる
        //
        // 許容する残差: 1つの入力途中の組成で、設定変更前のキーは旧マッピング、変更後のキーは新しいキーマップ / テーブルを使用する

        // プロファイルの切り替え (学習メモリのディレクトリ) や学習の無効化に追従させるため、設定の適用ごとに捨てる
        protectedLearnedWords.removeAll()

        if reloadInputMapping {
            (self.keymap, self.jisKanaKeys) = serverConfig.loadKeymap()
            let newTableName = UUID().uuidString
            serverConfig.loadInputTable(tableName: newTableName)
            self.currentTableName = newTableName
        }

        self.baseConvertRequestOptions = serverConfig.genBaseConvertRequestOptions()
        do {
            try serverConfig.createMemoryDirectoryIfNeeded()
        } catch {
            hazkeyLog("Failed to create user memory directory: \(error.localizedDescription)")
        }
        syncConverterLearningConfig()
        cleanUpNagamochiLeftovers()
        syncConverterAddressDictionary()
        loadPostalCodeProviderIfNeeded()
        loadSymbolDictionaryIfNeeded()
        loadRomanNamesIfNeeded()
        // ホットパス側のユーザ辞書の再読み込みはスロットルされるため、設定適用時はスロットルを迂回して強制再読み込みして、辞書編集を取りこぼさない
        userDictionary.reloadIfNeeded(force: true)
        // エンジンに残る前の辞書を空にしてから、userDictInjectedを倒す
        // 無効の場合は、候補生成側で空注入が走らないため、ここで消さないと再起動まで登録語が出続ける
        // 有効の場合は、次回の候補生成で変更後のエントリを再注入する
        converter.importDynamicUserDictionary([])
        userDictInjected = false
    }

    /// [変換]タブの住所辞書・工学辞書の有効 / 無効を変換エンジンへ反映する
    ///
    /// 両辞書は変換エンジンの構築時に登録済みのため、フラグを切り替えるだけでよく、再構築や辞書の再読み込みは不要
    ///
    /// - Note: フラグが実際に変わった場合のみ、変換エンジンが全セッションの変換キャッシュとZenzaiのメモ化キャッシュを破棄する
    func syncConverterAddressDictionary() {
        let profile = serverConfig.currentProfile
        converter.setSupplementalDictionaryEnabled(
            profile.useAddressDictionaryEffective, for: Self.addressDictionarySourceID)
        converter.setSupplementalDictionaryEnabled(
            profile.useEngineeringDictionaryEffective, for: Self.engineeringDictionarySourceID)
    }

    /// 読み込み済みの郵便番号の候補プロバイダ
    ///
    /// 読み込みを試みていない場合と読み込みに失敗した場合はnilを返す
    var postalCodeProvider: PostalCodeProvider? {
        switch postalCodeProviderLoadState {
        case .notAttempted, .failed: nil
        case .loaded(let provider): provider
        }
    }

    /// 郵便番号変換が有効な場合に、郵便番号辞書を1度だけ読み込む
    ///
    /// 最初の打鍵で読み込みの費用がかからないよう、サーバの起動時と設定の適用時に呼ぶ
    ///
    /// - Note: 1度試みた後は、失敗した場合も含めて読み込み直さない (有効→無効→有効の切り替えでも再読み込みしない)
    func loadPostalCodeProviderIfNeeded() {
        guard serverConfig.currentProfile.usePostalCodeConversionEffective,
            case .notAttempted = postalCodeProviderLoadState
        else { return }
        if let provider = PostalCodeProvider(tsvURL: serverConfig.postalCodeDictionaryPath) {
            postalCodeProviderLoadState = .loaded(provider)
            hazkeyLog("[hazkey] Loaded \(provider.entryCount) postal code entries")
        } else {
            postalCodeProviderLoadState = .failed
        }
    }

    /// 読み込み済みの補助記号辞書
    ///
    /// 読み込みを試みていない場合と読み込みに失敗した場合はnilを返す
    var symbolDictionary: SymbolDictionaryProvider? {
        switch symbolDictionaryLoadState {
        case .notAttempted, .failed: nil
        case .loaded(let provider): provider
        }
    }

    /// 記号変換が有効な場合に、補助記号辞書を1度だけ読み込む
    ///
    /// 最初の変換で読み込みの費用がかからないよう、サーバの起動時と設定の適用時に呼ぶ
    ///
    /// - Note: 1度試みた後は、失敗した場合も含めて読み込み直さない。読み込めない場合も、記号候補の繰り上げはBティアとしてコンバータの順で動く
    func loadSymbolDictionaryIfNeeded() {
        guard serverConfig.currentProfile.symbolConversionEffective,
            case .notAttempted = symbolDictionaryLoadState
        else { return }
        if let provider = SymbolDictionaryProvider(tsvURL: serverConfig.symbolDictionaryPath) {
            symbolDictionaryLoadState = .loaded(provider)
            hazkeyLog("[hazkey] Loaded \(provider.readingCount) symbol dictionary readings")
        } else {
            symbolDictionaryLoadState = .failed
        }
    }

    /// 英字の名前の変換が有効な場合に、同梱の一覧を読み込む
    ///
    /// 最初の変換で読み込みの費用がかからないよう、サーバの起動時と設定の適用時に呼ぶ
    ///
    /// - Note: 1度試みた後は、失敗した場合も含めて読み込み直さない
    func loadRomanNamesIfNeeded() {
        guard serverConfig.currentProfile.romanNameConversionEffective, bundledRomanNames == nil else { return }
        let names = RomanNameDictionary(tsvURL: serverConfig.romanNameDictionaryPath) ?? RomanNameDictionary()
        bundledRomanNames = names
        hazkeyLog("[hazkey] Loaded \(names.count) roman names")
    }

    /// 同梱の一覧と、ユーザ辞書の英字の綴りを合わせた名前の辞書
    ///
    /// ユーザ辞書の内容か[ユーザ辞書を使用]の設定が変わった場合に作り直す
    var romanNames: RomanNameDictionary {
        let userRevision = serverConfig.currentProfile.useUserDictionaryEffective ? userDictionary.revision : nil
        if let mergedRomanNames, mergedRomanNames.userRevision == userRevision { return mergedRomanNames.dictionary }
        loadRomanNamesIfNeeded()
        var userNames = RomanNameUserEntries(inputStyle: .mapped(id: .tableName(currentTableName)))
        let dictionary = (bundledRomanNames ?? RomanNameDictionary()).overriding(
            with: userRevision == nil ? [] : userNames.names(from: userDictionary.entries))
        mergedRomanNames = (dictionary, userRevision)
        return dictionary
    }

    /// 学習設定 (学習の種類・保存件数の上限・保存先ディレクトリ) を変換エンジンへ即時に反映する
    ///
    /// 変換エンジンは、学習メモリの保存先を変換要求 (requestCandidates(_:options:)) の中で遅延して適用する
    ///
    /// 設定ダイアログは変換を行わないため、ここで先に適用しないと、次の打鍵まで学習履歴の列挙・削除が前のプロファイルのディレクトリを読み続ける
    func syncConverterLearningConfig() {
        converter.updateLearningConfig(
            LearningConfig(
                learningType: baseConvertRequestOptions.learningType,
                maxMemoryCount: baseConvertRequestOptions.maxMemoryCount,
                memoryURL: baseConvertRequestOptions.memoryDirectoryURL))
    }

    /// 全接続の保留確定を解決して、保留中の学習データを永続化する
    ///
    /// 明示的なsave_learning_data RPCとサーバの正常終了から呼ぶ
    ///
    /// - Returns: 成功時は.success、保存に失敗した場合は.failedとエラーメッセージを含むレスポンス
    /// - Important: 保存に失敗した場合は、learningDataNeedsCommitを維持して、次の契機 (save_learning_data RPC・切断・設定変更) で再試行する
    ///
    ///   ここでフラグを消すと、ディスクに書き込まれていない学習データを通知なく破棄してしまう
    func saveLearningData() -> Hazkey_ResponseEnvelope {
        settleAllPendingCommits()
        return persistLearningData()
    }

    /// 解決済みの学習データだけを永続化する
    ///
    /// 他の接続の保留中確定は解決しない
    ///
    /// クライアント切断時は当該接続だけをclose()で解決してから、このメソッドで永続化する
    ///
    /// - Returns: 成功時は.success、保存に失敗した場合は.failedとエラーメッセージを含むレスポンス
    /// - Important: 保存に失敗した場合は、learningDataNeedsCommitを維持して、次の契機で再試行する
    ///
    ///   永続化する学習データが無い場合は、何もせずに成功を返す
    func persistLearningData() -> Hazkey_ResponseEnvelope {
        guard learningDataNeedsCommit else {
            return Hazkey_ResponseEnvelope.with { $0.status = .success }
        }
        do {
            try converter.commitUpdateLearningData()
        } catch {
            reportLearningCommitFailure(error)
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Failed to persist learning data: \(error)"
            }
        }
        learningDataNeedsCommit = false
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// Zenzaiモデルを読み込み直して、ウォームアップを行う
    ///
    /// 一時的な変換セッションで「あ」を1回変換し、モデルの読込とVulkanバックエンドの初期化を最初の打鍵より前に済ませる
    ///
    /// Zenzaiが無効、またはモデルが無い場合は、ウォームアップせずに成功を返す
    ///
    /// - Returns: 成功時は.success、モデルを読み込めなかった場合は.failedとエラーメッセージを含むレスポンス
    /// - Note: サーバの起動直後・設定の適用後・[ニューラル変換モデル管理]画面のreload_zenzai_model RPCから呼ばれる
    func reloadZenzaiModel() -> Hazkey_ResponseEnvelope {
        serverConfig.reloadZenzaiModel()

        guard serverConfig.zenzaiModelPath != nil,
            serverConfig.zenzaiAvailable,
            serverConfig.currentProfile.zenzaiEnable
        else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .success
            }
        }

        var options = baseConvertRequestOptions
        options.N_best = 1
        options.zenzaiMode = serverConfig.genZenzaiMode(
            leftContext: "",
            requestRichCandidates: HazkeyServerConfig.requestRichCandidates(
                for: serverConfig.currentProfile, isSuggestion: false))
        guard let modelPath = serverConfig.zenzaiModelPath else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .success
            }
        }

        let warmupSessionID = converter.createSession()
        defer {
            converter.removeSession(warmupSessionID)
        }
        var warmupText = ComposingText()
        warmupText.insertAtCursorPosition("あ", inputStyle: .direct)

        do {
            _ = try withGPUCrashGuard(
                deviceName: gpuCrashGuardDeviceName(for: options.zenzaiMode, config: serverConfig)
            ) {
                try converter.withSession(warmupSessionID) {
                    // ウォームアップのAKKC呼び出しをaux_の枠へ積む
                    PerfProbe.akkcCall(.aux) {
                        converter.requestCandidates(warmupText, options: options)
                    }
                }
            }
        } catch {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Zenzai model warmup failed: \(error)"
            }
        }

        guard converter.zenzStatus == Self.loadedZenzStatus(for: modelPath) else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Zenzai model warmup failed: \(converter.zenzStatus)"
            }
        }
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// モデルの読み込みに成功した場合に変換エンジンが返す状態 (失敗した場合は、この後に空白とエラーの文が続く)
    private static func loadedZenzStatus(for modelPath: URL) -> String {
        "load \(modelPath.resolvingSymlinksInPath().absoluteString)"
    }

    /// 現在のモデルの直前の読み込みが失敗したかどうか (まだ読み込んでいない場合はfalse)
    var zenzaiModelLoadFailed: Bool {
        guard let modelPath = serverConfig.zenzaiModelPath else { return false }
        return converter.zenzStatus.hasPrefix(Self.loadedZenzStatus(for: modelPath) + " ")
    }

    /// 現在のプロファイルの学習データを消去する
    ///
    /// 変換エンジンの学習メモリとdirtyフラグ、全接続の変換セッションのキャッシュをリセットして、[プロファイル非依存の入力履歴]が無効の場合は、プロファイル専用の学習ディレクトリも作り直す
    ///
    /// - Returns: 成功時は.success、ディレクトリの削除・作成に失敗した場合は、.failedを含むレスポンス
    /// - Note: 全接続の保留中確定は学習せずに破棄してから消去する
    func clearProfileLearningData() -> Hazkey_ResponseEnvelope {
        // 確定待ちの学習を残すと、消去した学習が確定時に書き戻される
        discardAllPendingCommits()
        for ref in activeStates {
            ref.value?.discardNagamochiComposition()
        }
        // ディレクトリだけを削除しても変換エンジンの未コミット一時メモリ、キャッシュ済みmemory LOUDS、dirtyフラグは残る
        // そのため次のコミットで保留エントリが、消去したばかりのディレクトリへ書き戻される
        // どちらの分岐でも変換エンジンの状態とフラグをリセットする
        converter.resetMemory()
        learningDataNeedsCommit = false
        protectedLearnedWords.removeAll()
        // 学習メモリを消去しても、各セッションのラティス (およびZenzaiのdraft/メモ化制約) は消去前の学習エントリを含んだまま再利用される
        // 個別の削除 (forgetLearningEntries(_:)) と同じく、全接続中セッションの変換キャッシュを破棄する
        for id in liveConversionSessionIDs {
            do { try converter.withSession(id) { converter.stopComposition() } }
            catch { hazkeyLog("[hazkey] Failed to reset conversion session \(id): \(error)") }
        }
        converter.purgeZenzaiMemoizationCache()
        // 学習メモリのリセットは学習ディレクトリ配下のサブディレクトリを消さないため、Nagamochiの訂正履歴は明示的に削除する
        let historyError = eraseNagamochiHistory()
        if serverConfig.currentProfile.useProfileIndependentHistoryEffective {
            let memoryDirectory = serverConfig.memoryDirectory()
            do {
                if FileManager.default.fileExists(atPath: memoryDirectory.path) {
                    try FileManager.default.removeItem(at: memoryDirectory)
                }
                try serverConfig.createMemoryDirectoryIfNeeded()
            } catch {
                hazkeyLog("Failed to clear isolated history: \(error.localizedDescription)")
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Failed to clear profile history."
                }
            }
        }
        if let historyError {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Failed to clear history: \(historyError)"
            }
        }
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// 学習履歴を読みと表記の組ごとに1行へまとめて、ページ単位で返す
    ///
    /// 学習メモリは読み・表記・左右の品詞ID (CID) の組ごとに1行を保存するため、同じ表記でもCIDの異なる複数行になりうる
    /// (例: 1回の確定による文節のエントリと全文のエントリ)
    ///
    /// まとめた行は使用回数を合算し、最終使用日は最も新しい値を使う
    ///
    /// - Parameters:
    ///   - query: 検索文字列 (空の場合は全件)
    ///   - offset: ページの開始位置
    ///   - limit: 1ページの行数 (1〜200に丸める)
    /// - Returns: ページ内の行と、検索に一致した行の総数
    /// - Throws: offsetが列挙上限を超える場合は、LearningHistoryError.invalidOffset、学習メモリの読込に失敗した場合は変換エンジンのエラー
    /// - Note: 削除時は候補の学習削除ホットキーと同じく全てのCIDのエントリを削除するため、クライアントにはCIDを公開しない
    func listLearningEntries(
        query: String,
        offset: UInt32,
        limit: UInt32
    ) throws -> (entries: [Hazkey_Config_LearningHistoryEntry], totalCount: Int) {
        guard offset <= Self.learningEnumerationLimit else {
            throw LearningHistoryError.invalidOffset
        }
        let pageLimit = min(max(Int(limit), 1), 200)
        var surfaceOrder: [LearningSurfaceKey] = []
        var mergedSurfaces: [LearningSurfaceKey: (reading: String, word: String, count: Int, lastUsed: Date)] = [:]
        for entry in try allLearningMemoryEntries()
        where learningHistoryMatches(query: query, reading: entry.data.ruby, word: entry.data.word) {
            let key = LearningSurfaceKey(reading: entry.data.ruby, word: entry.data.word)
            if mergedSurfaces[key] == nil {
                surfaceOrder.append(key)
                mergedSurfaces[key] = (entry.data.ruby, entry.data.word, Int(entry.count), entry.lastUsed)
            } else {
                mergedSurfaces[key]!.count += Int(entry.count)
                if mergedSurfaces[key]!.lastUsed < entry.lastUsed {
                    mergedSurfaces[key]!.lastUsed = entry.lastUsed
                }
            }
        }
        let pageStart = min(Int(offset), surfaceOrder.count)
        let pageEnd = min(pageStart + pageLimit, surfaceOrder.count)
        let entries = surfaceOrder[pageStart..<pageEnd].map { key in
            Hazkey_Config_LearningHistoryEntry.with {
                let surface = mergedSurfaces[key]!
                $0.reading = surface.reading
                $0.word = surface.word
                $0.count = UInt32(clamping: surface.count)
                $0.lastUsedUnixDay = UInt32(clamping: max(0, Int(surface.lastUsed.timeIntervalSince1970 / 86_400)))
            }
        }
        return (entries, surfaceOrder.count)
    }

    /// 指定した学習エントリを削除し、全接続の変換キャッシュを無効化する
    ///
    /// 削除前に全てのキーが学習メモリに存在することを確認し、一つでも無ければ何も削除しない
    ///
    /// - Parameters:
    ///   - keys: 削除するエントリの読み・表記・左右の品詞ID (重複は1件にまとめる)
    /// - Returns: 削除したエントリ数
    /// - Throws: 存在しないキーが含まれる場合はLearningHistoryError.unknownEntry、
    ///   CIDがIntで表せない場合はLearningHistoryError.unsupportedCID、照会・削除に失敗した場合は変換エンジンのエラー
    /// - Note: 変換エンジンの削除は直ちにディスクへ反映され、各接続の組成テキストは変更しない
    ///   削除の前に全接続の保留中確定を解決し、確定待ちの学習を削除の対象に含める
    func forgetLearningEntries(
        _ keys: [(reading: String, word: String, lcid: UInt32, rcid: UInt32)]
    ) throws -> UInt32 {
        guard keys.count <= Self.learningDeletionLimit else { throw LearningHistoryError.tooManyDeletionEntries }
        guard !keys.isEmpty else { return 0 }
        // エントリは自身のreadingにのみ保存されるため、要求されたreadingのみをポイント照会すれば全件走査と同等
        let readings = Array(Set(keys.map(\.reading)))
        // 照会できない要求で確定取消の機会を失わせないため、照会できることを先に確かめる
        _ = try learningMemoryKeys(exactReadings: readings)
        settleAllPendingCommits(recordsNagamochi: false)

        // 保存前の学習も照会に含めるため、確定した直後の語も削除できる
        let existingKeys = Set(
            try learningMemoryKeys(exactReadings: readings).map {
                LearningHistoryKey(
                    reading: $0.reading,
                    word: $0.word,
                    lcid: UInt32(clamping: $0.lcid),
                    rcid: UInt32(clamping: $0.rcid))
            })
        var uniqueKeys: [LearningHistoryKey] = []
        var seenKeys: Set<LearningHistoryKey> = []
        for key in keys {
            let historyKey = LearningHistoryKey(
                reading: key.reading, word: key.word, lcid: key.lcid, rcid: key.rcid)
            guard existingKeys.contains(historyKey) else { throw LearningHistoryError.unknownEntry }
            if seenKeys.insert(historyKey).inserted {
                uniqueKeys.append(historyKey)
            }
        }
        return try deleteVerifiedLearning(uniqueKeys, unprotecting: keys.map { (reading: $0.reading, word: $0.word) })
    }

    /// 呼び出し元で件数と存在を検証した学習エントリと、同じ語を含むNagamochiの訂正履歴を削除する
    ///
    /// - Parameters:
    ///   - keys: 削除するエントリ (重複なし。学習データが無い語では空)
    ///   - surfaces: 保護を外し、訂正履歴から消す読みと表記の組
    /// - Returns: 削除したエントリ数
    /// - Throws: 品詞IDがIntで表せない場合はLearningHistoryError.unsupportedCID、削除に失敗した場合はそのエラー
    private func deleteVerifiedLearning(
        _ keys: [LearningHistoryKey], unprotecting surfaces: [(reading: String, word: String)]
    ) throws -> UInt32 {
        let entries = try keys.map { key in
            guard let lcid = Int(exactly: key.lcid), let rcid = Int(exactly: key.rcid) else {
                throw LearningHistoryError.unsupportedCID
            }
            return (key: key, lcid: lcid, rcid: rcid)
        }
        protectedLearnedWords.remove(surfaces)
        // 削除APIが書込み後にthrowする場合も、変更済みの学習を古いラティスから復活させない
        defer {
            if !entries.isEmpty { invalidateLearningCaches() }
        }
        for (key, lcid, rcid) in entries {
            if let learningEntryDeleter {
                try learningEntryDeleter(key.reading, key.word, lcid, rcid)
            } else {
                try converter.forgetLearningMemory(
                    reading: key.reading, word: key.word, lcid: lcid, rcid: rcid)
            }
        }
        // 学習の削除に失敗した場合に訂正履歴のみを失わないよう、最後に消す
        if let historyError = forgetNagamochiCorrections(surfaces) { throw historyError }
        return UInt32(entries.count)
    }

    private func invalidateLearningCaches() {
        // 削除済みエントリを以降の変換候補に再出現させてはならない
        // 組成テキストが変わらない場合、変換エンジンは各セッションのラティス (およびZenzaiのdraft/メモ化制約) を再利用するため、
        // 古いキャッシュから削除済みエントリが候補リストに復活しうる
        //
        // 全接続中セッションをリセットして、キャッシュされた変換状態だけを破棄する
        // 接続ごとのHazkeyServerStateが持つ組成テキストとディスク上の学習メモリには影響しない
        for id in liveConversionSessionIDs {
            do { try converter.withSession(id) { converter.stopComposition() } }
            catch { hazkeyLog("[hazkey] Failed to reset conversion session \(id): \(error)") }
        }
        converter.purgeZenzaiMemoizationCache()
    }

    /// 読みと表記が一致する学習エントリを、品詞ID (CID) にかかわらず全て削除する
    ///
    /// 候補の学習削除ホットキー (deleteCandidateLearningData) と同じ動作で、設定画面の学習履歴ダイアログから使用する
    ///
    /// 保存エントリが無い読みと表記は読み飛ばすため、処理中に削除済みの行があっても一括削除全体は失敗しない
    ///
    /// - Parameter surfaces: 削除する読みと表記の組
    /// - Returns: 実際に削除したエントリ数 (CID違いを個別に数える)
    /// - Throws: 学習メモリの照会・削除に失敗した場合はそのエラー
    /// - Note: 削除の前に全接続の保留中確定を解決し、確定待ちの学習を削除の対象に含める
    func forgetLearningSurfaces(_ surfaces: [(reading: String, word: String)]) throws -> UInt32 {
        guard surfaces.count <= Self.learningDeletionLimit else { throw LearningHistoryError.tooManyDeletionEntries }
        var requestedSurfaces: Set<LearningSurfaceKey> = []
        let targets = surfaces.filter {
            requestedSurfaces.insert(LearningSurfaceKey(reading: $0.reading, word: $0.word)).inserted
        }
        return try forgetLearning(of: targets.map { (readings: [$0.reading], word: $0.word) }, unprotecting: surfaces)
    }

    /// 表記と読みの候補に一致する学習エントリを、品詞ID (CID) にかかわらず全て削除する
    ///
    /// 学習データが無い語でも、Nagamochiの訂正履歴は残さない
    ///
    /// - Parameters:
    ///   - targets: 削除する表記と、その読みの候補 (同じ読みと表記の組を重複させない)
    ///   - surfaces: 保護を外し、訂正履歴から消す読みと表記の組
    /// - Returns: 実際に削除したエントリ数 (CID違いを個別に数える)
    /// - Throws: 件数が上限を超える場合はLearningHistoryError.tooManyDeletionEntries、照会・削除に失敗した場合はそのエラー
    func forgetLearning(
        of targets: [(readings: [String], word: String)], unprotecting surfaces: [(reading: String, word: String)]
    ) throws -> UInt32 {
        guard !targets.isEmpty else { return 0 }
        func resolve() throws -> [LearningHistoryKey] {
            var keys: [LearningHistoryKey] = []
            for target in targets {
                keys += try matchingLearningEntryKeys(readings: target.readings, word: target.word)
                guard keys.count <= Self.resolvedLearningDeletionLimit else {
                    throw LearningHistoryError.tooManyDeletionEntries
                }
            }
            return keys
        }
        // 失敗する要求で確定取消の機会を失わせないため、保留中の確定を解決する前にも照会する
        _ = try resolve()
        settleAllPendingCommits(recordsNagamochi: false)
        return try deleteVerifiedLearning(try resolve(), unprotecting: surfaces)
    }

    /// 学習メモリに保存されたエントリを列挙する
    ///
    /// 変換エンジンの単一走査APIを1回だけ呼び、learningEnumerationLimit件までを返す
    ///
    /// - Returns: 学習メモリのエントリ (読み・表記・品詞ID・使用回数・最終使用日時)
    /// - Throws: 学習メモリの読込に失敗した場合は変換エンジンのエラー
    /// - Note: 接続ごとのHazkeyServerStateやテストからも使うため、privateにはしない
    func allLearningMemoryEntries() throws -> [LearningMemoryEntry] {
        try converter.allLearningMemoryEntries(limit: Self.learningEnumerationLimit).entries
    }

    /// 指定した読みの学習エントリのキーを、保存済みの学習と保存前の学習の両方から、読みのポイント照会で取得する
    ///
    /// 確定した語の学習は、学習データの保存 (save_learning_data要求・切断・設定の保存・学習の削除) まで変換エンジンのメモリ上にだけある
    ///
    /// 保存済みの学習だけを照会すると、確定した直後の語に削除可能の注釈が付かず、削除もできないため、保存前の学習も合わせて返す
    ///
    /// テスト用の差し替え口 (learningSurfaceKeyLookup) が設定されていればそちらを使う
    ///
    /// - Parameter readings: 照会する読み (カタカナに正規化済みであること)
    /// - Returns: 一致したエントリの読み・表記・左右の品詞ID (保存済みと保存前の両方にあるエントリは1件にまとめる)
    /// - Throws: 学習メモリのシャードが破損・欠落している場合や、学習が一時停止中の場合は変換エンジンのエラー
    /// - Important: 保存済みの学習の照会に失敗した場合は、保存前の学習だけを返さずにエラーを投げる (照会失敗時の縮退動作を保つため)
    private func learningMemoryKeys(
        exactReadings readings: [String]
    ) throws -> [PersistedLearningMemoryKey] {
        if let learningSurfaceKeyLookup {
            return try learningSurfaceKeyLookup(readings)
        }
        let persistedKeys = try converter.persistedLearningMemoryKeys(exactReadings: readings)
        let pendingKeys = converter.pendingLearningMemoryKeys(exactReadings: readings)
        guard !pendingKeys.isEmpty else { return persistedKeys }
        // 保存済みと保存前で同じキーが重なる場合 (保存後に同じ語を再び確定した場合など) は1件にまとめる
        var seenKeys: Set<PersistedLearningMemoryKey> = []
        return (persistedKeys + pendingKeys).filter { seenKeys.insert($0).inserted }
    }

    /// 指定した読みの学習エントリ (保存前の学習を含む) を、読みと表記の組のキーで返す
    ///
    /// 変換候補に削除可能の注釈 (has_learning_entry) を付けるために使う
    ///
    /// - Parameter readings: 照会する読み
    /// - Returns: 学習済みの読みと表記の組
    /// - Throws: 学習メモリの照会に失敗した場合は変換エンジンのエラー
    /// - Precondition: 読みはトライの完全一致で引くため、事前にカタカナに正規化しておくこと
    func learningSurfaceKeys(forReadings readings: [String]) throws -> Set<LearningSurfaceKey> {
        Set(
            try learningMemoryKeys(exactReadings: readings).map {
                LearningSurfaceKey(reading: $0.reading, word: $0.word)
            })
    }

    /// 複数の読みのいずれかと表記が一致する学習エントリ (保存前の学習を含む) を、品詞ID (CID) にかかわらず全て返す
    ///
    /// 通常変換の候補は切り詰めた入力読み、予測候補は候補全体の読みで保存されるため、両方の読みで照合する
    ///
    /// 同じエントリは1件にまとめる
    ///
    /// - Parameters:
    ///   - readings: 候補の読み (空文字列は無視する)
    ///   - word: 候補の表記
    /// - Returns: 削除対象のキー
    /// - Throws: 学習メモリの照会に失敗した場合は変換エンジンのエラー
    /// - Important: 全ての読みを1回の照会にまとめること (読みごとに照会してはならない)
    private func matchingLearningEntryKeys(readings: [String], word: String) throws -> [LearningHistoryKey] {
        var targets: Set<LearningSurfaceKey> = []
        for reading in readings where !reading.isEmpty {
            targets.insert(LearningSurfaceKey(reading: reading, word: word))
        }
        guard !targets.isEmpty else { return [] }

        var seenKeys: Set<LearningHistoryKey> = []
        var matches: [LearningHistoryKey] = []
        for key in try learningMemoryKeys(exactReadings: targets.map(\.reading))
        where targets.contains(LearningSurfaceKey(reading: key.reading, word: key.word)) {
            let historyKey = LearningHistoryKey(
                reading: key.reading, word: key.word,
                lcid: UInt32(clamping: key.lcid), rcid: UInt32(clamping: key.rcid))
            guard seenKeys.insert(historyKey).inserted else { continue }
            matches.append(historyKey)
        }
        return matches
    }

    /// 学習メモリ照会の失敗をログへ出力する
    ///
    /// 注釈の照会は打鍵ごとに実行されるため、60秒に1回までに間引く
    ///
    /// - Parameter error: 照会で発生したエラー
    func reportLearningLookupFailure(_ error: Error) {
        let now = ContinuousClock.now
        if let lastLearningLookupFailureLog,
            now - lastLearningLookupFailureLog < Self.learningLookupFailureLogInterval
        {
            return
        }
        lastLearningLookupFailureLog = now
        hazkeyLog("Failed to look up learning memory for annotations: \(error)")
    }

    /// 学習データの保存失敗をログへ出力する
    ///
    /// dirtyフラグが立っている間は保存の契機ごとに再試行するため、ディスク障害が続いてもログが増え続けないよう、60秒に1回までに間引く
    ///
    /// - Parameter error: 保存で発生したエラー
    func reportLearningCommitFailure(_ error: Error) {
        let now = ContinuousClock.now
        if let lastLearningCommitFailureLog,
            now - lastLearningCommitFailureLog < Self.learningCommitFailureLogInterval
        {
            return
        }
        lastLearningCommitFailureLog = now
        hazkeyLog("Failed to persist learning memory: \(error)")
    }

    // MARK: Nagamochiの訂正履歴

    /// Nagamochiの訂正履歴の失敗をログへ出力する
    ///
    /// 失敗しても入力は止めず、ディスク障害が続いてもログが増え続けないよう、60秒に1回までに間引く
    ///
    /// - Parameter error: 発生したエラー
    func reportNagamochiHistoryFailure(_ error: any Error) {
        let now = ContinuousClock.now
        if let lastNagamochiHistoryFailureLog,
            now - lastNagamochiHistoryFailureLog < Self.learningCommitFailureLogInterval
        {
            return
        }
        lastNagamochiHistoryFailureLog = now
        hazkeyLog("Failed to update Nagamochi correction history: \(error)")
    }

    /// 現在の設定で訂正履歴を記録する場合の、記録先とZenzaiの設定
    ///
    /// - Returns: 学習か訂正履歴を記録しない設定か、ニューラル変換が無効な場合はnil
    func nagamochiDestination() -> (NagamochiComposition.Destination, HazkeyServerConfig.ZenzaiRequestSnapshot)? {
        guard baseConvertRequestOptions.learningType == .inputAndOutput,
            serverConfig.currentProfile.nagamochiCorrectionHistoryEffective
        else { return nil }
        let snapshot = serverConfig.makeZenzaiRequestSnapshot()
        guard case .on(let modelURL, _) = snapshot else { return nil }
        return (
            .init(
                memoryDirectory: serverConfig.memoryDirectory(), modelURL: modelURL,
                historyGeneration: converter.zenzaiCorrectionHistoryGeneration),
            snapshot)
    }

    /// 確定した部分の列を訂正履歴へ記録する
    ///
    /// 列を作った後に保存先・モデル・学習の設定・履歴の世代が変わった場合は記録しない
    ///
    /// - Parameter composition: 組成で確定した部分の列
    /// - Note: 再帰型でないモデルでは変換エンジンが何もしない
    ///   失敗は入力を止めず、ログのみに残す
    func recordNagamochiComposition(_ composition: NagamochiComposition) {
        guard composition.destination == nagamochiDestination()?.0 else { return }
        let perfProbe = PerfProbe.shared
        let excludedCount = composition.parts.lazy.filter { $0 == nil }.count
        perfProbe?.addCount("nagamochi_record_excluded", excludedCount)
        let batch = composition.batch()
        guard !batch.records.isEmpty else { return }
        perfProbe?.addCount("nagamochi_record_attempts")
        perfProbe?.addCount(
            "nagamochi_record_corrections",
            batch.records.filter { if case .correction = $0 { true } else { false } }.count)
        let options = composition.options
        do {
            let recorded = try withGPUCrashGuard(
                deviceName: gpuCrashGuardDeviceName(for: options.zenzaiMode, config: serverConfig)
            ) {
                // 訂正履歴の記録をaux_の枠へ積む
                try PerfProbe.akkcCall(.aux) {
                    if let nagamochiHistoryRecorder {
                        return try nagamochiHistoryRecorder(batch, options)
                    }
                    return try converter.recordNagamochiHistory(
                        batch.records, options: options, correctionTerms: batch.correctionTerms)
                }
            }
            perfProbe?.addCount(recorded ? "nagamochi_record_ok" : "nagamochi_record_failed")
        } catch {
            perfProbe?.addCount("nagamochi_record_failed")
            reportNagamochiHistoryFailure(error)
        }
    }

    /// 次の打鍵に備えたNagamochiの先読みを実行する (ニューラル変換を使用できない場合は予約のみを捨てる)
    ///
    /// 要求の外で実行するため、証跡には単独の行として記録する
    func prepareReadingState() {
        let perfProbe = PerfProbe.shared
        let measurement = perfProbe?.begin(type: "prepareReadingState")
        defer {
            if let measurement { perfProbe?.finish(measurement) }
        }
        withGPUCrashGuard(deviceName: serverConfig.gpuCrashGuardDeviceName()) {
            PerfProbe.akkcCall(.aux) {
                converter.prepareReadingState(allowsInference: serverConfig.isZenzaiUsable)
            }
        }
    }

    /// 未保存の訂正履歴を保存する
    func flushNagamochiHistory() {
        do {
            try PerfProbe.akkcCall(.aux) {
                try converter.flushNagamochiHistory()
            }
        } catch {
            reportNagamochiHistoryFailure(error)
        }
    }

    /// 全接続の確定待ちと部分確定の列を記録して、訂正履歴を保存する
    ///
    /// サーバの終了と、訂正履歴の保存先やモデルを切り替える前に呼ぶ
    func recordAllNagamochiCompositions() {
        settleAllPendingCommits()
        for ref in activeStates {
            ref.value?.recordNagamochiComposition()
        }
        flushNagamochiHistory()
    }

    /// 全接続の列を記録して保存し、メモリ上の訂正履歴を捨てる
    func releaseNagamochiHistory() {
        recordAllNagamochiCompositions()
        PerfProbe.akkcCall(.aux) {
            converter.discardNagamochiHistory()
        }
    }

    /// 全接続の列を記録して保存し、読み込んだモデルを手放す
    ///
    /// 同じパスのファイルを置き換えた場合も、次の変換で新しいファイルを読み込む
    func releaseZenzaiModel() {
        recordAllNagamochiCompositions()
        PerfProbe.akkcCall(.aux) {
            converter.releaseZenzaiResources()
        }
    }

    /// 設定を保存する前に、旧い設定が有効な間に訂正履歴へ記録して保存する
    ///
    /// 訂正履歴の記録先が変わる場合は、部分確定の列も記録して、旧い履歴を持ち越さない
    ///
    /// - Parameter profile: 保存後の現在のプロファイル
    private func prepareNagamochiHistoryForConfigChange(to profile: Hazkey_Config_Profile?) {
        func destinationSettings(_ profile: Hazkey_Config_Profile) -> [String] {
            [
                HazkeyServerConfig.memoryDirectory(for: profile).path, String(profile.zenzaiEnable),
                profile.zenzaiBackendDeviceName,
                String(profile.useZenzaiCustomWeight), profile.zenzaiWeightPath,
                String(profile.useInputHistory), String(profile.stopStoreNewHistory),
                String(profile.nagamochiCorrectionHistoryEffective),
            ]
        }
        if let profile, destinationSettings(profile) != destinationSettings(serverConfig.currentProfile) {
            releaseNagamochiHistory()
        } else {
            settleAllPendingCommits()
            flushNagamochiHistory()
        }
    }

    /// 語の削除で残した訂正を1件のみ積み直す (ニューラル変換を使用できない場合は中断する)
    ///
    /// 要求の外で実行するため、証跡には単独の行として記録する
    func rebuildNagamochiHistoryStep() {
        let perfProbe = PerfProbe.shared
        let measurement = perfProbe?.begin(type: "rebuildNagamochiHistory")
        defer {
            if let measurement { perfProbe?.finish(measurement) }
        }
        withGPUCrashGuard(deviceName: serverConfig.gpuCrashGuardDeviceName()) {
            PerfProbe.akkcCall(.aux) {
                converter.rebuildNagamochiHistoryStep(allowsInference: serverConfig.isZenzaiUsable)
            }
        }
    }

    /// 現在の学習の保存先にある全モデルの訂正履歴を消す
    ///
    /// - Returns: 消せなかった場合のエラー (学習データの削除は呼び出し元で続ける)
    func eraseNagamochiHistory() -> NagamochiHistoryEraseError? {
        removeNagamochiHistory { try converter.forgetNagamochiHistory(directory: $0) }
    }

    /// 現在の学習の保存先にある全モデルの訂正履歴から、指定した語を含む訂正のみを消す
    ///
    /// - Parameter surfaces: 消す語の読みと表記
    /// - Returns: 消せなかった場合のエラー
    private func forgetNagamochiCorrections(_ surfaces: [(reading: String, word: String)]) -> NagamochiHistoryEraseError? {
        let terms = surfaces.map { ZenzaiCheckpointTerm(reading: $0.reading, surface: $0.word) }
        return removeNagamochiHistory { try converter.forgetNagamochiCorrections(terms, directory: $0) }
    }

    private func removeNagamochiHistory(_ body: (URL) throws -> Void) -> NagamochiHistoryEraseError? {
        do {
            // 訂正履歴の削除をaux_の枠へ積む
            try PerfProbe.akkcCall(.aux) { try body(serverConfig.memoryDirectory()) }
            return nil
        } catch {
            reportNagamochiHistoryFailure(error)
            return NagamochiHistoryEraseError(underlying: error)
        }
    }

    /// 旧形式の訂正履歴と、中断した消去の残りを消す
    func cleanUpNagamochiLeftovers() {
        do {
            try KanaKanjiConverter.cleanUpNagamochiLeftovers(directory: serverConfig.memoryDirectory())
        } catch {
            reportNagamochiHistoryFailure(error)
        }
    }
}

// MARK: - 接続ごとの組成セッション

/// 1つのソケット接続に結び付いた、入力中の組成セッション
///
/// HazkeyServerは、接続を受け入れるたびにこのオブジェクトを1つ生成して、切断時に破棄する
///
/// 重い変換エンジン・設定・ユーザ辞書・絵文字プロバイダは、サーバ全体の共有リソース (HazkeySharedResources) に置く
///
/// このオブジェクトが持つのは、組成ごとの状態 (組成テキスト・候補リスト・[Shift]キーと直接入力モードの状態・Zenzaiの左文脈) と、
/// 共有の変換エンジン内でこの接続の状態を選ぶ変換セッションIDだけである
///
/// 組成状態に触れる変換エンジンの呼び出しは全てwithConversionSession内で行い、同時に接続したクライアント同士が互いの未確定の入力を参照しないようにする
///
/// - Note: 学習メモリはサーバ全体で共有する
class HazkeyServerState {
    // MARK: 共有リソースと変換セッション

    /// 全接続で共有するサーバ全体のリソース
    let shared: HazkeySharedResources
    /// 共有の変換エンジン内で、この接続の組成状態を選ぶ変換セッションID
    let conversionSessionID: KanaKanjiConverter.ConversionSessionID
    /// 変換セッションを解放済みかどうか (close()を冪等にするために使う)
    private var isClosed = false
    /// 誤字の訂正案を1件ずつ独立に評価するための変換セッションID
    ///
    /// 訂正案は元の入力と読みが異なるため、主変換のセッション状態 (ラティスやニューラル変換キャッシュ) を汚さないよう別セッションで評価する
    ///
    /// 訂正案の数だけ遅延して確保し、この接続の切断時にまとめて解放する
    private var typoCorrectionSessionIDs: [KanaKanjiConverter.ConversionSessionID] = []
    /// 訂正を適用しない元の読みを一度だけ評価するための変換セッションID
    ///
    /// 訂正案は常にニューラル変換なしで評価するため、ニューラル変換が有効なときは同じ条件で測った基準値が必要になる
    ///
    /// 基準値は接続ごとに一度求めればよいため、必要になった時点で1つだけ確保する
    private var typoBaselineSessionID: KanaKanjiConverter.ConversionSessionID?
    /// 英字の名前を置き換えた写し (RomanNameConversion) を変換するための変換セッションID
    ///
    /// 変換エンジンは直前の結果を次の要求へ引き継ぐため、主セッションで変換すると、綴りの続きが日本語だった場合に候補が変わる
    private var nameConversionSessionID: KanaKanjiConverter.ConversionSessionID?
    /// 日本語か名前かを辞書の点数で比べる変換に使用するセッション
    private var nameScoringSessionID: KanaKanjiConverter.ConversionSessionID?
    /// この組成で採点した、モデルと左文脈と名前にした場合の読みと日本語の読みごとの、名前の方が文脈に合う度合い (採点できなかった場合はnil)
    private var romanNameScores: [[String]: Float?] = [:]
    /// 直前の変換の要求が、名前の変換用のセッションを使用したかどうか
    private var lastRequestUsedNameSession = false
    /// 区切り全文要求で読みを超えたために除外した候補の累計件数 (テストから観測する)
    var droppedAlignmentCandidateCount = 0
    /// 読み超過候補の除外をログへ出力済みかどうか (1接続につき1回だけ出す)
    private var hasReportedOversizedAlignmentCandidates = false

    /// テスト用: この接続が生成した訂正候補用セッションの数
    ///
    /// 設定OFF・トリガー無しの入力でセッションが生成されないことを検証する
    var typoCorrectionSessionCount: Int {
        typoCorrectionSessionIDs.count + (typoBaselineSessionID == nil ? 0 : 1)
    }

    /// 主変換がこの時間を超えた打鍵では誤字の訂正を省略する (テストでは短くして予算超過を再現する)
    var typoTimeBudget: Duration = .milliseconds(TypoCorrector.typoTimeBudget)
    /// 打鍵時に訂正案の評価へ使える時間で、超えたら残りの訂正案を評価しない (テストでは短くして評価の打ち切りを再現する)
    var typoEvaluationBudget: Duration = .milliseconds(TypoCorrector.typoTimeBudget)
    /// 訂正案の評価の打ち切りに使う現在時刻 (テストでは差し替えて、評価の途中で予算を超える時刻列を再現する)
    var typoClock: () -> ContinuousClock.Instant = { ContinuousClock.now }

    // MARK: 組成テキストと候補リスト

    /// 全確定後に確定取消されるまで保留する学習アクション
    ///
    /// 確定取消が可能な間は学習を確定せず、この内容を確定時に反映する
    struct PendingLearningAction {
        /// 確定した候補
        let candidate: Candidate
        /// 確定時に学習するかどうか
        let learns: Bool
        /// 保護対象の学習語を記録するときの左文脈
        let leftContextForProtectedWord: String
        /// 誤字訂正による候補かどうか
        let isTypoCorrection: Bool
    }

    /// 接続ごとに1件だけ保持する、直前の全確定スナップショット
    ///
    /// 確定取消で確定前の入力状態へ戻すために使う
    struct PendingCommitSnapshot {
        /// 確定の種類
        let commitKind: Hazkey_Commands_CommitKind
        /// クライアントが確定した文字列
        let committedText: String
        /// 確定前の組成テキスト
        let composingText: ComposingText
        /// 確定前の入力モード
        let inputMode: Hazkey_Commands_CurrentInputModeInfo.InputMode
        /// 確定前のZenzaiの左文脈
        let zenzaiLeftContext: String
        /// 確定前のZenzaiの右文脈
        let zenzaiRightContext: String
        /// 確定取消が行われるまで保留する学習アクション
        let learningAction: PendingLearningAction?
        /// 最後の確定を加えた、訂正履歴へ記録する列 (記録しない設定の場合はnil)
        let nagamochiComposition: NagamochiComposition?
        /// 確定前の組成の、固定で英字に置き換えた名前
        let pinnedNames: [PinnedRomanName]
    }

    /// 確定取消待ちの直前全確定スナップショット
    var pendingCommit: PendingCommitSnapshot?
    /// 確定取消の復帰直後に1回だけauto_convert_min_charsを迂回する対象の読み
    private var restoreLiveConversionComposition: String?

    /// 入力中の組成テキスト
    var composingText: ComposingTextBox = ComposingTextBox()
    /// 最後にクライアントへ返した候補リスト (確定・予測受入・学習削除で候補の位置から引く)
    var currentCandidateList: [DisplayedCandidate]? {
        didSet {
            candidateCompositionSnapshot = currentCandidateList == nil ? nil : composingText.value
            candidateLeftContextSnapshot = currentCandidateList == nil ? nil : zenzaiLeftContextForModel
            currentLiveCandidateIndex = nil
            if currentCandidateList == nil {
                nagamochiTopCandidates = [:]
                nagamochiCandidateRequest = nil
            }
        }
    }
    /// サジェストの候補リスト内で、ライブ変換として表示している候補の位置
    ///
    /// サジェスト以外の候補リストや、ライブ変換を表示していない場合はnil
    ///
    /// currentCandidateListを書き換えると消えるため、候補リストを格納した後に設定する
    private var currentLiveCandidateIndex: Int?
    /// 最後に作った候補リストの、読みごとの変換エンジンの先頭候補 (Zenzaiが無効な変換では空)
    ///
    /// - Note: 実モデル無しで訂正の判定を試験するため、テストから設定できるようにしている
    var nagamochiTopCandidates: [String: Candidate] = [:]
    /// 最後に作った候補リストの入力と変換の設定 (確定時に、特殊変換が作った表記を調べる)
    ///
    /// - Note: 実モデル無しで除外を試験するため、テストから設定できるようにしている
    var nagamochiCandidateRequest: (input: ComposingText, options: ConvertRequestOptions)?
    /// 変換を始めた時点で組成全体を占めていた候補
    private var nagamochiOriginal: NagamochiComposition.Original?
    /// 組成で確定した部分の列 (組成の終了でまとめて記録する)
    private(set) var nagamochiComposition: NagamochiComposition?
    private var candidateCompositionSnapshot: ComposingText?
    /// 候補リストを作った時点のZenzaiの左文脈
    ///
    /// フロントエンドは確定の直前に確定語を周辺テキストへ加えて送るため、確定時の左文脈ではなくこれを記録に使う
    private var candidateLeftContextSnapshot: String?
    static let maxComposingCharacters = 512
    /// 組成テキストとして保持できる入力要素数の上限
    ///
    /// 表示が空になる入力や短い読みへ縮約される入力も数え、見えない入力列の増大を防ぐ
    static let maxComposingInputElements = 4096
    /// 組成テキストのUTF-8バイト数の上限 (結合文字を連ねた巨大な1文字で文字数の上限を回避させない)
    static let maxComposingUTF8Bytes = 8192
    /// 1回の入力で受け付ける1文字のUTF-8バイト数の上限 (ZWJ絵文字の最長の列より十分に大きい)
    static let maxInputCharacterUTF8Bytes = 128

    /// 組成テキストとして保持できる大きさを超えるかを返す
    ///
    /// - Parameter text: 判定する読み
    /// - Returns: 文字数またはUTF-8バイト数の上限を超える場合はtrue
    static func exceedsComposingLimit(_ text: String) -> Bool {
        text.utf8.count > maxComposingUTF8Bytes || text.count > maxComposingCharacters
    }

    /// 組成テキストの入力列と読みが保持上限を超えるかを返す
    ///
    /// 表示されない要素も含む[input]の数と、[convertTarget]の文字数・UTF-8バイト数を検査する
    ///
    /// - Parameter text: 判定する組成テキスト
    /// - Returns: いずれかの上限を超える場合はtrue
    static func exceedsComposingLimit(_ text: ComposingText) -> Bool {
        text.input.count > maxComposingInputElements || exceedsComposingLimit(text.convertTarget)
    }

    /// 編集前後の組成テキストを比較し、保持上限に抵触する編集の失敗応答を返す
    ///
    /// 削除・部分確定でも、[mapped]の出力途中を編集すると[frozen]への展開で入力要素が増える
    ///
    /// コピーで検査し、上限を超える項目があれば、その項目が編集前より小さくなる場合だけ許可する
    ///
    /// - Parameters:
    ///   - previous: 編集前の組成テキスト
    ///   - next: コピー上で編集した後の組成テキスト
    /// - Returns: 拒否する場合は[.failed]を含むレスポンス、許可する場合はnil
    /// - Note: 呼び出し元は組成・候補・学習・セッションを変更する前に検査し、リセットによる回復も可能にする
    static func composingEditLimitFailure(from previous: ComposingText, to next: ComposingText)
        -> Hazkey_ResponseEnvelope? {
        if next.input.count > maxComposingInputElements, next.input.count >= previous.input.count {
            return composingInputLimitFailure()
        }
        if (next.convertTarget.utf8.count > maxComposingUTF8Bytes
            && next.convertTarget.utf8.count >= previous.convertTarget.utf8.count)
            || (next.convertTarget.count > maxComposingCharacters
                && next.convertTarget.count >= previous.convertTarget.count) {
            return composingLimitFailure()
        }
        return nil
    }

    /// 組成テキストの入力要素数が上限を超える場合の失敗応答を作る
    ///
    /// - Returns: [.failed]と[maxComposingInputElements]を示すエラーメッセージを含むレスポンス
    private static func composingInputLimitFailure() -> Hazkey_ResponseEnvelope {
        Hazkey_ResponseEnvelope.with {
            $0.status = .failed
            $0.errorMessage = "Composing text is limited to \(maxComposingInputElements) inputs."
        }
    }

    /// 予測候補の受け入れ後に保持する入力要素数の上界を求める
    ///
    /// 未確定ローマ字の除去あり・なしをコピー上で試し、入力要素数の大きい方を返す
    ///
    /// - Parameters:
    ///   - reading: 予測候補の読み全体
    ///   - composing: 受け入れ前の組成テキスト
    /// - Returns: 現在の入力要素数以上の上界、カーソルが末尾にない場合は現在の入力要素数
    /// - Note: カスタム入力テーブルの出力途中を削除して、入力要素が展開される場合も数える
    static func predictionInputElementUpperBound(reading: String, composing: ComposingText) -> Int {
        guard composing.isAtEndIndex else { return composing.input.count }
        let reading = reading.toHiragana()
        let currentReading = composing.convertTarget.toHiragana()
        let pendingRomanCount = composing.input.last?.inputStyle == .direct ? 0 :
            currentReading.reversed().prefix { character in
                character.isASCII && character.isLetter
            }.count
        // 変換エンジンのフォークは、必要に応じて未確定ローマ字を除き、残りの読みを[direct]入力で追加する
        // 接尾辞の判定APIは非公開のため、除去あり・なしをコピーで試し、大きい方を事前検査する
        // コピーでの削除は、カスタム入力テーブルの出力途中の分割による[input]の増加も捕捉する
        // 通常のかな入力や[direct]入力では、実際の受け入れ後の入力要素数と一致する
        var upperBound = composing.input.count
        for droppedSuffixCount in Set([0, pendingRomanCount]) {
            let baseReading = String(currentReading.dropLast(droppedSuffixCount))
            guard reading.hasPrefix(baseReading), reading.count > baseReading.count else { continue }
            var grown = composing
            if droppedSuffixCount > 0 {
                grown.deleteBackwardFromCursorPosition(count: droppedSuffixCount)
            }
            grown.insertAtCursorPosition(String(reading.dropFirst(baseReading.count)), inputStyle: .direct)
            upperBound = max(upperBound, grown.input.count)
        }
        return upperBound
    }

    private static func composingLimitFailure() -> Hazkey_ResponseEnvelope {
        Hazkey_ResponseEnvelope.with {
            $0.status = .failed
            $0.errorMessage =
                "Composing text is limited to \(maxComposingCharacters) characters and \(maxComposingUTF8Bytes) bytes."
        }
    }
    /// currentCandidateListがサジェストと変換のどちらで作られたか
    ///
    /// 候補の学習削除後は同じモードで候補リストを作り直す (サジェストの候補リストを変換の候補リストとして作り直すと、ライブ変換の状態が壊れる)
    ///
    /// makeCandidatesResultを呼ぶたびに記録して、currentCandidateListと常に一致させる
    var currentCandidateListIsSuggest = false
    /// Zenzaiの左文脈 (カーソルより前にある周辺テキスト。末尾leftContextMaxCharacters文字まで)
    var zenzaiLeftContext = ""
    /// Zenzaiの右文脈 (カーソルより後にある周辺テキスト。先頭rightContextMaxCharacters文字まで)
    var zenzaiRightContext = ""
    /// 左文脈として保持する最大文字数 (キャラクター単位)
    ///
    /// 変換エンジンがプロンプトに使う左文脈は末尾40文字 (ConvertRequestOptions.ZenzaiMode.maxLeftSideContextLength の既定値) で、
    /// hazkey はこの値を変更しないため、余裕を持たせた256文字だけを保持する
    /// 周辺テキスト全体 (最大1MiBの要求) を接続ごとに保持し続けることと、変換要求のたびに全体を走査することを避ける
    static let leftContextMaxCharacters = 256
    /// 右文脈として保持する最大文字数 (キャラクター単位)
    static let rightContextMaxCharacters = 40
    /// 計測用: 変換要求の結果を左右する入力 (学習データと辞書の状態は含まない)
    private struct CandidateRequestSignature: Equatable {
        let composingText: ComposingText
        let isSuggest: Bool
        let leftContext: String
        let rightContext: String
        let configRevision: UInt64
    }
    /// 計測用: 前回の変換要求の内容 (HAZKEY_PERF_EVIDENCE 設定時のみ記録し、同じ内容の要求を数える)
    private var previousCandidateRequest: CandidateRequestSignature?
    /// 計測用: 最後に受け取った周辺テキスト (HAZKEY_PERF_EVIDENCE 設定時のみ記録し、重複したsetContextを数える。文脈を消すときに破棄する)
    private var lastSurroundingContext: (text: String, anchorIndex: Int)?

    // MARK: [Shift]キーと直接入力モード

    /// [Shift]キーが単独で押されているかどうか (他のキーが入力されるとfalseになる)
    var isShiftPressedAlone = false
    /// [Shift]キーを押した時刻 (長押しの判定に使う)
    var shiftPressedAt: ContinuousClock.Instant?
    /// 現在の入力モード (かな、半角の直接入力、全角の直接入力)
    var inputMode: Hazkey_Commands_CurrentInputModeInfo.InputMode = .normal
    /// 直接入力 (サブ入力) モードかどうか (半角・全角のどちらもtrueで、ローマ字かな変換せずに文字を挿入する)
    var isSubInputMode: Bool { inputMode != .normal }
    /// [Shift]キーの押下から解放までをタップとみなす最長時間
    ///
    /// これより長い押下は長押しとして扱い、直接入力モードを切り替えない
    private static let shiftTapMaxDuration: Duration = .milliseconds(500)

    // MARK: - 共有リソースへの転送アクセサ

    // 保存先をsharedに移した後も、既存のstate.xxx呼び出し箇所 (ProtocolHandler、テスト) を変更せずにコンパイルできるようにする

    /// 共有の設定管理 (shared.serverConfigへの転送)
    var serverConfig: HazkeyServerConfig { shared.serverConfig }
    /// 共有の変換エンジン (shared.converterへの転送)
    var converter: KanaKanjiConverter { shared.converter }
    /// 変換要求の基本オプション (shared.baseConvertRequestOptionsへの転送)
    var baseConvertRequestOptions: ConvertRequestOptions {
        get { shared.baseConvertRequestOptions }
        set { shared.baseConvertRequestOptions = newValue }
    }
    /// キーマップ (shared.keymapへの転送)
    var keymap: Keymap {
        get { shared.keymap }
        set { shared.keymap = newValue }
    }
    /// 現在の入力テーブルの登録名 (shared.currentTableNameへの転送)
    var currentTableName: String {
        get { shared.currentTableName }
        set { shared.currentTableName = newValue }
    }
    /// ユーザ辞書 (shared.userDictionaryへの転送)
    var userDictionary: UserDictionary { shared.userDictionary }
    /// Emoji 17.0直接変換の候補プロバイダ (shared.emojiProviderへの転送)
    var emojiProvider: EmojiCandidateProvider? { shared.emojiProvider }
    /// 永続化していない学習データがあるかどうか (shared.learningDataNeedsCommitへの転送)
    var learningDataNeedsCommit: Bool {
        get { shared.learningDataNeedsCommit }
        set { shared.learningDataNeedsCommit = newValue }
    }

    /// Zenzaiへ左文脈として渡す文字列 (文脈変換がOFFなら渡さないため空)
    var zenzaiLeftContextForModel: String {
        serverConfig.currentProfile.zenzaiContextualMode ? zenzaiLeftContext : ""
    }

    /// 選び直して確定した学習語を、確定時の左文脈とともに記録する
    ///
    /// 学習を保存しない設定 (入力履歴を使わない、新しい履歴を保存しない) では記録しない
    ///
    /// - Parameters:
    ///   - candidate: 確定した候補
    ///   - leftContext: 記録する左文脈 (nilの場合は候補リストを作成した時点の左文脈)
    func recordProtectedLearnedWord(_ candidate: Candidate, leftContext: String? = nil) {
        let profile = serverConfig.currentProfile
        guard profile.useInputHistory, !profile.stopStoreNewHistory else { return }
        shared.protectedLearnedWords.record(
            leftContext: leftContext ?? candidateLeftContextSnapshot ?? zenzaiLeftContextForModel,
            data: candidate.data)
    }

    /// 共有リソースを新しく生成して、接続セッションを生成する (主にテスト用)
    convenience init() {
        self.init(emojiDictionaryURL: nil)
    }

    /// 指定した絵文字辞書で共有リソースを新しく生成して、接続セッションを生成する (主にテスト用)
    ///
    /// - Parameter emojiDictionaryURL: テスト用に注入する絵文字辞書 (nilの場合は本番用のEmoji 17.0辞書を使う)
    convenience init(emojiDictionaryURL: URL?) {
        self.init(shared: HazkeySharedResources(emojiDictionaryURL: emojiDictionaryURL))
    }

    /// 共有リソース上に接続セッションを生成して、変換セッションを登録する
    ///
    /// - Parameter shared: 全接続で共有するサーバ全体のリソース
    init(shared: HazkeySharedResources) {
        self.shared = shared
        self.conversionSessionID = shared.converter.createSession()
        shared.registerConversionSession(conversionSessionID)
        shared.registerServerState(self)
    }

    /// この接続の変換セッションを解放する
    ///
    /// - Note: 冪等であり、切断処理とファイル記述子の再利用時の解放が重なって2回呼ばれても安全
    func close() {
        guard !isClosed else { return }
        settlePendingCommit()
        recordNagamochiComposition()
        shared.flushNagamochiHistory()
        isClosed = true
        shared.unregisterServerState(self)
        shared.unregisterConversionSession(conversionSessionID)
        converter.removeSession(conversionSessionID)
        // 補助セッションも主セッションと同様に解放する
        // 解放漏れがあると変換エンジン内部にセッション状態が残り続ける
        for id in typoCorrectionSessionIDs {
            shared.unregisterConversionSession(id)
            converter.removeSession(id)
        }
        typoCorrectionSessionIDs.removeAll()
        if let id = typoBaselineSessionID {
            shared.unregisterConversionSession(id)
            converter.removeSession(id)
            typoBaselineSessionID = nil
        }
        for id in [nameConversionSessionID, nameScoringSessionID].compactMap({ $0 }) {
            shared.unregisterConversionSession(id)
            converter.removeSession(id)
        }
        nameConversionSessionID = nil
        nameScoringSessionID = nil
    }

    /// この接続の変換セッションを選んで処理を実行する
    ///
    /// 変換エンジンはサーバ全体で共有され、組成ごとの状態 (ラティス・確定済みデータ・Zenzaiキャッシュ・前回の入力) は、変換セッションごとに管理される
    ///
    /// そのため、組成を扱う呼び出しは必ずこのメソッドを経由する
    ///
    /// - Parameter body: 変換セッションを選んだ状態で実行する処理
    /// - Returns: 処理の戻り値 (変換セッションが使えない場合はnil)
    private func withConversionSession<T>(_ body: () throws -> T) -> T? {
        withConversionSession(conversionSessionID, body)
    }

    /// 指定した変換セッションを選んで処理を実行する
    private func withConversionSession<T>(
        _ id: KanaKanjiConverter.ConversionSessionID, _ body: () throws -> T
    ) -> T? {
        do { return try converter.withSession(id, operation: body) }
        catch { hazkeyLog("[hazkey] Conversion session unavailable: \(error)"); return nil }
    }

    /// 設定の変更を共有リソースへ反映した後、この接続の組成状態をリセットする
    ///
    /// - Parameter preservingComposition: trueのとき、入力中の組成 (入力列・カーソル・Zenzaiの左右文脈・サブ入力モード) を残し、候補リストだけを捨てる
    /// - Note: 他の接続の組成状態はリセットしない
    /// - Note: 変更が[auto_convert_mode]だけの保存 (ライブ変換のトグル) で使う
    ///   クライアントは組成が残る前提で候補を出し直すため、組成を消すと画面に残った古い候補が確定できなくなる
    ///   候補リストは捨てるので、古い候補番号での確定は拒否される
    func reinitializeConfiguration(preservingComposition: Bool = false) {
        NSLog("Reinitializing state configuration...")
        settlePendingCommit()
        if !preservingComposition {
            recordNagamochiComposition()
            nagamochiOriginal = nil
        }
        shared.reinitializeConfiguration(reloadInputMapping: !preservingComposition)

        if preservingComposition {
            self.currentCandidateList = nil
            NSLog("State configuration reinitialized successfully (composition preserved)")
            return
        }

        self.composingText = ComposingTextBox()
        self.currentCandidateList = nil
        self.inputMode = .normal
        self.isShiftPressedAlone = false
        self.shiftPressedAt = nil
        self.zenzaiLeftContext = ""
        self.zenzaiRightContext = ""
        self.lastSurroundingContext = nil
        self.restoreLiveConversionComposition = nil

        NSLog("State configuration reinitialized successfully")
    }

    // MARK: - 共有学習処理への転送

    // ProtocolHandlerとテストが引き続きstate.*を呼べるようにする薄い転送メソッド

    /// 現在のプロファイルの学習データを消去する
    ///
    /// - Returns: 成功時は.success、失敗時は.failedを含むレスポンス
    /// - Note: HazkeySharedResources.clearProfileLearningData()へ転送する
    func clearProfileLearningData() -> Hazkey_ResponseEnvelope {
        shared.clearProfileLearningData()
    }

    /// 学習履歴を読みと表記の組ごとに1行へまとめて、ページ単位で返す
    ///
    /// - Parameters:
    ///   - query: 検索文字列 (空の場合は全件)
    ///   - offset: ページの開始位置
    ///   - limit: 1ページの行数
    /// - Returns: ページ内の行と、検索に一致した行の総数
    /// - Throws: HazkeySharedResources.listLearningEntries(query:offset:limit:) が投げるエラー
    /// - Note: HazkeySharedResources.listLearningEntries(query:offset:limit:) へ転送する
    func listLearningEntries(
        query: String,
        offset: UInt32,
        limit: UInt32
    ) throws -> (entries: [Hazkey_Config_LearningHistoryEntry], totalCount: Int) {
        try shared.listLearningEntries(query: query, offset: offset, limit: limit)
    }

    /// 読みと表記が一致する学習エントリを、品詞ID (CID) にかかわらず全て削除する
    ///
    /// - Parameter surfaces: 削除する読みと表記の組
    /// - Returns: 実際に削除したエントリ数
    /// - Throws: HazkeySharedResources.forgetLearningSurfaces(_:) が投げるエラー
    /// - Note: HazkeySharedResources.forgetLearningSurfaces(_:) へ転送する
    func forgetLearningSurfaces(_ surfaces: [(reading: String, word: String)]) throws -> UInt32 {
        try shared.forgetLearningSurfaces(surfaces)
    }

    /// 指定した学習エントリを削除し、全接続の変換キャッシュを無効化する
    ///
    /// - Parameter keys: 削除するエントリの読み・表記・左右の品詞ID
    /// - Returns: 削除したエントリ数
    /// - Throws: HazkeySharedResources.forgetLearningEntries(_:) が投げるエラー
    /// - Note: HazkeySharedResources.forgetLearningEntries(_:) へ転送する
    func forgetLearningEntries(
        _ keys: [(reading: String, word: String, lcid: UInt32, rcid: UInt32)]
    ) throws -> UInt32 {
        try shared.forgetLearningEntries(keys)
    }

    /// アプリケーションの周辺テキストから、Zenzaiの左右の文脈を設定する
    ///
    /// カーソル位置は周辺テキストの符号点数に対する範囲へ丸める
    ///
    /// - Parameters:
    ///   - surroundingText: 周辺テキスト
    ///   - anchorIndex: 周辺テキスト内のカーソル位置 (符号点数)
    /// - Returns: 常に.successを含むレスポンス
    func setContext(surroundingText: String, anchorIndex: Int) -> Hazkey_ResponseEnvelope {
        let scalars = surroundingText.unicodeScalars
        let clamped = max(0, min(anchorIndex, scalars.count))
        if clamped != anchorIndex { hazkeyLog("[hazkey] setContext: anchor clamped \(anchorIndex)->\(clamped) for length \(scalars.count)") }
        zenzaiLeftContext = String(String(String.UnicodeScalarView(scalars.prefix(clamped))).suffix(Self.leftContextMaxCharacters))
        zenzaiRightContext = String(String(String.UnicodeScalarView(scalars.dropFirst(clamped))).prefix(Self.rightContextMaxCharacters))
        if let perfProbe = PerfProbe.shared {
            let isDuplicate = lastSurroundingContext.map {
                $0.text == surroundingText && $0.anchorIndex == anchorIndex
            } ?? false
            perfProbe.recordCount("set_context_duplicate", isDuplicate ? 1 : 0)
            lastSurroundingContext = (surroundingText, anchorIndex)
        }
        // Zenzaiモードは"makeCandidatesResult"で、この接続の"zenzaiLeftContext"からリクエストごとに計算する
        // その間に、"baseConvertRequestOptions.zenzaiMode"を読む箇所はないため、ここに保存しても使用されない
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    // MARK: - 組成テキスト

    /// 新しい組成を開始する
    ///
    /// 組成テキスト・候補リスト・Zenzaiの左文脈・直接入力モードを初期化して、この接続の変換セッション (誤字の訂正用の補助セッションを含む) のキャッシュを破棄する
    ///
    /// - Returns: 常に.successを含むレスポンス
    func createComposingTextInstanse() -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        recordNagamochiComposition()
        nagamochiOriginal = nil
        composingText = ComposingTextBox()
        currentCandidateList = nil
        zenzaiLeftContext = ""
        zenzaiRightContext = ""
        lastSurroundingContext = nil
        inputMode = .normal
        isShiftPressedAlone = false
        shiftPressedAt = nil
        restoreLiveConversionComposition = nil
        // 新しい組成の開始時にこの接続の変換セッションを破棄して、同じ入力でも前の組成のラティスを再利用して新たに学習した候補が隠れないようにする
        // 1つの組成内での逐次変換ではセッションを引き続き再利用する
        _ = withConversionSession { converter.stopComposition() }
        resetAuxiliarySessions()
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// 誤字の訂正と英字の名前の変換に使用する補助セッションの組成状態を破棄する
    private func resetAuxiliarySessions() {
        romanNameScores = [:]
        lastRequestUsedNameSession = false
        let singleSessionIDs = [typoBaselineSessionID, nameConversionSessionID, nameScoringSessionID]
        for id in typoCorrectionSessionIDs + singleSessionIDs.compactMap({ $0 }) {
            do { try converter.withSession(id) { converter.stopComposition() } }
            catch { hazkeyLog("[hazkey] Failed to reset auxiliary session \(id): \(error)") }
        }
    }

    /// 1文字を組成テキストのカーソル位置へ挿入する
    ///
    /// 直接入力モードでは文字をそのまま (全角の直接入力では全角にして) 挿入して、通常モードではキーマップと入力テーブルでローマ字かな変換する
    ///
    /// かなの状態で[Shift]キーを単独で押下して直接入力の開始文字 (設定の大文字等) を入力すると、半角の直接入力モードに入る
    ///
    /// テンキーからの入力 ([bypassKeymap]が[true]) では、キーマップを参照せずに文字をそのまま入力テーブルへ渡す
    ///
    /// - Parameters:
    ///   - inputString: 入力された文字 (先頭の1文字だけを使用する)
    ///   - bypassKeymap: キーマップ (全角数字・和字記号・JISかな等) を適用しない場合は[true]
    ///   - jisKanaKey: 届いた文字だけでは決まらないキーの種類 (対応が無い組み合わせはキーマップに従う)
    /// - Returns: 成功時は[.success]、文字列が空の場合や入力・組成の保持上限に抵触する場合は[.failed]を含むレスポンス
    /// - Note: 直接入力モードでは[bypassKeymap]に依らず直接入力として挿入する (直接入力モードを優先する)
    ///
    ///   キーマップを適用しない場合も入力テーブルの要素 ([.mapped]) として挿入するため、未確定の「n」の直後の数字で「ん」が確定する
    ///
    ///   [.direct]で挿入すると、誤字訂正と記号変換が組成全体で無効になり、入力テーブルの規則も適用されないため使用しない
    func inputChar(
        inputString: String, bypassKeymap: Bool = false,
        jisKanaKey: Hazkey_Commands_InputChar.JisKanaKey = .unspecified
    ) -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        nagamochiOriginal = nil
        restoreLiveConversionComposition = nil
        guard composingText.value.convertTarget.count < Self.maxComposingCharacters else {
            return Self.composingLimitFailure()
        }
        guard let inputChar = inputString.first else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "failed to get first unicode character"
            }
        }
        guard inputChar.utf8.count <= Self.maxInputCharacterUTF8Bytes else {
            return Self.composingLimitFailure()
        }
        // 開始文字で入るのはかなの状態からのみで、全角の直接入力は半角へ戻さない
        let entersDirectInput =
            !isSubInputMode && isShiftPressedAlone
            && serverConfig.getSubModeEntryPointChars().contains(inputChar)
        let nextInputMode = entersDirectInput ? .direct : inputMode
        var nextComposingText = composingText.value
        if nextInputMode != .normal {
            let character =
                nextInputMode == .fullwidthDirect
                ? Self.fullwidthDirectCharacter(inputChar) : inputChar
            // 直接入力の文字には入力テーブルの規則が適用されないため、直前の未確定の[n]は区切りで[ん]に確定する
            // [n]のみの場合は、小文字で始まる英単語 (nVidia等) の入力のために残す
            let precedingText = nextComposingText.convertTargetBeforeCursor
            if precedingText.count > 1, precedingText.hasSuffix("n") {
                var resolvedText = nextComposingText
                resolvedText.insertAtCursorPosition([
                    ComposingText.InputElement(
                        piece: .compositionSeparator,
                        inputStyle: .mapped(id: .tableName(currentTableName)))
                ])
                if resolvedText.convertTargetBeforeCursor == String(precedingText.dropLast()) + "ん" {
                    nextComposingText = resolvedText
                }
            }
            nextComposingText.insertAtCursorPosition(String(character), inputStyle: .direct)
        } else {
            let piece: InputPiece
            if bypassKeymap {
                piece = .character(inputChar)
            } else if let kana = shared.jisKanaKeys[jisKanaKey]?[inputChar] {
                piece = .key(intention: kana, input: inputChar, modifiers: [])
            } else if let (intentionChar, overrideInputChar) = keymap[inputChar] {
                piece = .key(
                    intention: intentionChar, input: overrideInputChar ?? inputChar, modifiers: [])
            } else {
                piece = .character(inputChar)
            }

            nextComposingText.insertAtCursorPosition([
                ComposingText.InputElement(
                    piece: piece,
                    inputStyle: .mapped(id: .tableName(currentTableName)))
            ])
        }
        // コピー上の挿入結果を検査し、拒否時は組成・候補・入力モードを変更しない
        guard nextComposingText.input.count <= Self.maxComposingInputElements else {
            return Self.composingInputLimitFailure()
        }
        guard !Self.exceedsComposingLimit(nextComposingText) else {
            return Self.composingLimitFailure()
        }
        composingText.value = nextComposingText
        releaseStalePin(for: nextComposingText)
        inputMode = nextInputMode
        isShiftPressedAlone = false
        shiftPressedAt = nil
        return Hazkey_ResponseEnvelope.with { $0.status = .success }
    }

    /// 全角の直接入力で挿入する文字を返す
    ///
    /// ASCIIの英数字・記号と空白、[¥]を全角にして、それ以外の文字 (かな等) はそのまま返す
    private static func fullwidthDirectCharacter(_ character: Character) -> Character {
        switch character {
        case " ": return "　"
        // 全角記号のキーマップと同じ波ダッシュにする
        case "~": return "〜"
        case "¥": return "￥"
        default:
            guard let ascii = character.asciiValue, (0x21...0x7E).contains(ascii),
                let scalar = Unicode.Scalar(UInt32(ascii) + 0xFEE0)
            else { return character }
            return Character(scalar)
        }
    }

    /// 修飾キーのイベントを処理して、[Shift]キーの単独タップで直接入力モードを切り替える
    ///
    /// かなの状態では半角の直接入力へ、半角・全角の直接入力ではかなへ切り替える
    ///
    /// [Shift]キーを押して500[ms]未満で離した場合だけ切り替え、長押しや他のキーとの同時押下 (CANCEL) では切り替えない
    ///
    /// - Parameters:
    ///   - modifier: 修飾キーの種類 (現在は[Shift]キーのみ)
    ///   - event: 押下・解放・取消のいずれか
    /// - Returns: 成功時は.success、未知の修飾キーやイベントの場合は.failedを含むレスポンス
    func processModifierEvent(
        modifier: Hazkey_Commands_ModifierEvent.ModifierType,
        event: Hazkey_Commands_ModifierEvent.EventType
    ) -> Hazkey_ResponseEnvelope {
        switch modifier {
        case .shift:
            switch event {
            case .press:
                isShiftPressedAlone = true
                shiftPressedAt = ContinuousClock.now
            case .release:
                if isShiftPressedAlone {
                    if shiftPressedAt.map({ ContinuousClock.now - $0 < Self.shiftTapMaxDuration }) ?? true {
                        settlePendingCommit()
                        inputMode = inputMode == .normal ? .direct : .normal
                    }
                    isShiftPressedAlone = false
                    shiftPressedAt = nil
                }
            case .cancel:
                // [Shift]が別のキー (修飾キーまたは文字キー) と組み合わされた状態で離された場合
                // サブ入力 (直接入力) モードは切り替えない
                isShiftPressedAlone = false
                shiftPressedAt = nil
            case .unspecified, .UNRECOGNIZED(_):
                NSLog("Unexpected event type")
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Unexpected event type"
                }
            }
        case .unspecified, .UNRECOGNIZED(_):
            NSLog("Unexpected modifier type")
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Unexpected modifier type"
            }
        }
        return Hazkey_ResponseEnvelope.with { $0.status = .success }
    }

    /// 全角の直接入力モードを切り替える
    ///
    /// 全角の直接入力ではかなへ、かなと半角の直接入力では全角の直接入力へ切り替える (組成と候補は変えない)
    ///
    /// - Returns: 切り替え後の入力モードを含むレスポンス
    func toggleFullwidthDirect() -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        inputMode = inputMode == .fullwidthDirect ? .normal : .fullwidthDirect
        isShiftPressedAlone = false
        shiftPressedAt = nil
        return getCurrentInputMode()
    }

    /// 現在の入力モードを返す
    ///
    /// - Returns: 現在の入力モードを含むレスポンス
    func getCurrentInputMode() -> Hazkey_ResponseEnvelope {
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.currentInputModeInfo = Hazkey_Commands_CurrentInputModeInfo.with {
                $0.inputMode = inputMode
            }
        }
    }

    /// 保留中の学習データを永続化する
    ///
    /// - Returns: 成功時は.success、保存に失敗した場合は.failedを含むレスポンス
    /// - Note: HazkeySharedResources.saveLearningData()へ転送する
    func saveLearningData() -> Hazkey_ResponseEnvelope {
        shared.saveLearningData()
    }

    /// Zenzaiモデルを読み込み直して、ウォームアップを行う
    ///
    /// - Returns: 成功時は.success、モデルを読み込めなかった場合は.failedを含むレスポンス
    /// - Note: HazkeySharedResources.reloadZenzaiModel()へ転送する
    func reloadZenzaiModel() -> Hazkey_ResponseEnvelope {
        shared.reloadZenzaiModel()
    }

    /// カーソルの左の1文字を削除する ([BackSpace]キー)
    ///
    /// コピー上で削除し、保持上限に抵触しない場合だけ組成へ反映する
    ///
    /// - Returns: 成功時は[.success]、上限を超えた項目が縮小しない場合は[.failed]を含むレスポンス
    func deleteLeft() -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        var next = composingText.value
        next.deleteBackwardFromCursorPosition(count: 1)
        if let failure = Self.composingEditLimitFailure(from: composingText.value, to: next) { return failure }
        composingText.value = next
        nagamochiOriginal = nil
        endNagamochiCompositionIfEmpty()
        releaseStalePin(for: next)
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// カーソルの右の1文字を削除する ([Delete]キー)
    ///
    /// コピー上で削除し、保持上限に抵触しない場合だけ組成へ反映する
    ///
    /// - Returns: 成功時は[.success]、上限を超えた項目が縮小しない場合は[.failed]を含むレスポンス
    func deleteRight() -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        var next = composingText.value
        next.deleteForwardFromCursorPosition(count: 1)
        if let failure = Self.composingEditLimitFailure(from: composingText.value, to: next) { return failure }
        composingText.value = next
        nagamochiOriginal = nil
        endNagamochiCompositionIfEmpty()
        releaseStalePin(for: next)
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// 候補を確定して、候補が対応する読みを組成テキストから取り除く
    ///
    /// 変換エンジンの候補は学習データを更新する (ユーザ辞書由来の候補を除く)
    ///
    /// 相対日付・かな数字・絵文字等の注入候補は学習しない
    ///
    /// - Parameter candidateIndex: 候補リスト内の確定する候補の位置
    /// - Returns: 成功時は[.success]、候補が見つからない場合や古い場合、部分確定が保持上限に抵触する場合は[.failed]を含むレスポンス
    func completePrefix(candidateIndex: Int) -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        switch applyCandidatePrefix(candidateIndex: candidateIndex, deferFullCommitLearning: false) {
        case .failed(let errorResponse):
            return errorResponse
        case .applied:
            endNagamochiCompositionIfEmpty()
            return Hazkey_ResponseEnvelope.with {
                $0.status = .success
            }
        }
    }

    /// クライアントが確定した組成を、確定の種類に応じてサーバへ反映する
    ///
    /// 全確定の場合は確定取消に備えてスナップショットを保持し、学習とセッションの終了を確定取消の期限まで遅延する
    ///
    /// 部分確定・全確定とも、確定した文字列が候補の表記とUTF-8バイト列で一致する場合だけ反映する
    ///
    /// 不正な要求は既存の保留中確定を解決する前 (副作用の前) に拒否する
    ///
    /// - Parameters:
    ///   - kind: 確定の種類
    ///   - candidateIndex: 確定する候補の位置 (候補を使わない種類では無視する)
    ///   - committedText: クライアントが確定した文字列
    /// - Returns: 成功時は[.success]、要求が不正な場合は[.failed]を含むレスポンス
    /// - Note: 直前の保留中確定は、この要求を受け付けた時点で解決する
    func commitComposition(
        kind: Hazkey_Commands_CommitKind,
        candidateIndex: Int,
        committedText: String
    ) -> Hazkey_ResponseEnvelope {
        // 不正要求は副作用 (旧pendingCommitの解決を含む) を起こす前に拒否する
        guard !committedText.isEmpty else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Committed text must not be empty."
            }
        }
        switch kind {
        case .unspecified, .UNRECOGNIZED:
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Unsupported commit kind."
            }
        case .commitRaw:
            guard !composingText.value.isEmpty else {
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "No active composing text to commit."
                }
            }
        case .commitLive where candidateIndex < 0:
            guard !composingText.value.isEmpty else {
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "No active composing text to commit."
                }
            }
        case .commitCandidate, .commitLive:
            if let failure = staleCandidateFailure() { return failure }
            guard let list = currentCandidateList, list.indices.contains(candidateIndex) else {
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Candidate index \(candidateIndex) not found."
                }
            }
            let entry = list[candidateIndex]
            guard entry.surfaceText.utf8.elementsEqual(committedText.utf8) else {
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Committed text does not match candidate."
                }
            }
            if kind == .commitLive {
                let liveComposingCount: ComposingCount
                switch entry {
                case .fromConverter(let candidate):
                    liveComposingCount = candidate.composingCount
                case .fromUserDict(_, let composingCount), .fromNameConversion(_, let composingCount, _):
                    liveComposingCount = composingCount
                default:
                    return Hazkey_ResponseEnvelope.with {
                        $0.status = .failed
                        $0.errorMessage = "Live commit candidate must be a converter or user dictionary candidate."
                    }
                }
                var preview = composingText.value
                preview.prefixComplete(composingCount: liveComposingCount)
                guard preview.isEmpty else {
                    return Hazkey_ResponseEnvelope.with {
                        $0.status = .failed
                        $0.errorMessage = "Live commit candidate does not consume entire composition."
                    }
                }
            }
        }

        settlePendingCommit()

        let preCommitComposing = composingText.value
        let preCommitPinnedNames = composingText.pinnedNames
        let preCommitInputMode = inputMode
        let preCommitLeftContext = zenzaiLeftContext
        let preCommitRightContext = zenzaiRightContext

        let isFullCommit: Bool
        let learningAction: PendingLearningAction?
        var pendingNagamochi: NagamochiComposition?

        switch kind {
        case .commitCandidate:
            switch applyCandidatePrefix(
                candidateIndex: candidateIndex, deferFullCommitLearning: true, isExplicitSelection: true)
            {
            case .failed(let errorResponse):
                return errorResponse
            case .applied(let full, let action, let composition):
                isFullCommit = full
                learningAction = action
                pendingNagamochi = composition
            }
        case .commitLive where candidateIndex >= 0:
            switch applyCandidatePrefix(candidateIndex: candidateIndex, deferFullCommitLearning: true) {
            case .failed(let errorResponse):
                return errorResponse
            case .applied(let full, let action, let composition):
                isFullCommit = full
                learningAction = action
                pendingNagamochi = composition
            }
        case .commitRaw, .commitLive:
            pendingNagamochi = nagamochiCompositionAppending(
                preCommitPinnedNames.isEmpty
                    ? .init(reading: preCommitComposing.convertTarget, surface: committedText) : nil,
                explicitSelection: false,
                leftContext: candidateLeftContextSnapshot ?? zenzaiLeftContextForModel)
            composingText = ComposingTextBox()
            resetAuxiliarySessions()
            currentCandidateList = nil
            isFullCommit = true
            learningAction = nil
        case .unspecified, .UNRECOGNIZED:
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Unsupported commit kind."
            }
        }

        if isFullCommit {
            cancelReadingReservation()
            composingText = ComposingTextBox()
            currentCandidateList = nil
            inputMode = .normal
            isShiftPressedAlone = false
            shiftPressedAt = nil
            zenzaiLeftContext = ""
            zenzaiRightContext = ""
            lastSurroundingContext = nil
            restoreLiveConversionComposition = nil
            resetAuxiliarySessions()
            pendingCommit = PendingCommitSnapshot(
                commitKind: kind,
                committedText: committedText,
                composingText: preCommitComposing,
                inputMode: preCommitInputMode,
                zenzaiLeftContext: preCommitLeftContext,
                zenzaiRightContext: preCommitRightContext,
                learningAction: learningAction,
                nagamochiComposition: pendingNagamochi,
                pinnedNames: preCommitPinnedNames)
        }

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.commitCompositionResult = Hazkey_Commands_CommitCompositionResult.with {
                $0.isFullCommit = isFullCommit
                $0.committedText = committedText
            }
        }
    }

    /// 直前の全確定を取り消し、確定前の組成・入力モード・文脈を復元する
    ///
    /// 保留中の学習は実行せず破棄する
    ///
    /// - Parameters:
    ///   - expectedCommittedText: 取り消す確定の文字列 (保留中の確定とUTF-8バイト列で一致する場合だけ取り消す)
    ///   - restoreLiveConversion: 復帰後にライブ変換の表示を戻すかどうか
    /// - Returns: 成功時は[.success]、取り消せる保留中確定が無い場合は[.failed]を含むレスポンス
    /// - Note: 文字列が正準等価でもバイト列が異なる場合は取り消さない
    func undoLastCommit(
        expectedCommittedText: String,
        restoreLiveConversion: Bool
    ) -> Hazkey_ResponseEnvelope {
        guard let snap = pendingCommit,
            !expectedCommittedText.isEmpty,
            snap.committedText.utf8.elementsEqual(expectedCommittedText.utf8)
        else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "No matching pending commit to undo."
            }
        }
        pendingCommit = nil
        composingText = ComposingTextBox()
        composingText.value = snap.composingText
        composingText.pinnedNames = snap.pinnedNames
        currentCandidateList = nil
        inputMode = snap.inputMode
        isShiftPressedAlone = false
        shiftPressedAt = nil
        zenzaiLeftContext = snap.zenzaiLeftContext
        zenzaiRightContext = snap.zenzaiRightContext
        lastSurroundingContext = nil
        restoreLiveConversionComposition =
            restoreLiveConversion ? snap.composingText.convertTarget : nil
        resetAuxiliarySessions()

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.undoLastCommitResult = Hazkey_Commands_UndoLastCommitResult.with {
                $0.hiraganaWithCursor = Self.makeTextWithCursor(from: composingText.value)
                $0.restoredInputMode = inputMode
                $0.originalCommitKind = snap.commitKind
                $0.committedText = snap.committedText
                $0.deleteCodePoints = Int32(snap.committedText.unicodeScalars.count)
            }
        }
    }

    /// 保留中の全確定を解決し、遅延していた学習とセッション終了を適用する
    ///
    /// 次の入力や確定の前に呼び、確定取消できない状態にしてから処理を進める
    ///
    /// - Parameter recordsNagamochi: falseの場合は、訂正履歴への記録を省いて列への追加のみを行う
    /// - Note: 保留中の確定が無い場合は、組成が終わって残った列の記録のみを行う (冪等)
    func settlePendingCommit(recordsNagamochi: Bool = true) {
        guard let snap = pendingCommit else {
            if recordsNagamochi { endNagamochiCompositionIfEmpty() }
            return
        }
        // 保留中の確定の後処理の区間のみ[commit_settle_ms]へ積む
        let perfProbe = PerfProbe.shared
        let settleStartedAt = perfProbe?.now()
        defer {
            if let perfProbe, let settleStartedAt {
                perfProbe.addStage(
                    "commit_settle_ms", milliseconds: perfProbe.elapsedMilliseconds(since: settleStartedAt))
            }
        }
        pendingCommit = nil
        if let action = snap.learningAction {
            _ = withConversionSession {
                if !action.isTypoCorrection {
                    // 確定データの適用をaux_の枠へ積む
                    PerfProbe.akkcCall(.aux) {
                        converter.setCompletedData(action.candidate)
                    }
                }
                if action.learns {
                    // 学習の更新をaux_の枠へ積む
                    PerfProbe.akkcCall(.aux) {
                        converter.updateLearningData(action.candidate)
                    }
                }
                converter.stopComposition()
            }
            if action.learns {
                learningDataNeedsCommit = true
                recordProtectedLearnedWord(
                    action.candidate, leftContext: action.leftContextForProtectedWord)
            }
        } else {
            _ = withConversionSession { converter.stopComposition() }
        }
        if let composition = snap.nagamochiComposition {
            nagamochiComposition = composition
        }
        if recordsNagamochi { endNagamochiCompositionIfEmpty() }
    }

    /// 保留中の全確定を学習せず破棄し、変換セッションだけを終了する
    ///
    /// 学習履歴の削除など、保留中の学習を反映してはならない場合に呼ぶ
    ///
    /// - Note: 保留中の確定が無い場合は何もしない (冪等)
    func discardPendingCommit() {
        guard pendingCommit != nil else { return }
        pendingCommit = nil
        _ = withConversionSession { converter.stopComposition() }
    }

    // MARK: - Nagamochiの訂正履歴

    /// 組成全体を占める表示中の候補を、訂正前の候補として覚える
    ///
    /// ライブ変換の候補があれば優先する
    private func rememberNagamochiOriginal() {
        guard nagamochiOriginal == nil, nagamochiComposition == nil, let list = currentCandidateList,
            staleCandidateFailure() == nil
        else { return }
        let live = currentLiveCandidateIndex.flatMap { list.indices.contains($0) ? list[$0] : nil }
        for entry in (live.map { [$0] } ?? []) + list {
            guard case .fromConverter(let candidate) = entry else { continue }
            var remaining = composingText.value
            remaining.prefixComplete(composingCount: candidate.composingCount)
            guard remaining.isEmpty else { continue }
            nagamochiOriginal = .init(
                reading: composingText.value.convertTarget, surface: candidate.text,
                terms: Set(ZenzaiCheckpointTerm.fromConfirmedCandidate(candidate, includeWords: true)))
            return
        }
    }

    /// 日付や暦等の特殊変換が作る表記かどうか
    ///
    /// 変換エンジンの候補は作った元を持たないため、候補を作った時と同じ入力で特殊変換を呼んで照合する
    private func isSpecialConversionSurface(_ surface: String) -> Bool {
        guard let (input, options) = nagamochiCandidateRequest else { return false }
        return options.specialCandidateProviders.contains {
            $0.provideCandidates(converter: converter, inputData: input, options: options)
                .contains { $0.text == surface }
        }
    }

    /// 確定した候補から訂正履歴へ記録する部分を作る (組成から候補の読みを取り除いた後に呼ぶ)
    ///
    /// - Parameters:
    ///   - entry: 確定した候補
    ///   - input: 確定前の組成の読み
    ///   - isExplicitSelection: 利用者が候補を選んだ確定かどうか
    ///   - isPinned: 候補を固定した状態の確定かどうか (固定した表記が先頭になるため、訂正にしない)
    /// - Returns: 学習データを持たない候補や、ユーザ辞書・特殊変換の候補はnil
    private func nagamochiPart(
        for entry: DisplayedCandidate, input: String, isExplicitSelection: Bool, isPinned: Bool
    ) -> NagamochiComposition.Part? {
        let remaining = composingText.value.convertTarget
        let reading = input.hasSuffix(remaining) ? String(input.dropLast(remaining.count)) : nil
        func usesUserDictionary(_ candidate: Candidate) -> Bool {
            candidate.data.contains { $0.metadata.contains(.isFromUserDictionary) }
        }
        switch entry {
        case .fromTypoCorrection(let candidate, _, _, let containsName):
            // 訂正前の読みは検索に使用しないため、前後の部分と連結しない
            return containsName || usesUserDictionary(candidate) ? nil : .init(reading: nil, surface: candidate.text)
        case .fromConverter(let candidate):
            guard candidate.isLearningTarget, !usesUserDictionary(candidate),
                !isSpecialConversionSurface(candidate.text)
            else { return nil }
            var part = NagamochiComposition.Part(
                reading: reading, surface: candidate.text,
                terms: ZenzaiCheckpointTerm.fromConfirmedCandidate(candidate, includeWords: true))
            let candidateReading = candidate.data.map(\.ruby).joined()
            guard isExplicitSelection, !isPinned, NagamochiComposition.canRecord(candidateReading) else {
                return part
            }
            let top = nagamochiTopCandidates[candidateReading]
            // 部分確定をせずに全体を確定した場合は、変換を始めた時点の候補と比較する
            let changesWhole =
                remaining.isEmpty && nagamochiComposition == nil
                && nagamochiOriginal.map { $0.reading == input && $0.surface != candidate.text } == true
            guard changesWhole || top.map({ $0.text != candidate.text }) == true else { return part }
            part.correctionReading = candidateReading
            let unchanged =
                changesWhole
                ? nagamochiOriginal?.terms ?? []
                : Set(top.map { ZenzaiCheckpointTerm.fromConfirmedCandidate($0, includeWords: true) } ?? [])
            part.terms.removeAll(where: unchanged.contains)
            return part
        case .fromUserDict, .fromDateProvider, .fromKanaNumberProvider, .fromEmoji, .fromPostalCode, .fromSymbol,
            .fromNameConversion:
            return nil
        }
    }

    /// 確定した部分を加えた列を返す
    ///
    /// - Parameters:
    ///   - part: 確定した部分 (記録しない確定はnil)
    ///   - explicitSelection: 利用者が候補を選んだ確定かどうか
    ///   - leftContext: 列を新しく作る場合の左文脈
    /// - Returns: 訂正履歴を記録しない設定の場合はnil
    /// - Note: 直接入力モードの確定は記録しない
    private func nagamochiCompositionAppending(
        _ part: NagamochiComposition.Part?, explicitSelection: Bool, leftContext: String
    ) -> NagamochiComposition? {
        guard let (destination, snapshot) = shared.nagamochiDestination() else { return nil }
        var composition: NagamochiComposition
        if let current = nagamochiComposition, current.destination == destination {
            composition = current
        } else {
            var options = baseConvertRequestOptions
            options.zenzaiMode = serverConfig.genZenzaiMode(
                snapshot: snapshot, leftContext: leftContext, rightContext: zenzaiRightContext)
            composition = .init(destination: destination, options: options, original: nagamochiOriginal)
        }
        composition.append(isSubInputMode ? nil : part, explicitSelection: explicitSelection)
        return composition
    }

    /// 確定した部分の列をまとめて記録して、列を空にする
    func recordNagamochiComposition() {
        guard let composition = nagamochiComposition else { return }
        nagamochiComposition = nil
        shared.recordNagamochiComposition(composition)
    }

    /// 組成が終わっていた場合は、確定した部分の列を記録して、先読みの予約を取り消す
    private func endNagamochiCompositionIfEmpty() {
        guard composingText.value.isEmpty else { return }
        recordNagamochiComposition()
        cancelReadingReservation()
    }

    /// 終わった組成のNagamochiの先読みの予約を取り消す (確定取消に備えて変換セッションは残す)
    private func cancelReadingReservation() {
        _ = withConversionSession { converter.cancelReadingReservation() }
    }

    /// 確定した部分の列と訂正前の候補を、記録せずに捨てる
    func discardNagamochiComposition() {
        nagamochiComposition = nil
        nagamochiOriginal = nil
    }

    /// 候補を組成へ適用した結果
    private enum ApplyCandidateOutcome {
        /// 候補を適用した (全確定による確定取消の待機状態を含む)
        ///
        /// 訂正履歴の列は、全確定の学習を遅延する場合のみ返す (それ以外は接続の列へ加え済み)
        case applied(
            isFullCommit: Bool, learningAction: PendingLearningAction?,
            nagamochiComposition: NagamochiComposition?)
        /// 候補を適用できなかった (失敗レスポンスを返す)
        case failed(Hazkey_ResponseEnvelope)
    }

    /// 候補リストの指定位置を組成へ適用する共通処理
    ///
    /// completePrefixとcommitCompositionが共有する
    ///
    /// - Parameters:
    ///   - candidateIndex: 候補リスト内の適用する候補の位置
    ///   - deferFullCommitLearning: 全確定の学習を確定取消の期限まで遅延するかどうか
    ///   - isExplicitSelection: 利用者が候補を選んだ確定かどうか (Nagamochiの訂正の判定に使用する)
    /// - Returns: 適用結果 (成功時は全確定かどうかと、遅延する学習アクション)
    private func applyCandidatePrefix(
        candidateIndex: Int,
        deferFullCommitLearning: Bool,
        isExplicitSelection: Bool = false
    ) -> ApplyCandidateOutcome {
        if let failure = staleCandidateFailure() { return .failed(failure) }
        // 部分確定では固定が解除されるため、先に取っておく
        let isPinned = !pinnedText.isEmpty
        let containsPinnedName = !composingText.pinnedNames.isEmpty
        let input = composingText.value.convertTarget
        // 範囲を先に確認する
        // Swiftの配列添字は範囲外でトラップするため、不正なクライアント添字でサーバをクラッシュさせない
        guard let list = currentCandidateList, list.indices.contains(candidateIndex) else {
            return .failed(
                Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Candidate index \(candidateIndex) not found."
                })
        }
        let entry = list[candidateIndex]
        var learningAction: PendingLearningAction? = nil
        switch entry {
        case .fromConverter(let completedCandidate):
            // 組成の部分確定が保持上限に抵触する場合は、セッションの確定状態や学習を変更する前に拒否する
            if let failure = completeComposingPrefix(completedCandidate.composingCount) {
                return .failed(failure)
            }
            let learnsFromCandidate = !containsPinnedName && !completedCandidate.data.contains {
                $0.metadata.contains(.isFromUserDictionary)
            }
            let leftContext = candidateLeftContextSnapshot ?? zenzaiLeftContextForModel
            if deferFullCommitLearning && composingText.value.isEmpty {
                learningAction = PendingLearningAction(
                    candidate: completedCandidate,
                    learns: learnsFromCandidate,
                    leftContextForProtectedWord: leftContext,
                    isTypoCorrection: false)
            } else {
                _ = withConversionSession {
                    // 確定データの適用と学習の更新をaux_の枠へ積む
                    PerfProbe.akkcCall(.aux) {
                        converter.setCompletedData(completedCandidate)
                    }
                    if learnsFromCandidate {
                        PerfProbe.akkcCall(.aux) {
                            converter.updateLearningData(completedCandidate)
                        }
                    }
                }
                // 学習メモリはサーバ全体で共有するため、学習データを更新しなかった確定でdirtyフラグを消してはならない
                // 他の接続にある永続化待ちデータが失われる
                if learnsFromCandidate {
                    learningDataNeedsCommit = true
                    recordProtectedLearnedWord(completedCandidate, leftContext: leftContext)
                }
            }
        case .fromTypoCorrection(let correctedCandidate, _, let originalPrefixCount, let containsName):
            // 元の入力の先頭だけを消費し、訂正対象でない接尾辞は組成に残して変換可能なまま保つ
            if originalPrefixCount < composingText.value.convertTarget.count {
                if let failure = completeComposingPrefix(.surfaceCount(originalPrefixCount)) {
                    return .failed(failure)
                }
            } else {
                composingText = ComposingTextBox()
            }
            let learnsFromCandidate = !containsName && !correctedCandidate.data.contains {
                $0.metadata.contains(.isFromUserDictionary)
            }
            let leftContext = candidateLeftContextSnapshot ?? zenzaiLeftContextForModel
            if deferFullCommitLearning && composingText.value.isEmpty {
                learningAction = PendingLearningAction(
                    candidate: correctedCandidate,
                    learns: learnsFromCandidate,
                    leftContextForProtectedWord: leftContext,
                    isTypoCorrection: true)
            } else {
                // 訂正候補は主変換の組成と対応しないため、setCompletedDataは呼ばず学習だけを更新する
                // 主変換の未確定のラティスは使わないため、組成を停止して次回の再変換に備える
                _ = withConversionSession {
                    if learnsFromCandidate {
                        // 訂正候補の学習の更新をaux_の枠へ積む
                        PerfProbe.akkcCall(.aux) {
                            converter.updateLearningData(correctedCandidate)
                        }
                    }
                    converter.stopComposition()
                }
                if learnsFromCandidate {
                    learningDataNeedsCommit = true
                    recordProtectedLearnedWord(correctedCandidate, leftContext: leftContext)
                }
            }
        case .fromUserDict(_, let composingCount):
            // 完全一致の語はカーソルまでの読みだけを消費し、右側の読みを保持する
            // 変換エンジンの確定 / 学習APIには触れず、共有dirtyフラグも変更しない
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
        case .fromDateProvider(_, let composingCount):
            // 日付候補はカーソルまでの相対日付トリガーの読みだけを消費し、右側の読みを保持する
            // 変換エンジンの確定 / 学習APIには触れず、共有dirtyフラグも変更しない
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
        case .fromKanaNumberProvider(_, let composingCount):
            // かな数字候補はカーソルまでの数詞の読みだけを消費し、右側の読みを保持する
            // 変換エンジンの確定 / 学習APIには触れず、共有dirtyフラグも変更しない
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
        case .fromEmoji(_, let composingCount):
            // 絵文字直接変換候補はカーソルまでの読みだけを消費し、右側の読みを保持する
            // 変換エンジンの確定 / 学習APIには触れないため、共有dirtyフラグは変更しない (他の接続に永続化待ちの学習がある可能性がある)
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
        case .fromPostalCode(_, let composingCount):
            // 郵便番号の住所候補はカーソルまでの郵便番号の読みだけを消費し、右側の読みを保持する
            // 変換エンジンの確定 / 学習APIには触れず、共有dirtyフラグも変更しない
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
        case .fromSymbol(_, let composingCount):
            // 補助記号辞書の記号候補はカーソルまでの読みだけを消費し、右側の読みを保持する
            // 変換エンジンの確定 / 学習APIには触れず、共有dirtyフラグも変更しない
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
        case .fromNameConversion(_, let composingCount, _):
            if let failure = completeComposingPrefix(composingCount) { return .failed(failure) }
            // 確定した範囲を変換エンジンへ伝えないため、主セッションに残る変換の経過を捨てて最初からやり直す
            // 全確定では、確定取消で固定も戻せるように残す (後始末はsettlePendingCommitで行う)
            if !composingText.value.isEmpty {
                _ = withConversionSession { converter.stopComposition() }
            }
        }
        let isFullCommit = composingText.value.isEmpty
        var composition = nagamochiCompositionAppending(
            containsPinnedName
                ? nil
                : nagamochiPart(for: entry, input: input, isExplicitSelection: isExplicitSelection, isPinned: isPinned),
            explicitSelection: isExplicitSelection,
            leftContext: candidateLeftContextSnapshot ?? zenzaiLeftContextForModel)
        if !(deferFullCommitLearning && isFullCommit), let added = composition {
            nagamochiComposition = added
            composition = nil
        }
        resetAuxiliarySessions()
        currentCandidateList = nil
        return .applied(
            isFullCommit: isFullCommit, learningAction: learningAction, nagamochiComposition: composition)
    }

    /// 読みやカーソルや入力列が変わった候補を確定・受入・学習削除に使わない
    private func staleCandidateFailure() -> Hazkey_ResponseEnvelope? {
        guard currentCandidateList != nil, candidateCompositionSnapshot != composingText.value else { return nil }
        return Hazkey_ResponseEnvelope.with {
            $0.status = .failed
            $0.errorMessage = "Candidates are stale; request candidates again after editing or moving the cursor."
        }
    }

    /// 組成テキストの先頭をコピー上で確定し、保持上限を検査して反映する
    ///
    /// 変換エンジンのフォークの[prefixComplete]が範囲外のカーソルを残した場合は、読みの末尾へ戻す
    ///
    /// - Parameter count: 確定して取り除く先頭部分の長さと、その長さの単位
    /// - Returns: 保持上限に抵触する場合は失敗応答、反映できた場合はnil
    /// - Note: 拒否時は元の組成テキストを変更しない
    private func completeComposingPrefix(_ count: ComposingCount) -> Hazkey_ResponseEnvelope? {
        var text = composingText.value
        text.prefixComplete(composingCount: count)
        if let failure = Self.composingEditLimitFailure(from: composingText.value, to: text) { return failure }
        if text.convertTargetCursorPosition < 0 || text.convertTargetCursorPosition > text.convertTarget.count {
            text = ComposingText(
                convertTargetCursorPosition: text.convertTarget.count, input: text.input,
                convertTarget: text.convertTarget)
        }
        composingText.value = text
        // 部分確定では、残りの読みが偶然同じ読みで始まっても固定を引き継がない
        // 全確定では、確定取消で固定も戻せるように残す
        if !text.isEmpty {
            _ = withConversionSession { converter.clearAcceptedPrefix() }
        }
        return nil
    }

    /// 候補を先頭の表記として固定する (上流ad714fe / #357を拡張)
    ///
    /// completePrefixと異なり確定はせず、候補の方が長い場合は残りの読みを組成テキストに追加し、固定した表記を以降のZenzai変換の先頭の制約とする
    ///
    /// まだ確定していないため、学習データは更新しない
    ///
    /// 固定済みの場合は、固定の段を重ねて範囲を後ろへ延ばす
    ///
    /// ライブ変換の候補を固定する時に末尾が確定前の[n]の場合は、[ん]に確定して変換し直した結果を固定する
    ///
    /// 英字の名前を含む候補は、固定する範囲の名前を英字の直接入力に置き換えて固定する
    ///
    /// - Parameter candidateIndex: 候補リスト内の固定する候補の位置
    /// - Returns: 成功時は[.success]、候補が見つからない場合や固定できない場合、組成の保持上限に抵触する場合は[.failed]を含むレスポンス
    /// - Note: 固定のホットキーは設定で変更できる (既定は[F5]キー)
    func acceptPrediction(candidateIndex: Int) -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        if let failure = staleCandidateFailure() { return failure }
        // 範囲を先に確認する
        // Swiftの配列添字 (およびそのoptional chaining) は範囲外でnilを返さずトラップするため、不正なクライアント添字でサーバをクラッシュさせない
        guard let list = currentCandidateList, list.indices.contains(candidateIndex) else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Candidate index \(candidateIndex) not found."
            }
        }
        guard serverConfig.isZenzaiUsable else {
            return Self.pinFailure(
                .neuralConversionDisabled, "Pinning a candidate requires neural conversion.")
        }
        var requestText = candidateRequestText(is_suggest: true)
        // [Python]等の名前の末尾の[n]は確定済みとして扱う
        if case .fromNameConversion(_, _, let conversion) = list[candidateIndex] { requestText = conversion.composing }
        if candidateIndex == currentLiveCandidateIndex, trailingNResolvedReading(of: requestText) != nil {
            return pinLiveCandidateResolvingTrailingN()
        }
        return pinCandidate(list[candidateIndex], at: candidateIndex)
    }

    /// 末尾の確定前の[n]を[ん]に確定してサジェストを作り直し、新しいライブ変換の候補を固定する
    ///
    /// - Returns: 固定の結果を含むレスポンス
    /// - Note: 固定できない場合は、組成と候補リストを呼び出し前の状態へ戻す
    private func pinLiveCandidateResolvingTrailingN() -> Hazkey_ResponseEnvelope {
        let composing = composingText.value
        let list = currentCandidateList
        let liveIndex = currentLiveCandidateIndex
        let leftContext = candidateLeftContextSnapshot
        func restore() {
            composingText.value = composing
            currentCandidateList = list
            currentLiveCandidateIndex = liveIndex
            candidateLeftContextSnapshot = leftContext
        }

        // サジェストは読み全体を変換しているため、カーソルを末尾へ移してから区切りを挿入する
        composingText.value = candidateRequestText(is_suggest: true)
        if let failure = ensureCompositionSeparatorForConversion() {
            restore()
            return failure
        }
        // 固定する前はライブ変換を表示できていたため、最小文字数の条件は適用しない
        restoreLiveConversionComposition = composingText.value.convertTarget
        let (candidatesResult, serverCandidates) = makeCandidatesResult(is_suggest: true)
        let newLiveIndex = Int(candidatesResult.liveTextIndex)
        guard serverCandidates.indices.contains(newLiveIndex) else {
            restore()
            return Self.pinFailure(.notPinnable, "No live conversion candidate to pin.")
        }
        currentCandidateList = serverCandidates
        let response = pinCandidate(serverCandidates[newLiveIndex], at: newLiveIndex)
        if response.status != .success { restore() }
        return response
    }

    /// 検証済みの候補を固定して、組成を候補の読み全体まで伸ばす
    ///
    /// - Parameters:
    ///   - entry: 固定する候補
    ///   - candidateIndex: エラーメッセージに含める候補の位置
    /// - Returns: 固定の結果を含むレスポンス
    /// - Note: 失敗した場合は組成と候補リストを変更しない
    private func pinCandidate(_ entry: DisplayedCandidate, at candidateIndex: Int) -> Hazkey_ResponseEnvelope {
        let source: (candidate: Candidate, text: ComposingText, names: [PinnedRomanName])?
        switch entry {
        case .fromConverter(let candidate):
            source = (candidate, composingText.value, [])
        case .fromNameConversion(let candidate, _, let conversion):
            source = conversion.pinning(candidate).map { (candidate, $0.text, $0.names) }
        default:
            source = nil
        }
        // 半角カタカナを固定すると、続きの変換まで半角になるため対象外とする
        guard case (let candidate, var composing, let names)? = source,
            !candidate.text.unicodeScalars.contains(where: { (0xFF61...0xFF9F).contains($0.value) })
        else {
            return Self.pinFailure(.notPinnable, "Candidate index \(candidateIndex) cannot be pinned.")
        }
        // 固定後の組成は候補の読み全体になり得るため、文字数・UTF-8バイト数と入力要素数の上界を検査する
        // 変換エンジンのセッション状態を書き換える前に、保持上限を超える候補を拒否する
        let candidateReading = candidate.data.map(\.ruby).joined()
        guard !Self.exceedsComposingLimit(candidateReading) else {
            return Self.composingLimitFailure()
        }
        guard Self.predictionInputElementUpperBound(reading: candidateReading, composing: composing)
            <= Self.maxComposingInputElements else {
            return Self.composingInputLimitFailure()
        }
        let accepted = withConversionSession {
            converter.acceptPredictionCandidate(candidate, composingText: &composing)
        } ?? false
        guard accepted else {
            return Self.pinFailure(
                .notPinnable, "Candidate index \(candidateIndex) does not match the composing text.")
        }
        composingText.value = composing
        composingText.pinnedNames += names
        currentCandidateList = nil
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.acceptPredictionResult.outcome = .pinned
        }
    }

    /// 固定できなかった理由を含む失敗応答を作る
    private static func pinFailure(
        _ outcome: Hazkey_Commands_AcceptPredictionResult.Outcome, _ message: String
    ) -> Hazkey_ResponseEnvelope {
        Hazkey_ResponseEnvelope.with {
            $0.status = .failed
            $0.errorMessage = message
            $0.acceptPredictionResult.outcome = outcome
        }
    }

    /// 先頭に固定した表記の最後の1段を解除する
    ///
    /// それより前の段は残る
    ///
    /// 解除した範囲の英字の名前は元の打鍵に戻し、候補リストは表記が変わるため破棄する
    ///
    /// - Returns: 固定の有無に関わらず.successを含むレスポンス
    func unpinCandidate() -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        let remaining = withConversionSession {
            converter.removeLastAcceptedPrefix()
            return converter.acceptedPrefixCandidate(for: composingText.value)
        }
        composingText.restorePinnedNames(
            after: remaining.flatMap { $0 }.map { $0.data.map(\.ruby).joined().count } ?? 0)
        currentCandidateList = nil
        return Hazkey_ResponseEnvelope.with { $0.status = .success }
    }

    /// 先頭に固定している表記 (固定が無い場合やニューラル変換を使用できない場合は空)
    var pinnedText: String {
        guard serverConfig.isZenzaiUsable else { return "" }
        let pinned = withConversionSession {
            converter.acceptedPrefixCandidate(for: composingText.value)
        }
        return pinned.flatMap { $0 }?.text ?? ""
    }

    /// 読みが先頭に残っていない固定の段を解除し、ニューラル変換を使用できない場合は全段を解除する
    ///
    /// 読みを打ち直した時や、ニューラル変換を有効に戻した時に、解除した固定を復活させない
    ///
    /// - Parameter text: 判定する組成テキスト (文節の境界の調整では境界までの読み)
    func releaseStalePin(for text: ComposingText) {
        _ = withConversionSession {
            if serverConfig.isZenzaiUsable {
                converter.releaseAcceptedPrefixes(notRemainingIn: text)
            } else {
                converter.clearAcceptedPrefix()
            }
        }
    }

    /// 組成テキスト内のカーソルを移動する
    ///
    /// - Parameter offset: 移動する文字数 (負の値は左、正の値は右)
    /// - Returns: 常に.successを含むレスポンス
    func moveCursor(offset: Int) -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        _ = composingText.value.moveCursorFromCursorPosition(count: offset)
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// 文節の境界を移動し、変換候補を作り直す ([Shift]+[Left] / [Shift]+[Right])
    ///
    /// カーソル位置を文節の境界として扱い、先頭の1文字から末尾までの範囲に丸めて移動する
    ///
    /// - Parameter offset: 境界を移動する文字数 (負の値は左、正の値は右)
    /// - Returns: 作り直した候補リストとひらがなの読みを含むレスポンス (組成テキストが空の場合は空の結果)
    func adjustClauseBoundary(offset: Int) -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        isShiftPressedAlone = false
        shiftPressedAt = nil
        if composingText.value.isEmpty {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .success
                $0.clauseBoundaryResult = Hazkey_Commands_ClauseBoundaryResult()
            }
        }
        rememberNagamochiOriginal()
        if let failure = ensureCompositionSeparatorForConversion() { return failure }

        let minCursorPosition = 1
        let maxBackwardOffset =
            minCursorPosition - composingText.value.convertTargetCursorPosition
        let maxForwardOffset =
            composingText.value.convertTarget.count
            - composingText.value.convertTargetCursorPosition
        let clampedOffset = max(min(offset, maxForwardOffset), maxBackwardOffset)
        _ = composingText.value.moveCursorFromCursorPosition(count: clampedOffset)

        resetAuxiliarySessions()
        // 文節境界の移動は打鍵ごとの処理ではなく、新しい読みでニューラル変換が走り時間予算を超えやすいため、時間予算を適用しない
        let (candidatesResult, serverCandidates) = makeCandidatesResult(
            is_suggest: false, appliesTypoTimeBudget: false)
        currentCandidateList = serverCandidates

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.clauseBoundaryResult = Hazkey_Commands_ClauseBoundaryResult.with {
                $0.candidates = candidatesResult
                $0.hiragana = composingText.value.toHiragana()
            }
        }
    }

    // MARK: - 組成テキストの文字列化

    /// 組成テキストのひらがなを、カーソルの前・カーソル位置の1文字・カーソルの後の3つに分けて返す
    ///
    /// 表示設定を適用しない構造APIで、補助テキストの表示・非表示 (auxTextMode) はフロントエンド側 (hazkey::frontend::shouldShowAuxText) が判断する
    ///
    /// - Parameter composing: 3分割する組成テキスト
    /// - Returns: 3分割したひらがな
    /// - Important: 設定によって空文字列を返すとpreeditのキャレット位置まで設定に従属してしまうため、常に実際の3分割を返すこと
    static func makeTextWithCursor(from composing: ComposingText) -> Hazkey_Commands_TextWithCursor {
        // 範囲外の位置を指定してもトラップせず、空文字列を返す部分文字列の取得
        func safeSubstring(_ text: String, start: Int, end: Int) -> String {
            guard start >= 0, end >= 0, start < text.count, end <= text.count, start < end else {
                return ""
            }

            let startIndex = text.index(text.startIndex, offsetBy: start)
            let endIndex = text.index(text.startIndex, offsetBy: end)

            return String(text[startIndex..<endIndex])
        }

        let hiragana = composing.toHiragana()
        let cursorPos = composing.convertTargetCursorPosition

        return Hazkey_Commands_TextWithCursor.with {
            $0.beforeCursosr = safeSubstring(hiragana, start: 0, end: cursorPos)
            $0.onCursor = safeSubstring(hiragana, start: cursorPos, end: cursorPos + 1)
            $0.afterCursor = safeSubstring(hiragana, start: cursorPos + 1, end: hiragana.count)
        }
    }

    /// 組成テキストのひらがなを、カーソル位置と固定中の表記付きで返す
    ///
    /// - Returns: 3分割したひらがなと固定中の表記を含むレスポンス
    func getHiraganaWithCursor() -> Hazkey_ResponseEnvelope {
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.textWithCursor = Self.makeTextWithCursor(from: composingText.value)
            $0.textWithCursor.pinnedText = pinnedText
        }
    }

    /// 組成テキストを指定した文字種に変換して返す ([F6]〜[F10]キー等の直接変換)
    ///
    /// 英字への変換では、同じキーを押すたびに小文字・大文字・先頭のみ大文字を巡回する
    ///
    /// - Parameters:
    ///   - charType: 変換先の文字種 (ひらがな・全角カタカナ・半角カタカナ・全角英字・半角英字)
    ///   - currentPreedit: 現在のpreedit (英字の大文字・小文字の巡回に使用する)
    /// - Returns: 成功時は変換した文字列を含む.success、未知の文字種の場合は.failedを含むレスポンス
    func getComposingString(
        charType: Hazkey_Commands_GetComposingString.CharType,
        currentPreedit: String
    ) -> Hazkey_ResponseEnvelope {
        let result: String
        switch charType {
        case .hiragana:
            result = composingText.value.toHiragana()
        case .katakanaFull:
            result = composingText.value.toKatakana(true)
        case .katakanaHalf:
            result = composingText.value.toKatakana(false)
        case .alphabetFull:
            result = cycleAlphabetCase(
                composingText.value.toAlphabet(true), preedit: currentPreedit)
        case .alphabetHalf:
            result = cycleAlphabetCase(
                composingText.value.toAlphabet(false), preedit: currentPreedit)
        case .kanaCycle:
            result = cycleKanaType(
                hiragana: composingText.value.toHiragana(),
                fullKatakana: composingText.value.toKatakana(true),
                halfKatakana: composingText.value.toKatakana(false),
                preedit: currentPreedit)
        case .UNRECOGNIZED:
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "unrecognized charType: \(charType.rawValue)"
            }
        }
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.text = result
        }
    }

    // MARK: - 候補

    /// 変換の前に、組成テキストの末尾へ組成の区切りを挿入する
    ///
    /// 区切りを挿入すると、末尾の未確定のローマ字 (例: n) がかなへ確定される
    ///
    /// コピー上で挿入した後、入力要素数と読みの文字数・UTF-8バイト数が上限内の場合だけ組成へ反映する
    ///
    /// - Returns: 保持上限を超える場合は失敗応答、挿入できた場合や挿入不要の場合はnil
    /// - Note: カーソルが末尾に無い場合や、既に区切りがある場合は何もしない
    func ensureCompositionSeparatorForConversion() -> Hazkey_ResponseEnvelope? {
        guard composingText.value.isAtEndIndex else {
            return nil
        }
        if composingText.value.input.last?.piece == .compositionSeparator {
            return nil
        }
        var next = composingText.value
        next.insertAtCursorPosition([
            ComposingText.InputElement(
                piece: .compositionSeparator,
                inputStyle: .mapped(id: .tableName(currentTableName)))
        ])
        guard next.input.count <= Self.maxComposingInputElements else {
            return Self.composingInputLimitFailure()
        }
        guard !Self.exceedsComposingLimit(next) else { return Self.composingLimitFailure() }
        composingText.value = next
        return nil
    }

    /// 末尾の確定前の[n]が、組成の区切りの挿入で[ん]になる場合の読みを返す
    ///
    /// - Parameter text: カーソルが末尾にある組成テキスト
    /// - Returns: 確定後の読み、末尾が[n]でない場合や区切りを挿入しても[ん]にならない場合はnil
    private func trailingNResolvedReading(of text: ComposingText) -> String? {
        let reading = text.toHiragana()
        guard reading.hasSuffix("n"), let lastInput = text.input.last,
            lastInput.piece != .compositionSeparator
        else { return nil }
        var withSeparator = text
        withSeparator.insertAtCursorPosition([
            ComposingText.InputElement(
                piece: .compositionSeparator,
                inputStyle: .mapped(id: .tableName(currentTableName)))
        ])
        let resolved = String(reading.dropLast()) + "ん"
        return withSeparator.toHiragana() == resolved ? resolved : nil
    }

    /// 変換エンジンへ渡す組成テキストを返す
    ///
    /// 変換でカーソルが末尾に無い場合は、カーソルまでの読み (文節の境界まで) を変換する
    ///
    /// - Parameter is_suggest: サジェストの場合はtrue、変換の場合はfalse
    /// - Returns: HazkeyServerState.candidateRequestText(for:isSuggest:)の結果
    func candidateRequestText(is_suggest: Bool) -> ComposingText {
        Self.candidateRequestText(for: composingText.value, isSuggest: is_suggest)
    }

    /// 組成テキストから、変換エンジンへ渡す組成テキストを作る
    ///
    /// サジェスト (ライブ変換) は読み全体を変換するため、カーソルが途中にあっても末尾へ移した写しを返す
    /// カーソルが途中のまま渡すと、Zenzai は全文を区切りなしで評価する一方、ラティスはカーソルまでになり、プロンプトと候補が対応しない
    ///
    /// - Parameters:
    ///   - text: 現在の組成テキスト
    ///   - isSuggest: サジェストの場合はtrue、変換の場合はfalse
    /// - Returns: サジェストの場合はカーソルを末尾に置いた組成テキスト全体、変換でカーソルが途中の場合はカーソルまでの組成テキスト、それ以外は組成テキスト全体
    static func candidateRequestText(for text: ComposingText, isSuggest: Bool) -> ComposingText {
        if text.isAtEndIndex {
            return text
        }
        if !isSuggest {
            return text.prefixToCursorPosition()
        }
        var whole = text
        _ = whole.moveCursorFromCursorPosition(
            count: whole.convertTarget.count - whole.convertTargetCursorPosition)
        return whole
    }

    /// アラインメント区切りのために、変換エンジンへ全文の組成テキストを渡すかどうかを判定する
    ///
    /// 全文を渡すのは、非サジェスト・Zenzai 有効・設定が適用可能・カーソルが読みの途中・組成の入力の末尾が文節区切り (右側に未確定のローマ字が無い) の時のみ
    /// それ以外はカーソルまでの読みを渡す
    ///
    /// - Note: 設定の適用可否は、HazkeyServerConfig.alignmentSeparatorAppliesが1箇所で判定する
    static func shouldSendFullReadingForAlignment(
        fullText: ComposingText, isSuggest: Bool, zenzaiOn: Bool, alignmentApplies: Bool
    ) -> Bool {
        !isSuggest && zenzaiOn && alignmentApplies && !fullText.isAtEndIndex
            && fullText.convertTargetCursorPosition > 0
            && (fullText.input.last?.piece == .compositionSeparator)
    }

    /// 候補の読みが指定した長さを超えるものを除外する
    ///
    /// 全文の読みを変換エンジンへ渡した場合、全文に対応するかな候補が混入するため、
    /// カーソルまでの読みに収まる候補だけを残す (再要求はしない)
    ///
    /// - Parameters:
    ///   - candidates: 変換エンジンが返した候補
    ///   - readingLength: カーソルまでの読みの文字数
    /// - Returns: 範囲内の候補と、除外した件数を返す
    static func candidatesWithinReading(
        _ candidates: [Candidate], readingLength: Int
    ) -> (kept: [Candidate], droppedCount: Int) {
        var kept: [Candidate] = []
        var droppedCount = 0
        for candidate in candidates {
            if candidate.rubyCount <= readingLength {
                kept.append(candidate)
            } else {
                droppedCount += 1
            }
        }
        return (kept, droppedCount)
    }

    /// 学習メモリへの一括ポイント照会で、変換候補に削除可能の注釈 (has_learning_entry) を付ける
    ///
    /// 各候補の2種類の読みをまとめて照会して、いずれかが表記と一致すれば注釈を付ける
    ///
    /// 候補数にかかわらず、照会は1回の要求につき1回だけ行う
    ///
    /// - Parameters:
    ///   - readings: clientCandidatesと同じ位置に並んだ各候補の読み
    ///   - clientCandidates: 注釈を付けるクライアント向けの候補
    /// - Important: converter.requestCandidates(...) の後にのみ呼び出すこと
    ///
    ///   変換エンジンはその呼び出しの中で学習メモリの保存先を遅延して適用するため、
    ///   先に照会するとプロファイルの切り替え直後に前のプロファイルのディレクトリを読んでしまう
    ///
    /// - Note: 照会に失敗した場合は、全ての候補を注釈無しのままにする (保守的な縮退動作)
    private func annotateLearningEntries(
        readings: [CandidateLearningReadings],
        into clientCandidates: inout [Hazkey_Commands_CandidatesResult.Candidate]
    ) {
        var lookupReadings: Set<String> = []
        for entry in readings {
            if !entry.prefixReading.isEmpty { lookupReadings.insert(entry.prefixReading) }
            if !entry.fullRuby.isEmpty { lookupReadings.insert(entry.fullRuby) }
        }
        guard !lookupReadings.isEmpty else { return }
        let learnedSurfaces: Set<LearningSurfaceKey>
        do {
            learnedSurfaces = try shared.learningSurfaceKeys(forReadings: Array(lookupReadings))
        } catch {
            shared.reportLearningLookupFailure(error)
            return
        }
        guard !learnedSurfaces.isEmpty else { return }
        for index in clientCandidates.indices where index < readings.count {
            let word = clientCandidates[index].text
            let entry = readings[index]
            let isLearned =
                (!entry.prefixReading.isEmpty
                    && learnedSurfaces.contains(
                        LearningSurfaceKey(reading: entry.prefixReading, word: word)))
                || (!entry.fullRuby.isEmpty
                    && learnedSurfaces.contains(
                        LearningSurfaceKey(reading: entry.fullRuby, word: word)))
            clientCandidates[index].hasLearningEntry_p = isLearned
        }
    }

    /// ローマ字の名前の変換を使用できるかどうか (設定とニューラル変換が有効で、モデルの読み込みに失敗していない)
    private var canConvertRomanNames: Bool {
        serverConfig.currentProfile.romanNameConversionEffective && serverConfig.isZenzaiUsable
            && !shared.zenzaiModelLoadFailed
    }

    /// 変換の対象の組成に英字の名前がある場合に、名前を置き換えた写しを作る
    ///
    /// - Parameters:
    ///   - request: 変換の対象の組成 (candidateRequestText(is_suggest:)の結果)
    ///   - isTyping: 入力中の要求かどうか
    ///   - zenzaiSnapshot: 変換の要求で使用するニューラル変換の設定
    ///   - options: 変換の要求で使用する設定
    /// - Returns: 選んだ写しと、2番目に出す写し (機能かニューラル変換を使用できない場合や、写しでは固定した候補を保てない場合は無し)
    private func selectRomanNameConversion(
        request: ComposingText, isTyping: Bool, zenzaiSnapshot: HazkeyServerConfig.ZenzaiRequestSnapshot,
        options: ConvertRequestOptions
    ) -> RomanNameConversion.Selection {
        let none = RomanNameConversion.Selection(chosen: nil, hasAlternative: false, alternative: nil)
        guard canConvertRomanNames else { return none }
        let pinned = withConversionSession { converter.acceptedPrefixCandidate(for: composingText.value) }.flatMap { $0 }
        let selection = RomanNameConversion.select(
            request: request, original: composingText.value, dictionary: shared.romanNames,
            inputStyle: .mapped(id: .tableName(currentTableName)),
            fixedReadingLength: pinned.map { $0.data.map(\.ruby).joined().count } ?? 0,
            isTyping: isTyping,
            nameScore: { self.romanNameScore($0, zenzaiSnapshot: zenzaiSnapshot, options: options) })
        guard let pinned else { return selection }
        // 固定した候補がある場合は、固定を保つ変換のみを行う
        guard let chosen = selection.chosen else { return none }
        // 変換エンジンは写しの読みで固定の有無を判定する
        let kept = withConversionSession { converter.acceptedPrefixCandidate(for: chosen.composing) }.flatMap { $0 }
        return kept?.text == pinned.text ? .init(chosen: chosen, hasAlternative: false, alternative: nil) : none
    }

    /// 日本語と名前のどちらにも読める入力で、選ばなかった方を変換する
    ///
    /// - Parameters:
    ///   - conversion: 選ばなかった方の写し (日本語のみの場合はnil)
    ///   - request: 変換の対象の組成
    ///   - options: 本変換の設定
    /// - Returns: 読み全体を覆う最良の候補 (無い場合はnil) と、読みを途中まで確定する候補
    private func romanNameAlternative(
        _ conversion: RomanNameConversion?, request: ComposingText, options: ConvertRequestOptions
    ) -> (full: Candidate?, partials: [Candidate]) {
        let text = conversion?.composing ?? request
        let result = withConversionSession(conversion == nil ? conversionSessionID : nameSessionID()) {
            withGPUCrashGuard(deviceName: gpuCrashGuardDeviceName(for: options.zenzaiMode, config: serverConfig)) {
                PerfProbe.akkcCall(.aux) { converter.requestCandidates(text, options: options) }
            }
        }
        let candidates = result?.mainResults ?? []
        let readingLength = text.convertTarget.count
        return (
            candidates.first { $0.rubyCount == readingLength },
            candidates.filter {
                $0.rubyCount < readingLength
                    && (conversion == nil || conversion?.consumption(for: $0.composingCount) != nil)
            }
        )
    }

    /// 名前の変換用のセッションを返す (初回に作成する)
    private func nameSessionID() -> KanaKanjiConverter.ConversionSessionID {
        auxiliarySessionID(\.nameConversionSessionID)
    }

    /// 補助セッションを返す (初回に作成する)
    private func auxiliarySessionID(
        _ keyPath: ReferenceWritableKeyPath<HazkeyServerState, KanaKanjiConverter.ConversionSessionID?>
    ) -> KanaKanjiConverter.ConversionSessionID {
        if let id = self[keyPath: keyPath] { return id }
        let id = converter.createSession()
        shared.registerConversionSession(id)
        self[keyPath: keyPath] = id
        return id
    }

    /// 訂正した読みで、日本語か名前かを選び直して変換する
    ///
    /// 打ち間違いがある読みでは名前かどうかを正しく判定できないため、訂正した後の読みで判定する
    ///
    /// 日本語と名前のどちらにも読める場合は、[Space]の変換と同じ基準で、選ばなかった方も返す
    ///
    /// 訂正した読みで初めて名前になる場合は、偶然の一致もあるため、名前にしない変換も返す
    ///
    /// - Parameters:
    ///   - typed: 訂正した打鍵 (名前も打鍵のまま)
    ///   - evaluated: 訂正の採否を決めた時の読みと変換結果 (同じ読みは変換し直さずに使用する)
    ///   - zenzaiSnapshot: 変換の要求で使用するニューラル変換の設定
    ///   - options: 変換の要求で使用する設定
    /// - Returns: 選んだ順の候補と、名前を含むかどうか (採否を決めた時の変換のままでよい場合は空)
    private func correctedNameCandidates(
        for typed: ComposingText, evaluated: (text: ComposingText, candidate: Candidate),
        zenzaiSnapshot: HazkeyServerConfig.ZenzaiRequestSnapshot, options: ConvertRequestOptions
    ) -> [(candidate: Candidate, containsName: Bool)] {
        let selection = RomanNameConversion.select(
            request: typed, original: typed, dictionary: shared.romanNames,
            inputStyle: .mapped(id: .tableName(currentTableName)),
            nameScore: { self.romanNameScore($0, zenzaiSnapshot: zenzaiSnapshot, options: options) })
        // 打ち間違いを含む読みでのみ名前になった場合 ([misoshru]の[MISOshル]等) は、日本語で変換し直す
        guard selection.chosen != nil || selection.alternative != nil || typed.input != evaluated.text.input
        else { return [] }
        var conversions = [selection.chosen]
        if selection.hasAlternative {
            conversions.append(selection.alternative)
        } else if evaluated.text.input == typed.input, !typed.convertTarget.contains(where: { $0.isASCII && $0.isLetter }) {
            conversions.append(nil)
        }
        return conversions.compactMap { conversion in
            let text = conversion?.composing ?? typed
            let candidate = text.input == evaluated.text.input
                ? evaluated.candidate : dictionaryConversion(of: text, options: options)
            return candidate.map { ($0, conversion != nil) }
        }
    }

    /// 日本語の読みと重なる綴りで、名前の方が文脈に合う度合いを返す
    ///
    /// 読みの自然さを採点できるモデル (zenz) ではモデルで、それ以外では辞書の点数で比べる
    ///
    /// 同じモデルと読みと文脈の判定は、組成が終わるまで使い回す
    ///
    /// - Parameters:
    ///   - reading: 名前にした場合と日本語にした場合の読み
    ///   - zenzaiSnapshot: 変換の要求で使用するニューラル変換の設定
    ///   - options: 変換の要求で使用する設定
    /// - Returns: 0より大きい場合は名前の方が合う、判定できない場合はnil
    private func romanNameScore(
        _ reading: RomanNameConversion.Reading, zenzaiSnapshot: HazkeyServerConfig.ZenzaiRequestSnapshot,
        options: ConvertRequestOptions
    ) -> Float? {
        var modelPath = ""
        if case .on(let resolvedModelURL, _) = zenzaiSnapshot { modelPath = resolvedModelURL.path }
        let key = [modelPath, zenzaiLeftContextForModel, reading.name, reading.japanese]
        if let known = romanNameScores[key] { return known }
        let neural = neuralRomanNameScore(reading, zenzaiSnapshot: zenzaiSnapshot)
        let base = neural ?? dictionaryRomanNameScore(reading, options: options)
        let cue = reading.entry.cue(
            context: zenzaiLeftContextForModel, before: reading.before, after: reading.after)
        let score = base.map { base in
            switch cue {
            case .none: return base
            // モデルの点数は前の文も見て決まるため、語による加点を辞書の点数より小さくする
            case .nameInComposition: return base + (neural != nil ? 6 : 12)
            case .nameInContext: return base + 4
            case .japanese:
                // 語で日本語を選んだ場合も、元の点数で2番目に出る名前は2番目に残す
                let floor = -RomanNameConversion.offeredScoreMargin + 0.1
                return base > floor ? max(base - 12, floor) : base
            }
        }
        romanNameScores.updateValue(score, forKey: key)
        return score
    }

    /// 左文脈の後に続く読みとしての自然さを、ニューラル変換のモデルで比べる
    private func neuralRomanNameScore(
        _ reading: RomanNameConversion.Reading, zenzaiSnapshot: HazkeyServerConfig.ZenzaiRequestSnapshot
    ) -> Float? {
        let mode = serverConfig.genZenzaiMode(snapshot: zenzaiSnapshot, leftContext: zenzaiLeftContext)
        let preference = withGPUCrashGuard(deviceName: gpuCrashGuardDeviceName(for: mode, config: serverConfig)) {
            converter.zenzaiReadingPreference(of: reading.name, over: reading.japanese, zenzaiMode: mode)
        }
        // 日本語の読みは名前より高く採点されるため、下限を0より小さくする
        // 3文字以下の綴りと、日本語の語と同じ綴り ([hirose]等) は、普通の日本語の文に現れることが多いため、厳しくする
        let entry = reading.entry
        let minimum: Float = entry.spelling.utf8.count <= 3 || entry.placement == .second ? -6 : -10
        return preference.map { $0 - minimum }
    }

    /// 最も良い日本語の変換と、名前にした場合の変換の、辞書の点数を比べる
    private func dictionaryRomanNameScore(
        _ reading: RomanNameConversion.Reading, options: ConvertRequestOptions
    ) -> Float? {
        // 辞書に無い名前は1文字ずつに分かれて点数が下がるため、どの名前も辞書にある同じ語に置き換えて比べる
        func conversion(of reading: String) -> Candidate? {
            var text = ComposingText()
            text.insertAtCursorPosition(reading, inputStyle: .direct)
            return dictionaryConversion(of: text, options: options)
        }
        guard let name = conversion(of: reading.before + "NEC" + reading.after),
            let japanese = conversion(of: reading.japanese)
        else { return nil }
        // 綴りの範囲が日本語の変換でも語の切れ目に一致する場合は、同じ読みの語 ([suica]の[スイカ]等) がある
        var end = 0
        var boundaries: Set<Int> = [0]
        for word in japanese.data {
            end += word.ruby.count
            boundaries.insert(end)
        }
        let hasHomophone = reading.japanese.hasPrefix(reading.before) && reading.japanese.hasSuffix(reading.after)
            && boundaries.contains(reading.before.count)
            && boundaries.contains(reading.japanese.count - reading.after.count)
        // 評価用の文で、普通の日本語の文を壊さないことを優先して決めた下限
        // 辞書の点数では同じ読みの語のどちらの意図かを決められないため、日本語の語と同じ綴りは日本語に寄せる
        let minimum: Float = !hasHomophone ? 3 : reading.entry.placement == .second ? 2 : 0
        return name.value - japanese.value - minimum
    }

    /// 読みをニューラル変換なしで変換し、読み全体を覆う最良の候補を返す
    private func dictionaryConversion(of text: ComposingText, options: ConvertRequestOptions) -> Candidate? {
        var scoringOptions = TypoCorrector.correctionOptions(from: options)
        // 1にすると最良でない変換が返る場合があり、点数を比べられない
        scoringOptions.N_best = options.N_best
        return withConversionSession(auxiliarySessionID(\.nameScoringSessionID)) {
            PerfProbe.akkcCall(.aux) {
                converter.requestCandidates(text, options: scoringOptions)
            }
        }.flatMap { TypoCorrector.bestExactMatch(in: $0.mainResults, readingLength: text.convertTarget.count) }
    }

    /// 変換エンジンで候補を生成し、クライアント向けの候補リストとサーバ側の候補リストを作る
    ///
    /// 処理の流れは次の通り
    ///
    /// 1. 必要ならユーザ辞書を変換エンジンへ注入する
    /// 2. この接続の変換セッションで変換し、予測候補と変換候補を重複なく並べ、ライブ変換の表記を決める
    /// 3. 誤字の訂正候補のうち、基準を上回るものを先頭候補の直後へ挿入する
    /// 4. 削除可能の注釈を付ける
    /// 5. 絵文字・相対日付・かな数字の候補を注入する
    /// 6. 自動変換の設定に従ってライブ変換の表記を消して、ページの候補数を設定する
    ///
    /// - Parameters:
    ///   - is_suggest: サジェスト (入力中の候補) の場合はtrue、変換 ([Space]キー等) の場合はfalse
    ///   - appliesTypoTimeBudget: 主変換が時間予算 (TypoCorrector.typoTimeBudget) を超えた場合に誤字の訂正を省略し、訂正案の評価も時間予算で打ち切るか
    /// - Returns: クライアントへ返す候補結果と、同じ位置に並んだサーバ側の候補リスト
    /// - Note: 絵文字とかな数字の候補は変換の場合だけ注入して、サジェストやライブ変換には混ぜない
    private func makeCandidatesResult(
        is_suggest: Bool,
        appliesTypoTimeBudget: Bool = true
    ) -> (Hazkey_Commands_CandidatesResult, [DisplayedCandidate]) {
        self.currentCandidateListIsSuggest = is_suggest
        let perfProbe = PerfProbe.shared
        let candidateStartedAt = perfProbe?.now()
        var userDictionaryStartedAt = candidateStartedAt
        var userDictionaryFinishedAt = candidateStartedAt
        // 既にレスポンスへ出力した表記
        // 変換エンジンは、predictionResultsとmainResultsの各配列内では個別に重複排除するが、両配列間では同じ表記が重なることがある
        // (ユーザ辞書の単語が自身の最良ノードの予測としても現れる等)
        // そのため連結後のリストでは後続の重複を除外する
        var appendedTexts: Set<String> = []
        // カーソルまでの読み全体を覆う候補の表記だけを記録する (誤字訂正の重複判定で部分読み候補と衝突させないため)
        var fullReadingAppendedTexts: Set<String> = []

        // 以下で出力する全変換候補のカタカナ正規化済み読み
        // clientCandidatesと位置を対応させる
        // 削除可能の注釈は、変換エンジンの応答後にこれらを使用した1回の一括ポイント照会で決める (annotateLearningEntriesを参照)
        var annotationReadings: [CandidateLearningReadings] = []

        // 候補を追加できるかどうか (サジェストでは上限まで、変換では常に追加できる)
        func canAppend(
            isSuggest: Bool,
            currentCount: Int,
            limit: Int
        ) -> Bool {
            return !isSuggest || currentCount < limit
        }

        var options = baseConvertRequestOptions
        let N_best = {
            if is_suggest
                && serverConfig.currentProfile.suggestionListMode
                    == Hazkey_Config_Profile.SuggestionListMode.suggestionListDisabled
            {
                // 自動変換用
                return 1
            } else if is_suggest {
                return Int(serverConfig.currentProfile.numSuggestions)
            } else {
                return Int(serverConfig.currentProfile.numCandidatesPerPage)
            }
        }()

        options.N_best = N_best

        let usePrediction: Bool =
            is_suggest
            && serverConfig.currentProfile.suggestionListMode
                == Hazkey_Config_Profile.SuggestionListMode.suggestionListShowPredictiveResults

        options.requireJapanesePrediction = usePrediction ? .manualMix : .disabled
        // モデルのリンク解決とデバイス列挙は、この要求の中で1回だけ行う
        let zenzaiSnapshot = serverConfig.makeZenzaiRequestSnapshot()
        let zenzai: String
        let alignmentApplies: Bool
        switch zenzaiSnapshot {
        case .off:
            zenzai = "off"
            alignmentApplies = false
        case .on(let resolvedModelURL, _):
            zenzai = "on"
            alignmentApplies = HazkeyServerConfig.alignmentSeparatorApplies(
                profile: serverConfig.currentProfile, modelURL: resolvedModelURL)
        }
        userDictionaryStartedAt = perfProbe?.now()
        // ユーザ辞書を変換エンジンに注入して、各エントリが指定品詞 (CID) の接続コスト順位付けに参加するようにする
        // 注入自体はインスタンス単位 (全接続で共有) の処理なので、変換セッション外で実行する
        if serverConfig.currentProfile.useUserDictionaryEffective {
            let reloaded = userDictionary.reloadIfNeeded()
            if reloaded || !shared.userDictInjected {
                converter.importDynamicUserDictionary(userDictionary.toDicdataElements())
                shared.userDictInjected = true
                hazkeyLog("[hazkey] Injected \(userDictionary.count) user dictionary entries into engine")
            }
        } else if shared.userDictInjected {
            converter.importDynamicUserDictionary([])  // OFF時に消去
            shared.userDictInjected = false
        }
        userDictionaryFinishedAt = perfProbe?.now()

        let copiedComposingText = candidateRequestText(is_suggest: is_suggest)
        releaseStalePin(for: copiedComposingText)
        let isPinned = !pinnedText.isEmpty
        let nameSelection = selectRomanNameConversion(
            request: copiedComposingText, isTyping: is_suggest, zenzaiSnapshot: zenzaiSnapshot, options: options)
        let nameConversion = nameSelection.chosen
        // 変換エンジンへ渡す組成 (英字の名前がある場合は、名前を置き換えた写し)
        let requestText = nameConversion?.composing ?? copiedComposingText
        let sendFullReading = nameConversion == nil && Self.shouldSendFullReadingForAlignment(
            fullText: composingText.value,
            isSuggest: is_suggest,
            zenzaiOn: zenzai == "on",
            alignmentApplies: alignmentApplies)
        options.zenzaiMode = serverConfig.genZenzaiMode(
            snapshot: zenzaiSnapshot,
            leftContext: zenzaiLeftContext,
            rightContext: zenzaiRightContext,
            requestRichCandidates: HazkeyServerConfig.requestRichCandidates(
                for: serverConfig.currentProfile, isSuggestion: is_suggest),
            sendsFullReadingForAlignment: sendFullReading)
        if zenzai == "on", serverConfig.currentProfile.useInputHistory {
            options.zenzaiMode.protectedLearnedWords = shared.protectedLearnedWords.words(
                forLeftContext: zenzaiLeftContextForModel)
        }
        defer {
            if let candidateStartedAt, let userDictionaryStartedAt, let userDictionaryFinishedAt {
                perfProbe?.recordCandidateStages(
                    userDictionaryStartedAt: userDictionaryStartedAt,
                    userDictionaryFinishedAt: userDictionaryFinishedAt,
                    candidateStartedAt: candidateStartedAt,
                    zenzai: zenzai)
            }
        }

        if let perfProbe {
            let request = CandidateRequestSignature(
                composingText: composingText.value,
                isSuggest: is_suggest,
                leftContext: zenzaiLeftContext,
                rightContext: zenzaiRightContext,
                configRevision: serverConfig.configRevision)
            perfProbe.recordCount("identical_request", request == previousCandidateRequest ? 1 : 0)
            previousCandidateRequest = request
        }

        var candidatesResult = Hazkey_Commands_CandidatesResult()
        let mainRequestStartedAt = ContinuousClock.now
        let guardDeviceName = gpuCrashGuardDeviceName(for: options.zenzaiMode, config: serverConfig)
        // 固定した候補は主セッションが保持するため、固定中は名前の変換にも主セッションを使用する
        let usesNameSession = nameConversion != nil && !isPinned
        let sessionID = usesNameSession ? nameSessionID() : conversionSessionID
        // 名前がそろった最初の要求では、名前より前の下書きを主セッションから引き継ぐ
        let adoptsMainDraft = usesNameSession && !lastRequestUsedNameSession
        lastRequestUsedNameSession = usesNameSession
        if adoptsMainDraft {
            _ = withConversionSession(sessionID) { converter.adoptDraft(from: conversionSessionID) }
        }
        let convertedResult = withConversionSession(sessionID) {
            withGPUCrashGuard(deviceName: guardDeviceName) {
                // 本変換のAKKC呼び出しを本変換の枠へ積む
                PerfProbe.akkcCall(.main) {
                    converter.requestCandidates(
                        sendFullReading ? composingText.value : requestText, options: options)
                }
            }
        }
        let mainRequestDurationMs = ContinuousClock.now - mainRequestStartedAt
        if let perfProbe {
            // 本変換の区間を[main_conversion_ms]へ積む
            perfProbe.addStage(
                "main_conversion_ms", milliseconds: PerfProbe.milliseconds(mainRequestDurationMs))
        }
        guard var converted = convertedResult else {
            // セッションは接続終了時にのみ削除され、単一スレッドのサーバループが終了済みセッションで変換することもないが、
            // 念のためトラップせず空リストを返す
            var emptyResult = Hazkey_Commands_CandidatesResult()
            emptyResult.liveTextIndex = -1
            return (emptyResult, [])
        }
        let fullHiraganaPreedit = composingText.value.toHiragana()
        let hiraganaPreedit = copiedComposingText.toHiragana()
        let hiraganaPreeditLen = hiraganaPreedit.count
        // 変換エンジンへ渡した読みの長さ (英字の名前がある場合は、元の読みの長さと異なる)
        let requestReadingLength = requestText.convertTarget.count
        if let nameConversion {
            // 名前の途中で切れる候補は、元の組成に確定できる位置が無いため除外し、名前を途中で切らない候補に差し替える
            // 名前で始まる場合は、切れる候補が無くても、助詞までの文節の候補を文の候補の直後に加える
            let cutIndex = converted.mainResults.firstIndex {
                nameConversion.consumption(for: $0.composingCount) == nil
                    || nameConversion.startsWithName && ($0.rubyCount < requestReadingLength || $0.data.count == 1)
            }
            converted.mainResults.removeAll { nameConversion.consumption(for: $0.composingCount) == nil }
            if let cutIndex, !isPinned {
                let parts = converted.mainResults.filter { $0.rubyCount == requestReadingLength }
                    .map(nameConversion.leadingParts(of:))
                converted.mainResults.insert(contentsOf: parts.compactMap(\.clause), at: cutIndex)
                converted.mainResults.append(contentsOf: parts.compactMap(\.word))
            }
            converted.predictionResults.removeAll { nameConversion.consumption(for: $0.composingCount) == nil }
        }
        if sendFullReading {
            let main = Self.candidatesWithinReading(
                converted.mainResults, readingLength: hiraganaPreeditLen)
            let predictions = Self.candidatesWithinReading(
                converted.predictionResults, readingLength: hiraganaPreeditLen)
            converted.mainResults = main.kept
            converted.predictionResults = predictions.kept
            let droppedCount = main.droppedCount + predictions.droppedCount
            droppedAlignmentCandidateCount += droppedCount
            if droppedCount > 0 && !hasReportedOversizedAlignmentCandidates {
                hasReportedOversizedAlignmentCandidates = true
                hazkeyLog(
                    "[hazkey] dropped \(droppedCount) alignment candidates exceeding the cursor reading")
            }
        }
        // 重複排除と注入の前の変換候補から、読みごとの先頭候補を覚える
        nagamochiTopCandidates = [:]
        nagamochiCandidateRequest = nil
        if zenzai == "on", nameConversion == nil {
            nagamochiCandidateRequest = (sendFullReading ? composingText.value : copiedComposingText, options)
            nagamochiTopCandidates = Dictionary(
                converted.mainResults.map { ($0.data.map(\.ruby).joined(), $0) },
                uniquingKeysWith: { first, _ in first })
            if let perfProbe, let lookup = converter.lastZenzaiCheckpointLookup {
                perfProbe.recordCount("nagamochi_lookup_matched", lookup.matched ? 1 : 0)
                perfProbe.recordCount("nagamochi_lookup_restored", lookup.restored ? 1 : 0)
            }
        }
        var serverCandidates: [DisplayedCandidate] = []
        var clientCandidates: [Hazkey_Commands_CandidatesResult.Candidate] = []
        candidatesResult.liveTextIndex = -1

        // 変換エンジンの候補を、サーバ側の候補と、確定した後に残る読みに直す
        func displayed(
            _ candidate: Candidate, of nameConversion: RomanNameConversion?
        ) -> (entry: DisplayedCandidate, remainingReading: String) {
            if let nameConversion, let consumption = nameConversion.consumption(for: candidate.composingCount) {
                return (
                    .fromNameConversion(
                        candidate: candidate, composingCount: consumption.count, conversion: nameConversion),
                    consumption.remainingReading
                )
            }
            let endIndex = min(candidate.rubyCount, hiraganaPreeditLen)
            return (.fromConverter(candidate), String(fullHiraganaPreedit.dropFirst(endIndex)))
        }

        // 変換エンジンの候補を、クライアント向け・サーバ側・注釈用の読みの3つのリストへ同じ位置で追加する
        func appendCandidate(_ candidate: Candidate, of nameConversion: RomanNameConversion?) {
            appendedTexts.insert(candidate.text)
            let readingLength = nameConversion?.composing.convertTarget.count ?? hiraganaPreeditLen
            if candidate.rubyCount == readingLength {
                fullReadingAppendedTexts.insert(candidate.text)
            }

            let (entry, remainingReading) = displayed(candidate, of: nameConversion)
            var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
            clientCandidate.text = candidate.text
            clientCandidate.subHiragana = remainingReading
            // 英字の名前を含む変換は学習しないため、注釈の読みを空にして位置だけを対応させる
            annotationReadings.append(
                nameConversion == nil
                    ? candidate.learningReadings(
                        truncatedTo: String(
                            fullHiraganaPreedit.prefix(min(candidate.rubyCount, hiraganaPreeditLen))))
                    : CandidateLearningReadings(prefixReading: "", fullRuby: ""))

            clientCandidates.append(clientCandidate)
            serverCandidates.append(entry)
        }

        // === ユーザ辞書の完全一致の語を先頭へ差し込む ===
        // 変換エンジンへ注入しない語のため、カーソルまでの読み全体が一致したときだけ、予測候補より前に置く
        // 直接入力を含む組成は読みが確定していないため対象外とする
        // 読み全体が一致するため、先頭の語をライブ変換の表記にして、確定では他の特殊候補と同じくカーソルまでの読みを消費する
        // 学習の注釈・学習・訂正履歴の対象外であり、注釈の読みは空にして位置だけを対応させる
        // 固定中は、固定した表記をライブ変換の表記から外さないように差し込まない
        // 完全一致の語の差し込みの区間を[exact_match_ms]へ積む
        let exactMatchStartedAt = perfProbe?.now()
        if !isPinned, serverConfig.currentProfile.useUserDictionaryEffective,
            !copiedComposingText.input.contains(where: { $0.inputStyle == .direct })
        {
            var exactWords = userDictionary.exactMatchWords(reading: hiraganaPreedit)
            var setsLiveText = true
            if exactWords.isEmpty, is_suggest,
                serverConfig.currentProfile.suggestionListMode != .suggestionListDisabled,
                hiraganaPreedit.count >= 2,
                let nResolvedReading = trailingNResolvedReading(of: copiedComposingText)
            {
                // 末尾が確定前の「n」のとき、変換の確定時に「ん」へ補われる読みの語も、ライブ変換の表記を変えずに候補へ並べる
                exactWords = userDictionary.exactMatchWords(reading: nResolvedReading)
                setsLiveText = false
            }
            if exactWords.isEmpty, !is_suggest, canConvertRomanNames,
                let spelling = RomanNameConversion.spelling(
                    of: copiedComposingText, inputStyle: .mapped(id: .tableName(currentTableName)))
            {
                // 英字の読みは打鍵列と照合する。入力中の表示がちらつくのを防ぐため、[Space]等の変換のみに出す
                exactWords = userDictionary.exactMatchWords(spelling: spelling)
            }
            for word in exactWords {
                guard
                    canAppend(
                        isSuggest: is_suggest, currentCount: serverCandidates.count, limit: N_best)
                else { break }
                guard !appendedTexts.contains(word) else { continue }
                appendedTexts.insert(word)
                fullReadingAppendedTexts.insert(word)
                var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                clientCandidate.text = word
                clientCandidate.subHiragana = String(fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                annotationReadings.append(CandidateLearningReadings(prefixReading: "", fullRuby: ""))
                clientCandidates.append(clientCandidate)
                serverCandidates.append(
                    .fromUserDict(word: word, composingCount: .surfaceCount(hiraganaPreeditLen)))
            }
            if setsLiveText, let firstWord = serverCandidates.first?.surfaceText {
                candidatesResult.liveText = firstWord
                candidatesResult.liveTextIndex = 0
            }
        }
        if let perfProbe, let exactMatchStartedAt {
            perfProbe.addStage(
                "exact_match_ms", milliseconds: perfProbe.elapsedMilliseconds(since: exactMatchStartedAt))
        }

        // prediction=disabledの場合、predictionResultsは空
        for candidate in converted.predictionResults {
            guard
                canAppend(
                    isSuggest: is_suggest, currentCount: serverCandidates.count, limit: N_best)
            else { break }

            if appendedTexts.contains(candidate.text) { continue }

            appendCandidate(candidate, of: nameConversion)
        }

        // 日本語と名前のどちらにも読める入力では、選ばなかった方の変換を先頭の候補の直後に置く
        var nameAlternative = nameSelection.hasAlternative
            ? romanNameAlternative(nameSelection.alternative, request: copiedComposingText, options: options)
            : (full: nil, partials: [])
        var hiddenLiveCandidate: DisplayedCandidate? = nil
        for candidate in converted.mainResults {
            let isExactMatch = candidate.rubyCount == requestReadingLength
            let limitReached = !canAppend(
                isSuggest: is_suggest, currentCount: serverCandidates.count, limit: N_best)

            // live textを検索
            if candidatesResult.liveText.isEmpty && isExactMatch {
                candidatesResult.liveText = candidate.text
                // 既に追加したエントリと重複する (同じ表記が学習済み予測/先行結果として出力済み)
                // 表記だけでなく読み消費量も全読み一致する場合に限り先行エントリへ関連付ける
                if let keptIndex = Self.matchingFullReadingLiveIndex(
                    in: serverCandidates, text: candidate.text, readingLength: hiraganaPreeditLen,
                    nameConversionCount: nameConversion?.fullCount)
                {
                    candidatesResult.liveTextIndex = Int32(keptIndex)
                    if limitReached { break }
                    continue
                }
                if (is_suggest && serverCandidates.count >= N_best)
                    || appendedTexts.contains(candidate.text)
                {
                    // 上限到達時や、同じ表記で読み消費量の異なる先行エントリがある場合は、
                    // クライアント候補へ二重表示せず全注入後のサーバ候補末尾へ追加して liveTextIndex を紐付ける
                    hiddenLiveCandidate = displayed(candidate, of: nameConversion).entry
                    if limitReached { break }
                    continue
                }
                candidatesResult.liveTextIndex = Int32(serverCandidates.count)
            }

            if limitReached {
                // 上限に達した後は、ライブ変換の表記が決まっていれば探索を終え、未定なら表記の探索だけを続ける
                if !candidatesResult.liveText.isEmpty { break }
                continue
            }

            if appendedTexts.contains(candidate.text) {
                // ソース間の重複 (学習済み予測とユーザ辞書の衝突)
                // 先行エントリがこの表記をすでに表すため、重複分をスキップする
                continue
            }

            appendCandidate(candidate, of: nameConversion)
            if let alternative = nameAlternative.full {
                nameAlternative.full = nil
                if !appendedTexts.contains(alternative.text) {
                    appendCandidate(alternative, of: nameSelection.alternative)
                }
            }
        }
        // 名前を選んだ場合も、日本語の読みを途中まで確定する候補を選べるようにする
        if nameConversion != nil {
            for candidate in nameAlternative.partials where !appendedTexts.contains(candidate.text) {
                appendCandidate(candidate, of: nameSelection.alternative)
            }
        }

        // 誤字訂正の区間を[typo_correction_ms]へ積む
        let typoStartedAt = perfProbe?.now()
        let profile = serverConfig.currentProfile
        let allowsTrailingRomaji = !is_suggest
        // 英字の名前は訂正の対象にしない
        // 名前以外に訂正の対象が無く、名前が日本語の語の途中にある場合は、打ち間違いで偶然できた綴りとみなして元の打鍵を訂正する
        let keptNames = nameConversion.flatMap { names in
            names.mayBeInsideWord
                && TypoCorrector.triggers(
                    in: names.typoCorrectionInput.toHiragana(), allowsTrailingRomaji: allowsTrailingRomaji).isEmpty
                ? nil : names
        }
        let correctable = keptNames?.typoCorrectionInput ?? copiedComposingText
        let inputReading = correctable.toHiragana()
        let typoProfileEligible = profile.useTypoCorrectionEffective
            && !(is_suggest && profile.suggestionListMode == .suggestionListDisabled)
            && inputReading.count <= TypoCorrector.maxReadingLength
            && !copiedComposingText.input.contains(where: { $0.inputStyle == .direct })
        // 予算で打ち切った要求を数えるため、主変換の予算超過を局所のフラグへ残す
        let mainConversionOverBudget = appliesTypoTimeBudget && mainRequestDurationMs > typoTimeBudget
        var typoBudgetCut = typoProfileEligible && mainConversionOverBudget
        let typoEligible = typoProfileEligible && !mainConversionOverBudget
        if typoEligible {
            let triggers = TypoCorrector.triggers(
                in: inputReading, allowsTrailingRomaji: allowsTrailingRomaji)
            let typoInput: ComposingText
            if !is_suggest, correctable.input.last?.piece != .compositionSeparator {
                var withSeparator = correctable
                withSeparator.insertAtCursorPosition([
                    ComposingText.InputElement(
                        piece: .compositionSeparator,
                        inputStyle: .mapped(id: .tableName(currentTableName)))
                ])
                typoInput =
                    withSeparator.convertTarget == correctable.convertTarget
                    ? withSeparator : correctable
            } else {
                typoInput = correctable
            }
            let usesRomajiInputTable =
                !profile.enabledKeymaps.contains { $0.isJISKana }
                && profile.enabledTables.contains { !$0.isBuiltIn || $0.filename != "Kana" }
            let frozenAsciiInputStyle: InputStyle? =
                usesRomajiInputTable ? .mapped(id: .tableName(currentTableName)) : nil
            let variants = TypoCorrector.variants(
                of: typoInput,
                triggers: triggers,
                allowsTrailingRomaji: allowsTrailingRomaji,
                frozenAsciiInputStyle: frozenAsciiInputStyle,
                allowsTriggerlessVowelTransposition: usesRomajiInputTable,
                isSuggest: is_suggest)
            if !variants.isEmpty {
                var correctionOptions = TypoCorrector.correctionOptions(from: options)
                correctionOptions.N_best = 1
                var evaluated: [(candidate: Candidate, text: ComposingText, source: ComposingText, reading: String, editCount: Int, kind: TypoCorrector.EditKind, adjustedValue: Double)] = []
                let evaluationStartedAt = typoClock()
                // 訂正案ごとに専用セッションを遅延確保する
                // 同じ接続での再変換では確保済みのセッションを再利用し、主変換とは別のラティスを保つ
                for (index, variant) in variants.enumerated() {
                    // 訂正案の数は入力の長さとトリガーの数に応じて増えるため、打鍵時は評価に使う時間も予算で打ち切る
                    if appliesTypoTimeBudget && typoClock() - evaluationStartedAt >= typoEvaluationBudget {
                        // 予算による打ち切りを記録する
                        typoBudgetCut = true
                        break
                    }
                    while typoCorrectionSessionIDs.count <= index {
                        let id = converter.createSession()
                        typoCorrectionSessionIDs.append(id)
                        shared.registerConversionSession(id)
                    }
                    let variantText = keptNames?.restoringNames(in: variant.composingText, as: .surface)
                        ?? variant.composingText
                    let result = try? converter.withSession(typoCorrectionSessionIDs[index]) {
                        // 誤字訂正のAKKC呼び出しをaux_の枠へ積む
                        PerfProbe.akkcCall(.aux) {
                            converter.requestCandidates(variantText, options: correctionOptions)
                        }
                    }
                    if let candidate = result.flatMap({ TypoCorrector.bestExactMatch(in: $0.mainResults, readingLength: variant.reading.count) }) {
                        evaluated.append((
                            candidate, variantText, variant.composingText, variant.reading, variant.editCount, variant.edit.kind,
                            Double(candidate.value)
                                - TypoCorrector.penalty(
                                    editCount: variant.editCount, kind: variant.edit.kind, isSuggest: is_suggest)))
                    }
                }
                // 訂正案は常にニューラル変換なしで評価するため、基準値も同じ条件で測る必要がある
                // ニューラル変換が無効な主変換の結果はそのまま使えるが、有効な場合は専用セッションで元の読みを評価する
                let baselineValue: Double?
                if evaluated.isEmpty {
                    baselineValue = nil
                } else if case .off = options.zenzaiMode {
                    baselineValue = TypoCorrector.bestExactMatch(
                        in: converted.mainResults, readingLength: requestReadingLength
                    ).map { Double($0.value) }
                } else if appliesTypoTimeBudget && typoClock() - evaluationStartedAt >= typoEvaluationBudget {
                    // 予算による打ち切りを記録する
                    typoBudgetCut = true
                    // 打鍵時に評価の予算を使い切った場合は、基準値のための変換を追加せず、訂正を出さない
                    baselineValue = nil
                } else {
                    if typoBaselineSessionID == nil {
                        let id = converter.createSession()
                        typoBaselineSessionID = id
                        shared.registerConversionSession(id)
                    }
                    // 名前を含む読みと、名前を含まない訂正案を比べる場合は、名前を辞書にある語に置き換える
                    let baselineText = keptNames != nil
                        ? requestText
                        : nameConversion.map { $0.restoringNames(in: $0.typoCorrectionInput, as: .dictionaryWord) } ?? requestText
                    baselineValue = typoBaselineSessionID.flatMap { id in
                        (try? converter.withSession(id) {
                            // 誤字訂正の基準のAKKC呼び出しをaux_の枠へ積む
                            PerfProbe.akkcCall(.aux) {
                                converter.requestCandidates(baselineText, options: correctionOptions)
                            }
                        }).flatMap {
                            TypoCorrector.bestExactMatch(in: $0.mainResults, readingLength: baselineText.convertTarget.count)
                        }
                            .map { Double($0.value) }
                    }
                }
                // 基準を上回る訂正案を、スコアの高い順に最大 maxVariants 件まで先頭候補の直後へ並べる
                // (mちがえる の「間違える」と「見違える」のように、読みの異なる訂正案はどれも利用者の意図になり得るため)
                // 母音補完は1箇所で5通りを評価するため、表示件数は評価数ではなくここで制限する
                let offered = baselineValue.map { baselineValue in
                    evaluated
                        .filter {
                            TypoCorrector.shouldOffer(
                                variantValue: Double($0.candidate.value), baselineValue: baselineValue,
                                editCount: $0.editCount, kind: $0.kind, isSuggest: is_suggest)
                        }
                        .sorted { $0.adjustedValue > $1.adjustedValue }
                        .prefix(TypoCorrector.maxVariants)
                } ?? []
                // 完全な訂正 (読みにトリガーが残らないもの) が1つでも提示されるなら、まだトリガーが残る部分的な訂正は落とす
                // 例: ちゃゃゃっっっと では ちゃっと が完全な訂正であり、ゃゃ が残る部分的な縮約は劣る
                let preferred = TypoCorrector.competitive(
                    TypoCorrector.preferringComplete(
                        Array(offered),
                        allowsTrailingRomaji: allowsTrailingRomaji,
                        reading: { $0.reading }),
                    adjustedValue: { $0.adjustedValue })
                // 訂正した読みに英字の名前がある場合は、名前の変換と日本語の変換を、文脈に合う方から並べる
                // 打鍵時に評価の予算を使い切った場合と、候補を固定している場合は、名前を選び直さない
                var corrections: [(candidate: Candidate, reading: String, containsName: Bool)] = []
                for (index, correction) in preferred.enumerated() where corrections.count < TypoCorrector.maxVariants {
                    if canConvertRomanNames, !isPinned,
                        !(appliesTypoTimeBudget && typoClock() - evaluationStartedAt >= typoEvaluationBudget)
                    {
                        let typed = keptNames?.restoringNames(in: correction.source, as: .typed) ?? correction.source
                        let candidates = correctedNameCandidates(
                            for: typed, evaluated: (correction.text, correction.candidate),
                            zenzaiSnapshot: zenzaiSnapshot, options: options)
                        if !candidates.isEmpty {
                            // 2番目以降の訂正は、ほかの訂正を押し出さないように、文脈に合う方のみを出す
                            corrections += candidates.prefix(index == 0 ? candidates.count : 1)
                                .map { ($0.candidate, typed.convertTarget, $0.containsName) }
                            continue
                        }
                    }
                    corrections.append((correction.candidate, correction.reading, keptNames != nil))
                }
                var insertionIndex = min(1, clientCandidates.count)
                for correction in corrections.prefix(TypoCorrector.maxVariants)
                where !fullReadingAppendedTexts.contains(correction.candidate.text) {
                    let needsPushout = is_suggest && clientCandidates.count >= N_best
                    let hasPushable = !needsPushout
                        || clientCandidates.indices.contains {
                            Int32($0) != candidatesResult.liveTextIndex && !clientCandidates[$0].isTypoCorrection
                        }
                    guard hasPushable else { break }
                    appendedTexts.insert(correction.candidate.text)
                    fullReadingAppendedTexts.insert(correction.candidate.text)
                    var client = Hazkey_Commands_CandidatesResult.Candidate()
                    client.text = correction.candidate.text
                    client.subHiragana = String(fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                    client.isTypoCorrection = true
                    clientCandidates.insert(client, at: insertionIndex)
                    serverCandidates.insert(.fromTypoCorrection(
                        candidate: correction.candidate, correctedReading: katakanaNormalized(correction.reading),
                        originalPrefixCount: copiedComposingText.convertTarget.count,
                        containsName: correction.containsName), at: insertionIndex)
                    // 英字の名前を含む変換は学習しないため、注釈の読みを空にして位置だけを対応させる
                    let learnedReading = correction.containsName ? "" : katakanaNormalized(correction.reading)
                    annotationReadings.insert(CandidateLearningReadings(prefixReading: learnedReading, fullRuby: learnedReading), at: insertionIndex)
                    if Int32(insertionIndex) <= candidatesResult.liveTextIndex { candidatesResult.liveTextIndex += 1 }
                    insertionIndex += 1
                    // サジェストは候補数に上限があるため、挿入で押し出された末尾の非訂正・非ライブ候補を除去して上限を保つ
                    if needsPushout,
                        let removalIndex = clientCandidates.indices.reversed().first(where: {
                            !clientCandidates[$0].isTypoCorrection && Int32($0) != candidatesResult.liveTextIndex
                        })
                    {
                        clientCandidates.remove(at: removalIndex)
                        serverCandidates.remove(at: removalIndex)
                        annotationReadings.remove(at: removalIndex)
                        if Int32(removalIndex) < candidatesResult.liveTextIndex { candidatesResult.liveTextIndex -= 1 }
                        if removalIndex < insertionIndex { insertionIndex -= 1 }
                    }
                }
            }
        }
        // 予算で打ち切った要求を1回のみ数える
        if typoBudgetCut {
            perfProbe?.addCount("typo_budget_cut_count")
        }
        if let perfProbe, let typoStartedAt {
            perfProbe.addStage(
                "typo_correction_ms", milliseconds: perfProbe.elapsedMilliseconds(since: typoStartedAt))
        }

        // ここで削除可能の注釈を付ける
        // 変換候補は全て出力済みであり、以下の注入処理は任意の位置にエントリを挿入して、annotationReadingsとの位置対応を崩すため
        // 学習の注釈の区間を[learning_annotation_ms]へ積む
        let annotationStartedAt = perfProbe?.now()
        annotateLearningEntries(readings: annotationReadings, into: &clientCandidates)
        if let perfProbe, let annotationStartedAt {
            perfProbe.addStage(
                "learning_annotation_ms",
                milliseconds: perfProbe.elapsedMilliseconds(since: annotationStartedAt))
        }

        // 特殊候補の注入と並び替えの区間を[special_candidates_ms]へ積む
        let specialCandidatesStartedAt = perfProbe?.now()

        // === Emoji 17.0 直接候補の注入 ===
        // extended_emoji設定が有効な通常変換 (is_suggest == false) のみ
        // ここでは末尾に追加し、記号の繰り上げの後に最初の部分読み候補の直前へ移す
        // appendedTextsと文字列完全一致で重複排除し、liveText/liveTextIndexは変更せず、学習注釈も付けない
        // テキストはバイト列のまま保持する
        if !is_suggest, serverConfig.currentProfile.extendedEmojiEffective,
            let emojiProvider
        {
            let emojiItems = emojiProvider.emojiCandidates(for: hiraganaPreedit)
            if !emojiItems.isEmpty {
                for item in emojiItems {
                    guard !appendedTexts.contains(item.text) else { continue }
                    appendedTexts.insert(item.text)
                    // 絵文字辞書は読み全体の完全一致で引くため、カーソルまでの読み全体を消費する
                    // 正規化したクエリの文字数は元の読みとずれることがあるため、元の読みの文字数を使う
                    // 長さはかなの文字数のため、キー入力の要素数 (ローマ字入力では一致しない) ではなく表層の文字数で確定する
                    let remaining = String(fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                    var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                    clientCandidate.text = item.text
                    clientCandidate.subHiragana = remaining
                    serverCandidates.append(
                        .fromEmoji(
                            word: item.text, composingCount: .surfaceCount(hiraganaPreeditLen)))
                    clientCandidates.append(clientCandidate)
                }
            }
        }

        // === 相対日付候補の注入 (後処理) ===
        // 組成中のひらがなが相対日付トリガーワード (きょう、きのう等) に完全一致し、かつ変換エンジンが漢字表現 (今日、昨日等) を返した場合、
        // 書式化した日付文字列 (yyyy年M月d日、yyyy-MM-ddなど) を注入する
        // completePrefixとのindex対応のためserverCandidatesに、wireシリアライズのためclientCandidatesにも、漢字表現の直後に候補を挿入する
        // ライブ変換の候補より前に挿入した場合は、liveTextIndexを挿入した件数だけずらす
        //
        // フォールバック (synthesizeKanjiWhenMissing):
        // 変換エンジンが漢字アンカーを出さず (例: さきおとつい → 一昨昨日がない)、トリガーが明示的に有効化している場合は、合成アンカーと日付文字列を両リストの末尾に追加する
        // 挿入は行わず、liveTextIndexも変更しない
        if serverConfig.currentProfile.useRelativeDateEffective {
            if let trigger = RelativeDateProvider.detectTrigger(
                composingHiragana: hiraganaPreedit)
            {
                // serverCandidates内の漢字表現のindexを検索する
                // 漢字形が存在する場合のみ注入して、「漢字表現が有る時だけ挿入」というユーザ設定に従う
                let kanjiIndex = serverCandidates.firstIndex(where: { dc in
                    switch dc {
                    case .fromConverter(let c): return c.text == trigger.kanji
                    case .fromUserDict(let word, _): return word == trigger.kanji
                    default: return false
                    }
                })
                // 完全一致の語と同じ表記で同じ読みを消費する日付は、二重に表示しない
                let dateSubHiragana = String(fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                let dateStrings = RelativeDateProvider.generateDateStrings(for: trigger)
                    .filter { dateStr in
                        !clientCandidates.contains {
                            $0.text == dateStr && $0.subHiragana == dateSubHiragana
                        }
                    }

                if let kanjiIndex = kanjiIndex {
                    // 通常経路: 変換エンジンのアンカーが見つかったため、漢字表現の直後に日付文字列を挿入する
                    var insertedCount = 0
                    for dateStr in dateStrings {
                        // サジェストモードでは、N_bestの上限を守る
                        guard canAppend(
                            isSuggest: is_suggest,
                            currentCount: serverCandidates.count,
                            limit: N_best
                        ) else { break }

                        var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                        clientCandidate.text = dateStr
                        // 日付候補はカーソルまでの読みだけを消費するため、subHiraganaは右側の残りpreeditとする
                        clientCandidate.subHiragana = String(
                            fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))

                        let insertAt = kanjiIndex + 1 + insertedCount
                        serverCandidates.insert(
                            .fromDateProvider(
                                word: dateStr, composingCount: .surfaceCount(hiraganaPreeditLen)),
                            at: insertAt)
                        clientCandidates.insert(clientCandidate, at: insertAt)
                        insertedCount += 1
                    }
                    if Int32(kanjiIndex + 1) <= candidatesResult.liveTextIndex {
                        candidatesResult.liveTextIndex += Int32(insertedCount)
                    }
                } else if trigger.synthesizeKanjiWhenMissing {
                    // フォールバック経路: 変換エンジンが漢字アンカーを返さず、このトリガーが合成を有効化している
                    // 合成アンカーと日付文字列を末尾に追加する
                    // liveTextIndexを変更せず、既存エントリより前にも挿入しない
                    //
                    // 上限はserverCandidates.countではなく、表示枠であるclientCandidates.countで確認する
                    // サジェストモードではlive候補がserverCandidatesにのみ存在して非表示の場合があり、serverCandidatesを使うと表示枠を誤って消費する
                    if canAppend(
                        isSuggest: is_suggest,
                        currentCount: clientCandidates.count,
                        limit: N_best
                    ) {
                        // 合成漢字アンカー (確定時は、fromDateProviderとして扱う)
                        var anchorClientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                        anchorClientCandidate.text = trigger.kanji
                        anchorClientCandidate.subHiragana = String(
                            fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                        serverCandidates.append(
                            .fromDateProvider(
                                word: trigger.kanji, composingCount: .surfaceCount(hiraganaPreeditLen)))
                        clientCandidates.append(anchorClientCandidate)

                        // 合成アンカーに続く日付文字列
                        for dateStr in dateStrings {
                            guard canAppend(
                                isSuggest: is_suggest,
                                currentCount: clientCandidates.count,
                                limit: N_best
                            ) else { break }

                            var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                            clientCandidate.text = dateStr
                            clientCandidate.subHiragana = String(
                                fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                            serverCandidates.append(
                                .fromDateProvider(
                                    word: dateStr, composingCount: .surfaceCount(hiraganaPreeditLen)))
                            clientCandidates.append(clientCandidate)
                        }
                    }
                }
            }
        }

        // === かな数字の特殊候補を注入 (後処理) ===
        // 変換エンジンは、"CIDData.数"により日本語数詞候補を識別する
        // エンジンが返すASCII十進候補を確定値とし、サーバ層ではその値を承認済みの字形群に対応付けるだけとする
        if !is_suggest && !KanaNumberProvider.isAsciiDecimal(hiraganaPreedit) {
            let numberAnchorIndices = serverCandidates.indices.filter { idx in
                guard case .fromConverter(let c) = serverCandidates[idx] else { return false }
                return c.rubyCount == hiraganaPreeditLen
                    && c.data.contains { $0.lcid == CIDData.数.cid && $0.rcid == CIDData.数.cid }
            }
            // 完全一致の語が同じ表記の数字を先に表示していると変換エンジンの候補は重複として除かれるため、
            // 表示候補にアンカーが無い場合は変換エンジンの結果で数値を判定し、同じ表記の表示候補の直後へ挿入する
            let decimalAnchor = numberAnchorIndices.compactMap { idx -> (index: Int, digits: String)? in
                guard case .fromConverter(let c) = serverCandidates[idx] else { return nil }
                guard KanaNumberProvider.isAsciiDecimal(c.text) else { return nil }
                return (idx, c.text)
            }.first ?? converted.mainResults.lazy.compactMap { c -> (index: Int, digits: String)? in
                guard c.rubyCount == hiraganaPreeditLen,
                    c.data.contains(where: { $0.lcid == CIDData.数.cid && $0.rcid == CIDData.数.cid }),
                    KanaNumberProvider.isAsciiDecimal(c.text),
                    let idx = serverCandidates.firstIndex(where: { $0.surfaceText == c.text })
                else { return nil }
                return (idx, c.text)
            }.first

            if let decimalAnchor {
                let existingTexts = Set(clientCandidates.map(\.text))
                let generatedTexts = KanaNumberProvider.generateCandidates(
                    forDecimalDigits: decimalAnchor.digits)
                    .filter { !existingTexts.contains($0) }
                if !generatedTexts.isEmpty
                    && canAppend(
                        isSuggest: is_suggest, currentCount: serverCandidates.count, limit: N_best)
                {
                    let insertAt = decimalAnchor.index + 1
                    for (offset, text) in generatedTexts.enumerated() {
                        var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                        clientCandidate.text = text
                        clientCandidate.subHiragana = String(
                            fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                        serverCandidates.insert(
                            .fromKanaNumberProvider(
                                word: text, composingCount: .surfaceCount(hiraganaPreeditLen)),
                            at: insertAt + offset)
                        clientCandidates.insert(clientCandidate, at: insertAt + offset)
                    }

                    if Int32(insertAt) <= candidatesResult.liveTextIndex {
                        candidatesResult.liveTextIndex += Int32(generatedTexts.count)
                    }
                }
            }
        }

        // === 郵便番号の住所候補を注入 (後処理) ===
        // 郵便番号変換が有効な通常変換 (is_suggest == false) で、カーソルまでの読み全体が郵便番号の形の場合のみ
        // 先頭候補の直後に、住所 (最大maxAddressCandidates件、データの出現順)・番号付きの先頭住所・〒付きの先頭住所の順で挿入する
        // 学習の注釈は付け終えているため、注釈の読みのリストは伸ばさない
        if !is_suggest, serverConfig.currentProfile.usePostalCodeConversionEffective,
            let postalCodeProvider = shared.postalCodeProvider,
            let postalKey = PostalCodeProvider.normalize(hiraganaPreedit)
        {
            let addresses = Array(
                postalCodeProvider.addresses(forKey: postalKey)
                    .prefix(PostalCodeProvider.maxAddressCandidates))
            if let firstAddress = addresses.first {
                let formattedCode = "\(postalKey.prefix(3))-\(postalKey.dropFirst(3))"
                let postalTexts =
                    addresses + [
                        "\(formattedCode)\u{3000}\(firstAddress)",
                        "\u{3012}\(formattedCode)\u{3000}\(firstAddress)",
                    ]
                let insertAt = min(1, clientCandidates.count)
                var adoptedCount = 0
                for text in postalTexts where !appendedTexts.contains(text) {
                    appendedTexts.insert(text)
                    var clientCandidate = Hazkey_Commands_CandidatesResult.Candidate()
                    clientCandidate.text = text
                    clientCandidate.subHiragana = String(
                        fullHiraganaPreedit.dropFirst(hiraganaPreeditLen))
                    serverCandidates.insert(
                        .fromPostalCode(word: text, composingCount: .surfaceCount(hiraganaPreeditLen)),
                        at: insertAt + adoptedCount)
                    clientCandidates.insert(clientCandidate, at: insertAt + adoptedCount)
                    adoptedCount += 1
                }
                if adoptedCount > 0 && Int32(insertAt) <= candidatesResult.liveTextIndex {
                    candidatesResult.liveTextIndex += Int32(adoptedCount)
                }
            }
        }

        // === 記号候補の繰り上げと補助記号辞書の候補 (後処理) ===
        // 記号変換が有効な通常変換 (is_suggest == false) で、カーソルまでの読みが2文字以上かつ直接入力を含まない場合のみ
        // 全ての注入を終えた最終候補列を1回だけ並べ替えるため、誤字訂正の基準値・liveText・相対日付のアンカー探索は従来の候補列のまま動く
        // 先頭3件・liveTextIndexの候補・先頭の誤字訂正候補群は動かさない
        // 直接入力の判定はカーソルまでのコピーではなく組成全体で行う
        // (カーソルより後ろに直接入力がある場合、コピーだけでは見落とすため)
        if !is_suggest, serverConfig.currentProfile.symbolConversionEffective,
            hiraganaPreeditLen >= 2,
            !composingText.value.input.contains(where: { $0.inputStyle == .direct })
        {
            // 補助記号辞書が無い場合と読みが辞書に無い場合は、Bティアとしてコンバータ由来の記号だけを繰り上げる
            let entry = shared.symbolDictionary?.entry(forReading: hiraganaPreedit)
            let promoted = SymbolCandidatePromotion.apply(
                clientCandidates: clientCandidates,
                serverCandidates: serverCandidates,
                liveTextIndex: candidatesResult.liveTextIndex,
                readingLength: hiraganaPreeditLen,
                remainingReading: String(fullHiraganaPreedit.dropFirst(hiraganaPreeditLen)),
                pageSize: Int(serverConfig.currentProfile.numCandidatesPerPage),
                tier: entry?.tier ?? .b,
                dictionarySymbols: entry?.symbols ?? [])
            clientCandidates = promoted.clientCandidates
            serverCandidates = promoted.serverCandidates
            candidatesResult.liveTextIndex = promoted.liveTextIndex
        }

        // === 絵文字を最初の部分読み候補の直前へ移す (後処理) ===
        // 記号の繰り上げの後に行うため、絵文字は補助記号辞書の残りの記号の後ろになる
        if !is_suggest {
            (clientCandidates, serverCandidates) = CandidatePlacement.moveEmojiBeforePartialReadings(
                clientCandidates: clientCandidates,
                serverCandidates: serverCandidates,
                liveTextIndex: candidatesResult.liveTextIndex,
                readingLength: hiraganaPreeditLen)
        }
        if let perfProbe, let specialCandidatesStartedAt {
            perfProbe.addStage(
                "special_candidates_ms",
                milliseconds: perfProbe.elapsedMilliseconds(since: specialCandidatesStartedAt))
        }

        if let hiddenLiveCandidate {
            candidatesResult.liveTextIndex = Int32(serverCandidates.count)
            serverCandidates.append(hiddenLiveCandidate)
        }

        candidatesResult.candidates = clientCandidates

        // 確定取消の復帰直後はauto_convert_min_charsを1回だけ迂回して、ライブ変換の表示を戻す
        // 固定中は、固定した表記が見えるように常に迂回する
        let bypassAutoConvertMinChars =
            is_suggest
            && restoreLiveConversionComposition != nil
            && restoreLiveConversionComposition == composingText.value.convertTarget
        restoreLiveConversionComposition = nil

        if serverConfig.currentProfile.autoConvertMode
            == Hazkey_Config_Profile.AutoConvertMode.autoConvertForMultipleChars
        {
            let minChars = serverConfig.currentProfile.autoConvertMinChars > 0
                ? Int(serverConfig.currentProfile.autoConvertMinChars) : 3
            if !bypassAutoConvertMinChars && !isPinned && requestReadingLength < minChars {
                candidatesResult.liveText = ""
                candidatesResult.liveTextIndex = -1
            }
        } else if serverConfig.currentProfile.autoConvertMode
            == Hazkey_Config_Profile.AutoConvertMode.autoConvertDisabled
        {
            candidatesResult.liveText = ""
            candidatesResult.liveTextIndex = -1
        }

        candidatesResult.pageSize = {
            if candidatesResult.candidates.isEmpty {
                return 0
            } else if is_suggest
                && serverConfig.currentProfile.suggestionListMode
                    == Hazkey_Config_Profile.SuggestionListMode.suggestionListDisabled
            {
                return 0
            } else if is_suggest {
                return serverConfig.currentProfile.numSuggestions
            } else {
                return serverConfig.currentProfile.numCandidatesPerPage
            }
        }()

        return (candidatesResult, serverCandidates)
    }

    /// 先行追加済みの候補から、表記と読み消費量の両方が全読み一致するliveTextIndexを探す
    ///
    /// - Parameters:
    ///   - serverCandidates: 検索する候補リスト
    ///   - text: 比較する候補の表記
    ///   - readingLength: 比較する読みの消費量
    ///   - nameConversionCount: 英字の名前を置き換えて変換した場合の、読み全体の消費数
    /// - Returns: 一致する候補の位置 (見つからない場合はnil)
    /// - Note: 表記はUTF-8バイト列で比較するため、正準等価でもバイト列が異なる場合は一致しない
    static func matchingFullReadingLiveIndex(
        in serverCandidates: [DisplayedCandidate],
        text: String,
        readingLength: Int,
        nameConversionCount: ComposingCount? = nil
    ) -> Int? {
        serverCandidates.firstIndex { entry in
            guard entry.surfaceText.utf8.elementsEqual(text.utf8) else { return false }
            return switch entry {
            case .fromConverter(let kept): kept.rubyCount == readingLength
            case .fromNameConversion(_, let composingCount, _): composingCount == nameConversionCount
            default: false
            }
        }
    }

    /// 作成した候補リストを記録し、サジェストではライブ変換の候補の位置も記録する
    ///
    /// - Parameters:
    ///   - serverCandidates: makeCandidatesResultが返したサーバ側の候補リスト
    ///   - result: 同じ呼び出しで返った候補結果
    private func storeCandidates(
        _ serverCandidates: [DisplayedCandidate], from result: Hazkey_Commands_CandidatesResult
    ) {
        currentCandidateList = serverCandidates
        if currentCandidateListIsSuggest, result.liveTextIndex >= 0 {
            currentLiveCandidateIndex = Int(result.liveTextIndex)
        }
    }

    // TODO: エラーメッセージを返す

    /// 候補リストを生成して返して、確定等のためにサーバ側の候補リストを記録する
    ///
    /// 変換の場合は、先に組成テキストの末尾へ組成の区切りを挿入する
    ///
    /// - Parameter is_suggest: サジェストの場合はtrue、変換の場合はfalse
    /// - Returns: 候補結果を含むレスポンス
    func getCandidates(is_suggest: Bool) -> Hazkey_ResponseEnvelope {
        settlePendingCommit()
        if !is_suggest {
            // 表示中のライブ変換の候補を訂正前の候補にする (末尾の[n]を補う場合は読みが変わるため、変換後に覚える)
            if currentLiveCandidateIndex != nil, trailingNResolvedReading(of: composingText.value) == nil {
                rememberNagamochiOriginal()
            }
            if let failure = ensureCompositionSeparatorForConversion() { return failure }
        }
        let (candidatesResult, serverCandidates) = makeCandidatesResult(
            is_suggest: is_suggest, appliesTypoTimeBudget: is_suggest)
        storeCandidates(serverCandidates, from: candidatesResult)
        if !is_suggest { rememberNagamochiOriginal() }

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.candidates = candidatesResult
        }
    }

    /// 候補について、学習データを削除し、候補リストを作り直す
    ///
    /// 読みと表記が同じであれば、品詞ID (CID) だけが異なる学習エントリも全て削除する
    ///
    /// 削除可能の注釈と同じ規則で照合するため、削除可能と表示された候補は必ず削除できる
    ///
    /// 誤字の訂正候補も変換エンジン候補と同じく学習データを持てるため、訂正後の読みで照合して削除する
    ///
    /// 候補リストは削除前と同じモード (サジェストまたは変換) で作り直す
    ///
    /// - Parameter candidateIndex: 候補リスト内の対象候補の位置
    /// - Returns: 削除件数と作り直した候補リストを含むレスポンス
    /// - Note: 絵文字等の注入候補や未学習の候補は学習データを持たないため、削除件数は0になる (候補リストは作り直さない)
    /// - Important: 変換エンジンの学習削除は直ちにディスクへ反映され、作り直した候補リストにも削除が反映される
    func deleteCandidateLearningData(candidateIndex: Int) -> Hazkey_ResponseEnvelope {
        if let failure = staleCandidateFailure() { return failure }
        // 範囲を先に確認する
        // Swiftの配列添字は範囲外でトラップするため、不正なクライアント添字でサーバをクラッシュさせない
        guard let list = currentCandidateList, list.indices.contains(candidateIndex) else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Candidate index \(candidateIndex) not found."
            }
        }
        // 学習エントリを持てるのは変換エンジン候補のみ
        // レガシーユーザ辞書/日付/かな数字/絵文字注入候補には学習データがないため、エラーではなく「削除なし」として返す
        let candidate: Candidate
        let candidateReadings: CandidateLearningReadings
        switch list[candidateIndex] {
        case .fromConverter(let value):
            candidate = value
            let fullHiraganaPreedit = composingText.value.toHiragana()
            let requestHiraganaPreeditLen = candidateRequestText(is_suggest: currentCandidateListIsSuggest).toHiragana().count
            candidateReadings = candidate.learningReadings(
                truncatedTo: String(fullHiraganaPreedit.prefix(min(candidate.rubyCount, requestHiraganaPreeditLen))))
        case .fromTypoCorrection(let value, let reading, _, false):
            candidate = value
            candidateReadings = CandidateLearningReadings(prefixReading: reading, fullRuby: reading)
        default:
            return Hazkey_ResponseEnvelope.with {
                $0.status = .success
                $0.deleteCandidateLearningDataResult = Hazkey_Commands_DeleteCandidateLearningDataResult.with {
                    $0.deletedCount = 0
                }
            }
        }

        // CID違いをまたいで一致するものを全て削除する
        // 一致なし (未学習) は、正常な「削除なし」の結果であり、エラーではない
        // 利用者が削除を求めた語は、学習の有無にかかわらず、同じ文脈でも保護しない
        let readings = [candidateReadings.prefixReading, candidateReadings.fullRuby]
        // 訂正履歴は、候補の全体と候補の各単語のどれかを含む訂正を消す
        let surfaces = (readings + [candidate.data.map(\.ruby).joined()]).map { (reading: $0, word: candidate.text) }
            + candidate.data.map { (reading: $0.ruby, word: $0.word) }
        let deletedCount: UInt32
        do {
            deletedCount = try shared.forgetLearning(
                of: [(readings: readings, word: candidate.text)], unprotecting: surfaces)
        } catch {
            hazkeyLog("Failed to forget learning entries: \(error)")
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Failed to forget learning entries: \(error)"
            }
        }

        // 訂正履歴は学習データが無くても消すため、件数が0でも候補リストを作り直す
        // 削除前と同じモードで候補リストを再構築する
        let (candidatesResult, serverCandidates) = makeCandidatesResult(
            is_suggest: currentCandidateListIsSuggest,
            appliesTypoTimeBudget: currentCandidateListIsSuggest)
        storeCandidates(serverCandidates, from: candidatesResult)

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.deleteCandidateLearningDataResult = Hazkey_Commands_DeleteCandidateLearningDataResult.with {
                $0.deletedCount = deletedCount
                $0.candidates = candidatesResult
                $0.hiragana = composingText.value.toHiragana()
            }
        }
    }

}

/// 変換候補から学習メモリの照会に使う読みを導く拡張
extension Candidate {
    /// 候補が学習メモリに保存されうる2種類の読みを返す
    ///
    /// 注釈と学習削除でこのメソッドだけを使うため、削除可能と表示された候補は必ず削除できる
    ///
    /// - Parameter typedPrefix: 候補の位置まで切り詰めた入力のひらがな読み
    /// - Returns: カタカナに正規化した切り詰めた読みと候補全体の読み
    func learningReadings(truncatedTo typedPrefix: String) -> CandidateLearningReadings {
        CandidateLearningReadings(
            prefixReading: katakanaNormalized(typedPrefix),
            fullRuby: katakanaNormalized(data.map(\.ruby).joined()))
    }
}

/// 未設定の項目を既定値で補ったプロファイル設定の有効値
extension Hazkey_Config_Profile {
    /// [ユーザ辞書を使用]の有効値
    ///
    /// 既存の動作を維持するため、古い設定ファイルや未設定の場合はtrueになる
    var useUserDictionaryEffective: Bool {
        hasUseUserDictionary ? useUserDictionary : true
    }

    /// [相対日付]候補の有効値
    ///
    /// 既存の動作を維持するため、古い設定ファイルや未設定の場合はtrueになる
    var useRelativeDateEffective: Bool {
        let mode = specialConversionMode
        return mode.hasRelativeDate ? mode.relativeDate : true
    }
}
