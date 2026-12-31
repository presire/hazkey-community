import CHazkeyLinux
import Foundation
import Glibc
import KanaKanjiConverterModule
import SwiftProtobuf

/// ユーザ定義キーマップTSVのサイズ上限である
///
/// - Note: 上限は1[MB]であり、上限を超えたファイルは無視される
let KEYMAP_FILE_SIZE_LIMIT = 1024 * 1024
/// ユーザ定義入力テーブルTSVのサイズ上限である
///
/// - Note: 上限は1[MB]であり、上限を超えたファイルは無視される
let TABLE_FILE_SIZE_LIMIT = 1024 * 1024
/// 入力テーブルのキー列のUTF-8バイト数の上限である
///
/// キー要素数に比例する[TrieNode.add]の再帰深度を、解析前の検査で制限する
let TABLE_KEY_COLUMN_BYTE_LIMIT = 1024
/// 入力テーブルの値列のUTF-8バイト数の上限である
///
/// [parseValue]は閉じられていない[{]ごとに[}]を探して残りの列を走査するため、最悪時の二乗時間の処理を制限する
let TABLE_VALUE_COLUMN_BYTE_LIMIT = 1024

/// 入力テーブルの列サイズ検証で検出したエラーを表す
///
/// 変換エンジンへ内容を渡す前に、キー列と値列のUTF-8バイト数を検査する
enum InputTableValidationError: LocalizedError, Equatable {
    /// キー列が[TABLE_KEY_COLUMN_BYTE_LIMIT]を超えた行番号とバイト数を示す
    case keyColumnTooLong(line: Int, bytes: Int)
    /// 値列が[TABLE_VALUE_COLUMN_BYTE_LIMIT]を超えた行番号とバイト数を示す
    case valueColumnTooLong(line: Int, bytes: Int)

    /// 上限を超えた列の種類・行番号・バイト数を含むエラーメッセージ
    var errorDescription: String? {
        switch self {
        case .keyColumnTooLong(let line, let bytes):
            return "Input table key on line \(line) is \(bytes) bytes; limit is \(TABLE_KEY_COLUMN_BYTE_LIMIT) bytes."
        case .valueColumnTooLong(let line, let bytes):
            return "Input table value on line \(line) is \(bytes) bytes; limit is \(TABLE_VALUE_COLUMN_BYTE_LIMIT) bytes."
        }
    }
}

/// 設定の検証と書き込みに関するエラーを表す
///
/// LocalizedErrorに準拠し、errorDescriptionで利用者向けメッセージを返す
enum ConfigError: LocalizedError {
    /// 設定JSONの最上位が配列でない場合を示す
    case invalidJSONTopLevel
    /// 設定JSONの配列要素がオブジェクトでない場合を示す
    ///
    /// - Parameter index: オブジェクトでなかった要素の位置
    case invalidJSONProfile(index: Int)
    /// プロファイルが空の場合を示す
    case emptyProfiles
    /// 未知のenum値が含まれる場合を示す
    ///
    /// - Parameters:
    ///   - field: 検証対象のフィールド名
    ///   - rawValue: 認識できなかった整数値
    case unrecognizedEnum(field: String, rawValue: Int)
    /// 数値が許容範囲外の場合を示す
    ///
    /// - Parameters:
    ///   - field: 検証対象のフィールド名
    ///   - value: 検出した値
    ///   - range: 許容範囲
    case valueOutOfRange(field: String, value: Int32, range: ClosedRange<Int32>)
    /// 保留中の学習データの保存に失敗した場合を示す
    ///
    /// 設定は変更されず、何も書き込まない
    case learningCommitFailed(String)
    /// 保存するconfig.jsonが読み込み時の上限以上になる場合を示す
    ///
    /// 保存すると次回起動時に読み込めず既定設定へ戻るため、設定は変更せず何も書き込まない
    ///
    /// - Parameters:
    ///   - size: 生成したJSONのバイト数
    ///   - limit: 読み込み時の上限 (この値未満)
    case configTooLarge(size: Int, limit: Int)

    /// 利用者向けのエラーメッセージを返す
    ///
    /// - Returns: 原因を説明するメッセージ
    var errorDescription: String? {
        switch self {
        case .invalidJSONTopLevel:
            return "Config JSON must be an array of profiles."
        case .invalidJSONProfile(let index):
            return "Config JSON profile at index \(index) must be an object."
        case .emptyProfiles:
            return "At least one configuration profile is required."
        case .unrecognizedEnum(let field, let rawValue):
            return "Invalid \(field) enum value: \(rawValue)."
        case .valueOutOfRange(let field, let value, let range):
            return "Invalid \(field) value \(value); expected \(range.lowerBound)...\(range.upperBound)."
        case .learningCommitFailed(let message):
            return
                "Failed to persist the pending learning data of the active profile; "
                + "the configuration was not changed. \(message)"
        case .configTooLarge(let size, let limit):
            return
                "The configuration is too large to save (\(size) bytes; must be less than \(limit) bytes); "
                + "the configuration was not changed."
        }
    }
}

/// 組み込みキーマップの一覧である
///
/// isBuiltIn付きの名前列であり、利用可能なキーマップの基礎になる
let builtInKeymaps = [
    "JIS Kana",
    "Japanese Symbol",
    "Fullwidth Period",
    "Fullwidth Comma",
    "Fullwidth Symbol",
    "Fullwidth Number",
    "Fullwidth Space",
    "Fullwidth Basic Symbol",
    "Fullwidth Quotation",
    "Typographic Quotation",
    "Japanese Bracket",
    "Fullwidth Bracket",
    "Halfwidth Bracket",
    "JIS Kana Fullwidth Period",
    "JIS Kana Fullwidth Comma",
].map { name in
    Hazkey_Config_Keymap.with {
        $0.name = name
        $0.isBuiltIn = true
        $0.filename = name
    }
}

/// 組み込み入力テーブルの一覧である
///
/// isBuiltIn付きの名前列であり、利用可能な入力テーブルの基礎になる
let builtInInputTables = [
    "Romaji",
    "Kana",
].map { name in
    Hazkey_Config_InputTable.with {
        $0.name = name
        $0.isBuiltIn = true
        $0.filename = name
    }
}

/// サーバ設定を保持して、読み込みと保存と派生値を担う
///
/// 保存済みプロファイルと現在のプロファイル、辞書パス、ニューラル変換の状態を持つ
class HazkeyServerConfig {
    /// 保存済みプロファイルの一覧である
    ///
    /// [0]が現在のプロファイルを指す
    var profiles: [Hazkey_Config_Profile]
    /// 現在のプロファイルである
    ///
    /// profilesの先頭と同期し、変換要求の生成に直接使われる
    var currentProfile: Hazkey_Config_Profile
    /// 設定のリビジョン番号である
    ///
    /// [set_config]が成功するたびに1を加算して、全てのレスポンスの[config_revision]に載せる
    ///
    /// フロントエンドはこの値の変化を検知して、キャッシュしているプロファイルを再読み込みする
    private(set) var configRevision: UInt64 = 0
    /// システム辞書のディレクトリである
    let dictionaryPath: URL
    /// 住所辞書 (補助LOUDS辞書) のディレクトリである
    ///
    /// 未配備の場合はnilになる
    let addressDictionaryPath: URL?
    /// 工学辞書 (補助LOUDS辞書) のディレクトリである
    ///
    /// 未配備の場合はnilになる
    let engineeringDictionaryPath: URL?
    /// 郵便番号辞書 (postal_codes.tsv) のファイルパスである
    ///
    /// 環境変数HAZKEY_POSTAL_CODE_DICTIONARYが設定されていればその値だけを使い、未設定ならシステム配備のPostalCode/postal_codes.tsvを使う
    ///
    /// - Note: 実在の確認は読み込み時 (PostalCodeProvider.init?(tsvURL:)) に行い、環境変数のパスが無くてもシステム配備へはフォールバックしない
    let postalCodeDictionaryPath: URL
    /// 補助記号辞書 (symbol_dictionary.tsv) のファイルパスである
    ///
    /// 環境変数HAZKEY_SYMBOL_DICTIONARYが設定されていればその値だけを使い、未設定ならシステム配備のSymbolDictionary/symbol_dictionary.tsvを使う
    ///
    /// - Note: 実在の確認は読み込み時 (SymbolDictionaryProvider.init?(tsvURL:)) に行い、環境変数のパスが無くてもシステム配備へはフォールバックしない
    let symbolDictionaryPath: URL
    /// 英字の名前の一覧 (names.tsv) のファイルパス
    ///
    /// 環境変数[HAZKEY_ROMAN_NAMES]が設定されている場合はその値のみを使用し、未設定の場合はシステム配備の[NameDictionary/names.tsv]を使用する
    let romanNameDictionaryPath: URL
    /// ニューラル変換が利用可能かどうかを示す
    ///
    /// バックエンドデバイスとモデルパスの両方が揃った場合に真になる
    var zenzaiAvailable: Bool
    /// 現在のプロファイルでニューラル変換を使用できるかどうか
    var isZenzaiUsable: Bool { zenzaiAvailable && currentProfile.zenzaiEnable }
    /// 有効なニューラル変換モデルのパスである
    ///
    /// モデルが見つからない場合はnilになる
    var zenzaiModelPath: URL?
    /// 利用可能なGGMLバックエンドデバイスの一覧である
    var ggmlBackendDevices: [GGMLBackendDevice]
    /// GPU安全確認プローブの結果である
    let backendProbeOutcome: BackendProbeOutcome?
    /// GPU推論中のクラッシュ記録により起動時に[CPU]へ切り替えたかどうかを示す
    ///
    /// 現在のプロファイルでGPUを選び直して保存するまで真を保つ
    private(set) var gpuCrashFallbackActive: Bool = false
    /// 起動時のGPUクラッシュ回復でメモリ上だけ[CPU]へ切り替えたが保存に失敗したかどうかを示す
    ///
    /// 次回の設定保存に成功するまで真を保ち、[getCurrentConfig()]はディスクではなくメモリ上のプロファイルを返す
    private var gpuCrashRecoveryUnsaved: Bool = false
    /// 設定の保存前に全接続の保留中確定を解決するフック
    ///
    /// サーバが設定の保存に先立って登録する
    ///
    /// - Note: テストでは任意の処理に差し替えられる
    var onBeforeSaveConfig: ((Hazkey_Config_Profile?) -> Void)?

    /// サーバ設定を初期化する
    ///
    /// 保存済み設定の読み込みと辞書パスの決定とニューラル変換状態の解決を行う
    ///
    /// - Note: 設定の読み込みに失敗した場合は既定プロファイルへ縮退する
    init() {
        do {
            profiles = try Self.loadConfig()
        } catch {
            hazkeyLog("Failed to load config: \(error)")
            NSLog("Loading default config...")
            profiles = [HazkeyServerConfig.genDefaultConfig()]
        }

        currentProfile = profiles.first ?? Self.genDefaultConfig()

        let fileManager = FileManager()

        // 辞書ディレクトリのパスを決める
        // 環境変数HAZKEY_DICTIONARYが実在するパスを指す場合はそれを使用して、無ければシステム配備のDictionaryを使用する
        dictionaryPath = {
            if let envPath = ProcessInfo.processInfo.environment["HAZKEY_DICTIONARY"],
                fileManager.fileExists(atPath: envPath)
            {
                return URL(filePath: envPath)
            } else {
                return URL(fileURLWithPath: systemResourcePath).appendingPathComponent(
                    "Dictionary", isDirectory: true)
            }
        }()

        // 住所辞書の配備は任意
        // 存在しなければnilを渡して、住所辞書なしの通常変換のみで動作する
        // 環境変数HAZKEY_ADDRESS_DICTIONARYが設定されていればその値だけを使用して、
        // そのパスが実在しなくてもシステム配備 (/usr/share/hazkey-community/AddressDictionary) へはフォールバックしない
        addressDictionaryPath = {
            let candidate: URL =
                if let envPath = ProcessInfo.processInfo.environment["HAZKEY_ADDRESS_DICTIONARY"] {
                    URL(filePath: envPath)
                } else {
                    URL(fileURLWithPath: systemResourcePath).appendingPathComponent(
                        "AddressDictionary", isDirectory: true)
                }
            return Self.existingDirectoryURL(candidate, fileManager: fileManager)
        }()

        // 工学辞書も住所辞書と同じ規則で決める
        // (環境変数はHAZKEY_ENGINEERING_DICTIONARY、システム配備は"/usr/share/hazkey-community/EngineeringDictionary")
        engineeringDictionaryPath = {
            let candidate: URL =
                if let envPath = ProcessInfo.processInfo.environment["HAZKEY_ENGINEERING_DICTIONARY"] {
                    URL(filePath: envPath)
                } else {
                    URL(fileURLWithPath: systemResourcePath).appendingPathComponent(
                        "EngineeringDictionary", isDirectory: true)
                }
            return Self.existingDirectoryURL(candidate, fileManager: fileManager)
        }()

        // 郵便番号辞書はディレクトリではなくファイルなので、存在確認は読み込み時に任せる
        // 環境変数HAZKEY_POSTAL_CODE_DICTIONARYが設定されていればその値だけを根拠にする
        postalCodeDictionaryPath =
            if let envPath = ProcessInfo.processInfo.environment["HAZKEY_POSTAL_CODE_DICTIONARY"] {
                URL(filePath: envPath)
            } else {
                URL(fileURLWithPath: systemResourcePath)
                    .appendingPathComponent("PostalCode", isDirectory: true)
                    .appendingPathComponent("postal_codes.tsv", isDirectory: false)
            }

        // 補助記号辞書も郵便番号辞書と同じ規則で、環境変数HAZKEY_SYMBOL_DICTIONARYが設定されていればその値だけを根拠にする
        symbolDictionaryPath =
            if let envPath = ProcessInfo.processInfo.environment["HAZKEY_SYMBOL_DICTIONARY"] {
                URL(filePath: envPath)
            } else {
                URL(fileURLWithPath: systemResourcePath)
                    .appendingPathComponent("SymbolDictionary", isDirectory: true)
                    .appendingPathComponent("symbol_dictionary.tsv", isDirectory: false)
            }

        romanNameDictionaryPath =
            if let envPath = ProcessInfo.processInfo.environment["HAZKEY_ROMAN_NAMES"] {
                URL(filePath: envPath)
            } else {
                URL(fileURLWithPath: systemResourcePath)
                    .appendingPathComponent("NameDictionary", isDirectory: true)
                    .appendingPathComponent("names.tsv", isDirectory: false)
            }

        self.zenzaiModelPath = nil
        self.zenzaiAvailable = false
        let backendLoad = loadZenzaiDevicesSafely()
        self.ggmlBackendDevices = backendLoad.devices
        self.backendProbeOutcome = backendLoad.probeOutcome
        zenzaiModelPath = resolveActiveZenzaiModelPath()
        self.zenzaiAvailable = (ggmlBackendDevices.count > 0) && (zenzaiModelPath != nil)
        recoverFromGPUCrashRecord()
    }

    /// 現在の設定を返す
    ///
    /// 保存済みプロファイルと利用可能なキーマップと入力テーブルとバックエンド情報を束ねる
    ///
    /// 起動時のGPUクラッシュ回復による保存が失敗している間は、ディスクではなくメモリ上のプロファイルを返す
    ///
    /// - Returns: CurrentConfigを含むレスポンスを返す
    /// - Note: 読み込みに失敗した場合は失敗応答を返す
    func getCurrentConfig() -> Hazkey_ResponseEnvelope {
        let profiles: [Hazkey_Config_Profile]
        if gpuCrashRecoveryUnsaved {
            profiles = self.profiles
        } else {
            do {
                profiles = try Self.loadConfig()
            } catch {
                return Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "\(error)"
                }
            }
        }

        let userKeymapDir = Self.getConfigDirectory().appendingPathComponent(
            "keymap", isDirectory: true
        )
        var keymaps = builtInKeymaps
        do {
            try FileManager.default.createDirectory(
                at: userKeymapDir, withIntermediateDirectories: true)
            let fileURLs = try FileManager.default.contentsOfDirectory(
                at: userKeymapDir,
                includingPropertiesForKeys: [.fileSizeKey],
                options: [.skipsHiddenFiles]
            )

            let keymapFiles = try fileURLs.filter { url in
                guard url.pathExtension.lowercased() == "tsv" else { return false }
                let attrs = try url.resourceValues(forKeys: [.fileSizeKey])
                if let size = attrs.fileSize {
                    return size < KEYMAP_FILE_SIZE_LIMIT
                }
                return false
            }

            for file in keymapFiles {
                keymaps.append(
                    Hazkey_Config_Keymap.with {
                        $0.name = file.deletingPathExtension().lastPathComponent
                        $0.isBuiltIn = false
                        $0.filename = file.lastPathComponent
                    })
            }
        } catch {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Failed to get user keymap files: \(error)"
            }
        }

        let userInputTableDir = Self.getConfigDirectory().appendingPathComponent(
            "table", isDirectory: true
        )
        var inputTables = builtInInputTables
        do {
            try FileManager.default.createDirectory(
                at: userInputTableDir, withIntermediateDirectories: true)
            let fileURLs = try FileManager.default.contentsOfDirectory(
                at: userInputTableDir,
                includingPropertiesForKeys: [.fileSizeKey],
                options: [.skipsHiddenFiles]
            )

            let inputTableFiles = try fileURLs.filter { url in
                guard url.pathExtension.lowercased() == "tsv" else { return false }
                let attrs = try url.resourceValues(forKeys: [.fileSizeKey])
                if let size = attrs.fileSize {
                    return size < TABLE_FILE_SIZE_LIMIT
                }
                return false
            }

            for file in inputTableFiles {
                inputTables.append(
                    Hazkey_Config_InputTable.with {
                        $0.name = file.deletingPathExtension().lastPathComponent
                        $0.isBuiltIn = false
                        $0.filename = file.lastPathComponent
                    })
            }
        } catch {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Failed to get user input table files: \(error)"
            }
        }

        var zenzaiDevices: [Hazkey_Config_BackendDevice] = []
        for devices in ggmlBackendDevices {
            zenzaiDevices.append(
                Hazkey_Config_BackendDevice.with {
                    $0.name = devices.name
                    $0.desc = devices.description
                }
            )
        }

        let currentConfig = Hazkey_Config_CurrentConfig.with {
            $0.fileHashes = []
            $0.zenzaiModelAvailable = zenzaiModelPath != nil
            $0.zenzaiModelPath = zenzaiModelPath?.path ?? ""
            $0.xdgConfigHomePath = Self.getConfigDirectory().path
            $0.availableKeymaps = keymaps
            $0.availableTables = inputTables
            $0.availableZenzaiBackendDevices = zenzaiDevices
            $0.zenzaiGpuProbeFallback = zenzaiGPUFallbackActive(backendProbeOutcome)
            $0.zenzaiGpuCrashFallback = gpuCrashFallbackActive
            $0.profiles = profiles
        }
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.currentConfig = currentConfig
        }
    }

    /// 新しい設定を検証して適用する
    ///
    /// 受信したプロファイルを正規化して検証して、保留中の学習を旧プロファイルへ確定してから書き込む
    ///
    /// 書き込み後に現設定を切り替えてリビジョンを加算して、モデルを再ウォームアップする
    ///
    /// - Parameters:
    ///   - hashes: ファイル検証用ハッシュ列
    ///   - profiles: 保存するプロファイル列
    ///   - state: 学習確定と再初期化に使う接続 (省略時は保存のみ行う)
    /// - Returns: 成功または失敗を示すレスポンスを返す
    /// - Note: ウォームアップの失敗は保存成功に影響せず、ログのみ残す
    func setCurrentConfig(
        _ hashes: [Hazkey_Config_FileHash],
        _ profiles: [Hazkey_Config_Profile],
        state: HazkeyServerState? = nil
    ) -> Hazkey_ResponseEnvelope {
        do {
            try saveConfig(profiles, state: state)
        } catch {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "\(error)"
            }
        }

        // 設定の適用後に、ニューラル変換モデルを再ウォームアップする
        // デバイスやモデルを切り替えた場合でも、モデルのロード時間を次の打鍵に持ち越さないため
        //
        // 設定の保存自体は成功しているため、ウォームアップに失敗しても応答はfailedにせず、ログ出力のみとする
        // (失敗をUIへ伝える経路は、モデル管理ダイアログから呼ぶreload_zenzai_model RPCが別に持っている)
        if let state {
            let warmup = state.reloadZenzaiModel()
            if warmup.status == .failed {
                hazkeyLog("[hazkey] Post-config neural model warmup failed: \(warmup.errorMessage)")
            }
        }

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
        }
    }

    /// ニューラル変換の有効無効を切り替える
    ///
    /// 現在のプロファイルの[zenzai_enable]を反転して保存する
    ///
    /// - Returns: 切替後の状態を含むレスポンスを返す
    func toggleZenzai() -> Hazkey_ResponseEnvelope {
        var updatedProfiles = profiles
        guard !updatedProfiles.isEmpty else {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "No active profile"
            }
        }
        updatedProfiles[0].zenzaiEnable.toggle()

        do {
            try saveConfig(updatedProfiles)
        } catch {
            return Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "\(error)"
            }
        }

        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.toggleZenzaiResult.enabled = currentProfile.zenzaiEnable
        }
    }

    /// パスが実在するディレクトリの場合にのみURLを返す
    ///
    /// 存在しない場合や通常ファイルの場合はnilを返す
    ///
    /// 辞書パスの環境変数規則の判定に使う
    ///
    /// - Parameters:
    ///   - url: 判定対象の候補パス
    ///   - fileManager: 存在確認に使う管理機構
    /// - Returns: ディレクトリの場合のみ候補を返し、それ以外はnilを返す
    static func existingDirectoryURL(_ url: URL, fileManager: FileManager) -> URL? {
        var isDirectory: ObjCBool = false
        guard fileManager.fileExists(atPath: url.path, isDirectory: &isDirectory),
            isDirectory.boolValue
        else {
            return nil
        }
        return url
    }

    /// 既定のプロファイルを生成する
    ///
    /// 名称はDefaultであり、複数文字の自動変換と最小3文字と予測表示と提案10件と1頁10件と入力履歴を含む
    ///
    /// ホットキー・常時の補助表示・候補選択のみの数字キー・半角のテンキー入力・特殊変換・内蔵キーマップ・ローマ字表・推論上限8の文脈付きCPUニューラル変換を持つ
    ///
    /// 住所辞書と工学辞書は既定で無効である
    ///
    /// - Returns: 既定値で埋めたプロファイルを返す
    static func genDefaultConfig() -> Hazkey_Config_Profile {
        var newConf = Hazkey_Config_Profile.init()
        newConf.profileName = "Default"
        newConf.autoConvertMode =
            Hazkey_Config_Profile.AutoConvertMode.autoConvertForMultipleChars
        newConf.autoConvertMinChars = 3
        newConf.autoConvertHotkey = "Control+Shift+L"
        newConf.acceptPredictionHotkey = "F5"
        newConf.unpinCandidateHotkey = "Shift+F5"
        newConf.zenzaiToggleHotkey = "Control+Alt+Z"
        newConf.kanaCycleHotkey = "Muhenkan"
        newConf.undoCommitHotkey = "Control+Alt+U"
        newConf.fullwidthDirectHotkey = "Shift+Muhenkan"
        newConf.auxTextMode = Hazkey_Config_Profile.AuxTextMode.auxTextShowAlways
        newConf.suggestionListMode =
            Hazkey_Config_Profile.SuggestionListMode.suggestionListShowPredictiveResults
        newConf.numSuggestions = 10
        newConf.useRichSuggestion = false
        newConf.numCandidatesPerPage = 10
        newConf.candidateDigitKeyAction = .candidateDigitMoveCursor
        newConf.keypadInputMode = .keypadInputHalfwidth
        newConf.kanaDigitRowInput = true
        newConf.useRichCandidates = false
        newConf.useInputHistory = true
        newConf.useAddressDictionary = false
        newConf.useEngineeringDictionary = false
        newConf.usePostalCodeConversion = false
        newConf.useTypoCorrection = false
        newConf.useRomanNameConversion = true
        newConf.zenzaiRightContext = false
        newConf.zenzaiAlignmentSeparator = false
        newConf.zenzaiCpuTiledMatmul = false
        newConf.zenzaiGpuKeepalive = false
        newConf.zenzaiGpuKeepaliveSeconds = 3
        newConf.nagamochiCorrectionHistory = true
        newConf.nagamochiUserDictionaryHistory = true
        newConf.specialConversionMode = Hazkey_Config_Profile.SpecialConversionMode.with {
            $0.commaSeparatedNumber = true
            $0.mailDomain = true
            $0.calendar = true
            $0.time = true
            $0.romanTypography = true
            $0.unicodeCodepoint = true
            $0.hazkeyVersion = true
            $0.relativeDate = true
            $0.halfwidthKatakana = true
            $0.extendedEmoji = true
            // 記号候補の繰り上げと補助記号辞書は、評価の事前決定ゲートを満たすまで既定で無効とする
            $0.symbol = false
        }
        newConf.stopStoreNewHistory = false
        // 有効キーマップは前方ほど優先される
        //
        // 既定の並びは、全角数字・全角基本記号・全角引用符・和字括弧・全角スペース・和字記号とする
        // 記号の変換は[Fullwidth Basic Symbol]が担い、[Fullwidth Symbol]は既存の利用者設定のために残す
        newConf.enabledKeymaps = [
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = "Fullwidth Number"
                $0.isBuiltIn = true
                $0.filename = "Fullwidth Number"
            },
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = "Fullwidth Basic Symbol"
                $0.isBuiltIn = true
                $0.filename = "Fullwidth Basic Symbol"
            },
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = "Fullwidth Quotation"
                $0.isBuiltIn = true
                $0.filename = "Fullwidth Quotation"
            },
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = "Japanese Bracket"
                $0.isBuiltIn = true
                $0.filename = "Japanese Bracket"
            },
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = "Fullwidth Space"
                $0.isBuiltIn = true
                $0.filename = "Fullwidth Space"
            },
            Hazkey_Config_Profile.EnabledKeymap.with {
                $0.name = "Japanese Symbol"
                $0.isBuiltIn = true
                $0.filename = "Japanese Symbol"
            },
        ]
        newConf.enabledTables = [
            Hazkey_Config_Profile.EnabledInputTable.with {
                $0.name = "Romaji"
                $0.isBuiltIn = true
                $0.filename = "Romaji"
            }
        ]
        newConf.submodeEntryPointChars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        newConf.zenzaiBackendDeviceName = "CPU"
        newConf.zenzaiEnable = true
        newConf.zenzaiInferLimit = 8
        newConf.zenzaiContextualMode = true
        newConf.zenzaiProfile = ""
        return newConf
    }

    /// 既定のプロファイルを応答形式で返す
    ///
    /// genDefaultConfigをCurrentConfigに包み、設定画面の[リセット]処理に使う
    ///
    /// - Returns: 既定プロファイルを含む成功応答を返す
    static func getDefaultProfile() -> Hazkey_ResponseEnvelope {
        let currentConfig = Hazkey_Config_CurrentConfig.with {
            $0.profiles = [Self.genDefaultConfig()]
        }
        return Hazkey_ResponseEnvelope.with {
            $0.status = .success
            $0.currentConfig = currentConfig
        }
    }

    /// 設定を検証して保存する
    ///
    /// 受信したプロファイルを正規化し、config.jsonの書き込み前に旧プロファイルへ保留中の学習を確定する
    ///
    /// 書き込み後に現設定とモデル状態を更新して、要求元接続の構成を作り直してリビジョンを加算する
    ///
    /// 現在のプロファイルの[auto_convert_mode]だけが変わる保存のときは、要求元接続の組成を残し、候補リストだけを捨てる
    ///
    /// - Parameters:
    ///   - newProfiles: 保存するプロファイル列
    ///   - state: 未保存の学習データを保存する接続 (nilの場合は保存しない)
    /// - Throws: 学習データの保存に失敗した場合は、ConfigError.learningCommitFailedを投げる
    ///   生成したJSONが読み込み時の上限以上の場合は、ConfigError.configTooLargeを投げる (何も書き込まない)
    /// - Important: config.jsonより先に学習データを保存して、失敗した場合は何も書き込まずに中止する
    func saveConfig(
        _ newProfiles: [Hazkey_Config_Profile],
        state: HazkeyServerState? = nil
    ) throws {
        let normalizedProfiles = try Self.normalizeProfiles(newProfiles)

        // 未保存の学習データは、入力した時点で有効だったプロファイルに属する
        // そのため、currentProfile (つまりmemoryDirectory()) が旧プロファイルのディレクトリを指している間に保存する
        // 先にプロファイルを切り替えると、次回の保存時に新しいプロファイルの履歴へ混ざってしまう
        //
        // この保存は、config.jsonを書き込む前に行う
        // 保存に失敗した場合は、config.jsonを書き込まずにプロファイルの切替を中止して、
        // 未保存の学習データは旧プロファイルに属したまま残す (ディスクとメモリの状態が食い違わない)
        // 再度設定を適用すると、保存が再試行される
        // 確定待ちの学習も保存の対象に含めるため、保存の前に保留中確定を解決する
        onBeforeSaveConfig?(normalizedProfiles.first)
        if let state {
            let commitResult = state.saveLearningData()
            guard commitResult.status == .success else {
                throw ConfigError.learningCommitFailed(commitResult.errorMessage)
            }
        }

        try Self.writeNormalizedProfiles(normalizedProfiles)

        // ライブ変換のトグルは[auto_convert_mode]だけを変えて保存し直すため、入力中の組成を残す
        let changesOnlyAutoConvertMode = Self.changesOnlyCurrentAutoConvertMode(profiles, normalizedProfiles)
        profiles = normalizedProfiles
        gpuCrashRecoveryUnsaved = false
        guard let firstProfile = normalizedProfiles.first else {
            throw ConfigError.emptyProfiles
        }
        currentProfile = firstProfile
        if !firstProfile.zenzaiBackendDeviceName.isEmpty
            && firstProfile.zenzaiBackendDeviceName != "CPU"
        {
            gpuCrashFallbackActive = false
        }
        zenzaiModelPath = resolveActiveZenzaiModelPath()
        zenzaiAvailable = !ggmlBackendDevices.isEmpty && zenzaiModelPath != nil

        if let state = state {
            state.reinitializeConfiguration(preservingComposition: changesOnlyAutoConvertMode)
        }

        configRevision &+= 1

        // ニューラル変換を無効にした場合も次の推論を待たずに解除する
        applyGPUKeepalive()
    }

    /// 現在のプロファイル (先頭) の[auto_convert_mode]だけが変わったかを返す
    ///
    /// 先頭の[auto_convert_mode]が実際に変わり、先頭のそれ以外の項目と他の全プロファイルが同一のときだけtrueになる
    ///
    /// 同一内容の保存、非選択プロファイルの変更、件数や順序の違いはfalseになる
    ///
    /// - Parameters:
    ///   - old: 保存前の正規化済みプロファイル列
    ///   - new: 保存後の正規化済みプロファイル列
    /// - Returns: 現在のプロファイルの[auto_convert_mode]だけが変わった場合はtrue
    static func changesOnlyCurrentAutoConvertMode(
        _ old: [Hazkey_Config_Profile], _ new: [Hazkey_Config_Profile]
    ) -> Bool {
        guard old.count == new.count, let oldFirst = old.first, let newFirst = new.first,
            oldFirst.autoConvertMode != newFirst.autoConvertMode
        else {
            return false
        }
        var aligned = oldFirst
        aligned.autoConvertMode = newFirst.autoConvertMode
        return aligned == newFirst && old.dropFirst().elementsEqual(new.dropFirst())
    }

    /// 正規化済みプロファイル列をJSONへ変換して[config.json]へ書き込む
    ///
    /// - Parameter normalizedProfiles: 正規化済みのプロファイル列
    /// - Throws: サイズ上限超過またはファイル書き込みの失敗
    private static func writeNormalizedProfiles(_ normalizedProfiles: [Hazkey_Config_Profile]) throws {
        let configDir = getConfigDirectory()
        let configPath = configDir.appendingPathComponent("config.json")

        try FileManager.default.createDirectory(
            at: configDir, withIntermediateDirectories: true, attributes: nil)

        var jsonObjects: [Any] = []
        var encodeOptions = JSONEncodingOptions()
        encodeOptions.alwaysPrintEnumsAsInts = true
        encodeOptions.useDeterministicOrdering = true
        for profile in normalizedProfiles {
            let jsonData = try profile.jsonUTF8Data(options: encodeOptions)
            let jsonObject = try JSONSerialization.jsonObject(with: jsonData, options: [])
            jsonObjects.append(jsonObject)
        }

        let jsonData = try JSONSerialization.data(
            withJSONObject: jsonObjects, options: [.prettyPrinted, .sortedKeys])
        // loadConfig()は上限以上のconfig.jsonを読まないため、保存に成功しても次回起動時に既定設定へ戻ってしまう
        // ジャーナルを書き始める前に拒否し、既存の設定とリビジョンを変更しない
        guard jsonData.count < configFileSizeLimit else {
            throw ConfigError.configTooLarge(size: jsonData.count, limit: configFileSizeLimit)
        }

        try writePrivateConfig(jsonData, to: configPath)

        hazkeyLog("Config saved to: \(configPath.path)")
    }

    /// 前回のGPU推論中のクラッシュ記録を読み取り、該当プロファイルを[CPU]へ戻す
    ///
    /// 非空の記録はそのデバイス名のプロファイルだけを対象とし、空または不正な記録は[CPU]以外を選ぶ全プロファイルを対象とする
    ///
    /// 1件以上書き換えた場合は設定の保存を試み、先頭プロファイルを書き換えた場合だけ通知フラグを立てる
    ///
    /// 保存に失敗してもセッション中は[CPU]へ切り替え、次の設定保存が成功するまでメモリ上のプロファイルを返す
    func recoverFromGPUCrashRecord() {
        guard let crashedDevice = consumeGPUCrashRecord() else {
            return
        }
        var updatedProfiles = profiles
        var rewrittenCount = 0
        var firstProfileRewritten = false
        for index in updatedProfiles.indices {
            let deviceName = updatedProfiles[index].zenzaiBackendDeviceName
            let shouldResetToCPU =
                crashedDevice.isEmpty
                ? (!deviceName.isEmpty && deviceName != "CPU")
                : (deviceName == crashedDevice && deviceName != "CPU")
            if shouldResetToCPU {
                updatedProfiles[index].zenzaiBackendDeviceName = "CPU"
                rewrittenCount += 1
                if index == updatedProfiles.startIndex {
                    firstProfileRewritten = true
                }
            }
        }
        guard rewrittenCount > 0 else {
            hazkeyLog(
                "[GPUCrashGuard] Crash record '\(crashedDevice)' matched no GPU profile; keeping config unchanged."
            )
            return
        }
        let normalizedProfiles = (try? Self.normalizeProfiles(updatedProfiles)) ?? updatedProfiles
        profiles = normalizedProfiles
        if let firstProfile = normalizedProfiles.first {
            currentProfile = firstProfile
        }
        if firstProfileRewritten {
            gpuCrashFallbackActive = true
        }
        do {
            try Self.writeNormalizedProfiles(normalizedProfiles)
            gpuCrashRecoveryUnsaved = false
            hazkeyLog(
                "[GPUCrashGuard] Switched \(rewrittenCount) profile(s) to CPU after GPU crash (\(crashedDevice.isEmpty ? "unknown device" : crashedDevice))."
            )
        } catch {
            gpuCrashRecoveryUnsaved = true
            hazkeyLog(
                "[GPUCrashGuard] Switched \(rewrittenCount) profile(s) to CPU in memory after GPU crash, but failed to save config: \(error)"
            )
        }
    }

    /// GPU推論中のクラッシュ記録ガードで記録対象にするデバイス名を返す
    ///
    /// 現在のプロファイルでニューラル変換が有効かつ利用可能で、選択デバイスが[CPU]以外であり[ggmlBackendDevices]に含まれる場合だけ返す
    ///
    /// - Returns: ガード対象にするデバイス名、CPU実行時または無効時はnil
    func gpuCrashGuardDeviceName() -> String? {
        guard zenzaiAvailable, currentProfile.zenzaiEnable else {
            return nil
        }
        let selectedName = currentProfile.zenzaiBackendDeviceName
        guard !selectedName.isEmpty, selectedName != "CPU",
            ggmlBackendDevices.contains(where: { $0.name == selectedName })
        else {
            return nil
        }
        return selectedName
    }

    /// config.jsonを保存する
    ///
    /// SELinuxポリシーは、設定ディレクトリ内での名前の変更を許可しない
    /// (侵害された変換サーバが、起動元のシェルで読み込まれるenvを作れないようにするため)
    ///
    /// このため、renameで置き換える代わりに、完全な内容を先にconfig.json.tmpへ書いて同期してから、config.jsonを上書きする
    /// config.jsonの上書き中に停止した場合は、loadConfig()がconfig.json.tmpから復元する
    static func writePrivateConfig(_ data: Data, to destination: URL) throws {
        let journal = configJournalURL(for: destination)
        try writePrivateFile(data, to: journal)
        try writePrivateFile(data, to: destination)
        if unlink(journal.path) != 0, errno != ENOENT {
            hazkeyLog("Failed to remove \(journal.path): \(errno)")
        }
    }

    /// 保存の中断に備えて、config.jsonより先に書き込むファイル
    ///
    /// SELinuxポリシーは、この名前 (config.json.tmp) にだけ、config.jsonと同じ書き込み可能な型を付ける
    static func configJournalURL(for configURL: URL) -> URL {
        configURL.appendingPathExtension("tmp")
    }

    /// 自UIDの通常ファイルへ0600で書き込み、ディスクへ同期する
    ///
    /// 既存のシンボリックリンクは辿らずに通常のファイルで置き換え、ハードリンクされたファイルには書き込まない
    private static func writePrivateFile(_ data: Data, to url: URL) throws {
        let flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC
        var fd = open(url.path, flags, 0o600)
        if fd < 0, errno == ELOOP {
            guard unlink(url.path) == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
            fd = open(url.path, flags | O_EXCL, 0o600)
        }
        guard fd >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        guard (info.st_mode & S_IFMT) == S_IFREG, info.st_uid == getuid(), info.st_nlink == 1 else {
            throw POSIXError(.EPERM)
        }
        // 旧版が作成した0644等のファイルを引き締める (失敗しても保存は続ける)
        if (info.st_mode & 0o077) != 0, fchmod(fd, 0o600) != 0 {
            hazkeyLog("Failed to restrict permissions of \(url.path): \(errno)")
        }
        guard ftruncate(fd, 0) == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        try data.withUnsafeBytes { bytes in
            var written = 0
            while written < bytes.count {
                guard let base = bytes.baseAddress else { throw POSIXError(.EIO) }
                let count = write(fd, base.advanced(by: written), bytes.count - written)
                if count < 0, errno == EINTR { continue }
                guard count > 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
                written += count
            }
        }
        guard fsync(fd) == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
    }

    /// 所有する実ディレクトリだけを引き締め、シンボリックリンクは辿らない
    static func tightenPrivateDirectories() {
        for directory in [getConfigDirectory(), getDataDirectory(), getStateDirectory(), getCacheDirectory()] {
            tightenPrivateDirectory(directory)
        }
    }

    static func tightenPrivateDirectory(_ directory: URL) {
        var info = stat()
        guard lstat(directory.path, &info) == 0, (info.st_mode & S_IFMT) == S_IFDIR,
            info.st_uid == getuid() else { return }
        let fd = open(directory.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        guard fd >= 0 else { return }
        defer { close(fd) }
        var opened = stat()
        guard fstat(fd, &opened) == 0, opened.st_uid == getuid(),
            opened.st_dev == info.st_dev, opened.st_ino == info.st_ino,
            (opened.st_mode & 0o077) != 0 else { return }
        if fchmod(fd, 0o700) != 0 { hazkeyLog("Failed to tighten directory \(directory.path): \(errno)") }
    }

    /// 保存済み設定を読み込む
    ///
    /// config.jsonが無い場合は、既定プロファイルを正規化して返す
    ///
    /// - Returns: 検証済みプロファイル列を返す
    /// - Throws: 読み込みや復号や検証に失敗した場合に投げる
    static func loadConfig() throws -> [Hazkey_Config_Profile] {
        let configDir = Self.getConfigDirectory()
        let configPath = configDir.appendingPathComponent("config.json")

        // 設定ファイルの有無を確認する
        // 存在しなければ、保存の中断で残った内容か、既定プロファイルから生成した正規化済み設定を返す
        guard FileManager.default.fileExists(atPath: configPath.path) else {
            if let recovered = recoverInterruptedConfig(configPath) { return recovered }
            hazkeyLog("Config file does not exist at: \(configPath.path), returning empty config")
            return try normalizeProfiles([Self.genDefaultConfig()])
        }

        // 設定ファイルの内容を読み込む
        // 上書きの途中で停止して壊れている場合は、先に書き終えたconfig.json.tmpから復元する
        let configs: [Hazkey_Config_Profile]
        do {
            configs = try decodeProfiles(
                from: readValidatedFileData(at: configPath, limit: configFileSizeLimit, followFinalSymlink: true))
        } catch {
            hazkeyLog("Failed to read config: \(error)")
            if let recovered = recoverInterruptedConfig(configPath) { return recovered }
            throw error
        }

        hazkeyLog("Config loaded from: \(configPath.path)")
        return configs
    }

    private static func recoverInterruptedConfig(_ configPath: URL) -> [Hazkey_Config_Profile]? {
        let journal = configJournalURL(for: configPath)
        do {
            let data = try readValidatedFileData(at: journal, limit: configFileSizeLimit, followFinalSymlink: true)
            let configs = try decodeProfiles(from: data)
            hazkeyLog("Config recovered from an interrupted save: \(journal.path)")
            return configs
        } catch {
            if (error as? POSIXError)?.code != .ENOENT {
                hazkeyLog("Failed to recover config journal: \(error)")
            }
            return nil
        }
    }

    /// 多数のプロファイルにも余裕を持たせつつ、設定と復旧用JSONの無制限読込みを防ぐ (4 MiB未満)
    static let configFileSizeLimit = 4 * 1024 * 1024

    /// 設定JSONをプロファイル列へ復号する
    ///
    /// 最上位配列の各要素を個別に復号して、未知フィールドを無視して正規化する
    ///
    /// 空配列の場合は既定プロファイルへ縮退する
    ///
    /// - Parameter jsonData: config.jsonの内容
    /// - Returns: 検証済みプロファイル列を返す
    /// - Throws: 形式不正や検証失敗の場合に投げる
    static func decodeProfiles(from jsonData: Data) throws -> [Hazkey_Config_Profile] {
        guard let jsonArray = try JSONSerialization.jsonObject(with: jsonData, options: []) as? [Any]
        else {
            throw ConfigError.invalidJSONTopLevel
        }

        var profiles: [Hazkey_Config_Profile] = []
        var decodeOptions = JSONDecodingOptions()
        decodeOptions.ignoreUnknownFields = true
        for (index, jsonValue) in jsonArray.enumerated() {
            guard let jsonObject = jsonValue as? [String: Any] else {
                throw ConfigError.invalidJSONProfile(index: index)
            }
            let jsonObjectData = try JSONSerialization.data(withJSONObject: jsonObject, options: [])
            let config = try Hazkey_Config_Profile(
                jsonUTF8Data: jsonObjectData, options: decodeOptions)
            profiles.append(config)
        }

        if profiles.isEmpty {
            NSLog("Loaded empty config. returning default config...")
            return try normalizeProfiles([Self.genDefaultConfig()])
        }

        return try normalizeProfiles(profiles)
    }

    /// プロファイル列を検証して正規化する
    ///
    /// 各プロファイルにnormalizeProfileを適用する
    ///
    /// - Parameter profiles: 検証対象のプロファイル列
    /// - Returns: 正規化済みプロファイル列を返す
    /// - Throws: 空配列や検証失敗の場合に投げる
    static func normalizeProfiles(_ profiles: [Hazkey_Config_Profile]) throws -> [Hazkey_Config_Profile] {
        guard !profiles.isEmpty else {
            throw ConfigError.emptyProfiles
        }
        return try profiles.map(normalizeProfile)
    }

    /// 単一プロファイルを検証して正規化する
    ///
    /// 欠落した任意項目を既定値で補い、enumと数値範囲を検証する
    ///
    /// 候補選択中の数字キーとテンキーは、旧設定の動作を変えないため、既定値ではなく従来の動作で補う
    ///
    /// 補完対象を以下に示す
    /// - 変換方式
    /// - 補助表示
    /// - 候補表示
    /// - [zenzai_infer_limit]
    /// - [num_suggestions]
    /// - [auto_convert_min_chars]
    /// - 候補表示件数
    /// - 切替ホットキー
    /// - テンキーの入力設定 ([keypad_input_mode])
    /// - かな入力での候補選択中の数字段 ([kana_digit_row_input])
    /// - 半角カナ
    /// - 拡張絵文字
    /// - [use_address_dictionary]
    /// - [use_engineering_dictionary]
    /// - GPUのスリープ防止 ([zenzai_gpu_keepalive] と [zenzai_gpu_keepalive_seconds])
    ///
    /// 範囲検査を以下に示す
    /// - 候補提案数
    /// - 自動変換最小文字数
    /// - 候補表示件数が1〜10
    /// - 推論上限が1〜100である
    /// - スリープ防止の間隔が1〜60秒である
    ///
    /// - Parameter profile: 検証対象のプロファイル
    /// - Returns: 正規化済みプロファイルを返す
    /// - Throws: 未知のenumや範囲外の値がある場合に投げる
    static func normalizeProfile(_ profile: Hazkey_Config_Profile) throws -> Hazkey_Config_Profile {
        let defaults = Self.genDefaultConfig()
        var normalized = profile

        if !normalized.hasAutoConvertMode {
            normalized.autoConvertMode = defaults.autoConvertMode
        }
        if !normalized.hasAuxTextMode {
            normalized.auxTextMode = defaults.auxTextMode
        }
        if !normalized.hasSuggestionListMode {
            normalized.suggestionListMode = defaults.suggestionListMode
        }
        if !normalized.hasNumSuggestions {
            normalized.numSuggestions = defaults.numSuggestions
        }
        if !normalized.hasAutoConvertMinChars {
            normalized.autoConvertMinChars = defaults.autoConvertMinChars
        }
        if !normalized.hasNumCandidatesPerPage {
            normalized.numCandidatesPerPage = defaults.numCandidatesPerPage
        }
        // 項目が無い旧設定の動作を変えないため、欠落と未設定[UNSPECIFIED]は既定値ではなく、従来の「選択して確定」で補う
        if !normalized.hasCandidateDigitKeyAction || normalized.candidateDigitKeyAction == .unspecified {
            normalized.candidateDigitKeyAction = .candidateDigitSelectAndCommit
        }
        // 数字キーと同じ理由で、従来の「素通り」で補う
        if !normalized.hasKeypadInputMode || normalized.keypadInputMode == .unspecified {
            normalized.keypadInputMode = normalized.keypadInputModeEffective
        }
        if !normalized.hasKanaDigitRowInput {
            normalized.kanaDigitRowInput = defaults.kanaDigitRowInput
        }
        if !normalized.hasZenzaiInferLimit {
            normalized.zenzaiInferLimit = defaults.zenzaiInferLimit
        }
        if !normalized.hasZenzaiToggleHotkey {
            normalized.zenzaiToggleHotkey = defaults.zenzaiToggleHotkey
        }
        // 空文字列はカナ種切替の無効化を表すため、フィールドが無い場合だけ既定値で補う
        if !normalized.hasKanaCycleHotkey {
            normalized.kanaCycleHotkey = defaults.kanaCycleHotkey
        }
        // 空文字列は確定取消の無効化を表すため、フィールドが無い場合だけ既定値で補う
        if !normalized.hasUndoCommitHotkey {
            normalized.undoCommitHotkey = defaults.undoCommitHotkey
        }
        // 空文字列は固定の解除の無効化を表すため、フィールドが無い場合だけ既定値で補う
        if !normalized.hasUnpinCandidateHotkey {
            normalized.unpinCandidateHotkey = defaults.unpinCandidateHotkey
        }
        // 空文字列は全角の直接入力の切替の無効化を表すため、フィールドが無い場合のみ補う
        // 更新で利用者の割り当てを奪わないよう、他のホットキーが既定値と同じキーの場合は無効にする
        if !normalized.hasFullwidthDirectHotkey {
            let assigned = [
                normalized.autoConvertHotkey, normalized.acceptPredictionHotkey,
                normalized.unpinCandidateHotkey, normalized.zenzaiToggleHotkey,
                normalized.deleteLearningHotkey, normalized.kanaCycleHotkey,
                normalized.undoCommitHotkey,
            ]
            normalized.fullwidthDirectHotkey =
                assigned.contains(defaults.fullwidthDirectHotkey) ? "" : defaults.fullwidthDirectHotkey
        }
        if !normalized.specialConversionMode.hasHalfwidthKatakana {
            normalized.specialConversionMode.halfwidthKatakana =
                defaults.specialConversionMode.halfwidthKatakana
        }
        if !normalized.specialConversionMode.hasExtendedEmoji {
            normalized.specialConversionMode.extendedEmoji =
                defaults.specialConversionMode.extendedEmoji
        }
        if !normalized.specialConversionMode.hasSymbol {
            normalized.specialConversionMode.symbol = defaults.specialConversionMode.symbol
        }
        if !normalized.hasUseAddressDictionary {
            normalized.useAddressDictionary = defaults.useAddressDictionary
        }
        if !normalized.hasUseEngineeringDictionary {
            normalized.useEngineeringDictionary = defaults.useEngineeringDictionary
        }
        if !normalized.hasUsePostalCodeConversion {
            normalized.usePostalCodeConversion = defaults.usePostalCodeConversion
        }
        if !normalized.hasUseTypoCorrection {
            normalized.useTypoCorrection = defaults.useTypoCorrection
        }
        if !normalized.hasUseRomanNameConversion {
            normalized.useRomanNameConversion = defaults.useRomanNameConversion
        }
        if !normalized.hasZenzaiRightContext {
            normalized.zenzaiRightContext = defaults.zenzaiRightContext
        }
        if !normalized.hasZenzaiAlignmentSeparator {
            normalized.zenzaiAlignmentSeparator = defaults.zenzaiAlignmentSeparator
        }
        if !normalized.hasZenzaiCpuTiledMatmul {
            normalized.zenzaiCpuTiledMatmul = defaults.zenzaiCpuTiledMatmul
        }
        if !normalized.hasZenzaiGpuKeepalive {
            normalized.zenzaiGpuKeepalive = defaults.zenzaiGpuKeepalive
        }
        // 明示した間隔はCPU選択時や無効時も保持する (次にGPUを選んだときに使う)
        if !normalized.hasZenzaiGpuKeepaliveSeconds {
            normalized.zenzaiGpuKeepaliveSeconds = defaults.zenzaiGpuKeepaliveSeconds
        }
        if !normalized.hasNagamochiCorrectionHistory {
            normalized.nagamochiCorrectionHistory = defaults.nagamochiCorrectionHistory
        }
        if !normalized.hasNagamochiUserDictionaryHistory {
            normalized.nagamochiUserDictionaryHistory = defaults.nagamochiUserDictionaryHistory
        }

        try validateEnums(normalized)
        try validateRange(normalized.numSuggestions, field: "numSuggestions", range: 1...10)
        try validateRange(normalized.autoConvertMinChars, field: "autoConvertMinChars", range: 1...10)
        try validateRange(normalized.numCandidatesPerPage, field: "numCandidatesPerPage", range: 1...10)
        try validateRange(normalized.zenzaiInferLimit, field: "zenzaiInferLimit", range: 1...100)
        try validateRange(
            normalized.zenzaiGpuKeepaliveSeconds, field: "zenzaiGpuKeepaliveSeconds", range: 1...60)
        return normalized
    }

    /// プロファイル内のenum値を検証する
    ///
    /// - Parameter profile: 検証対象のプロファイル
    /// - Throws: 未知のenum値がある場合に投げる
    private static func validateEnums(_ profile: Hazkey_Config_Profile) throws {
        if case .UNRECOGNIZED(let rawValue) = profile.autoConvertMode {
            throw ConfigError.unrecognizedEnum(field: "autoConvertMode", rawValue: rawValue)
        }
        if case .UNRECOGNIZED(let rawValue) = profile.auxTextMode {
            throw ConfigError.unrecognizedEnum(field: "auxTextMode", rawValue: rawValue)
        }
        if case .UNRECOGNIZED(let rawValue) = profile.suggestionListMode {
            throw ConfigError.unrecognizedEnum(field: "suggestionListMode", rawValue: rawValue)
        }
        if case .UNRECOGNIZED(let rawValue) = profile.candidateDigitKeyAction {
            throw ConfigError.unrecognizedEnum(field: "candidateDigitKeyAction", rawValue: rawValue)
        }
        if case .UNRECOGNIZED(let rawValue) = profile.keypadInputMode {
            throw ConfigError.unrecognizedEnum(field: "keypadInputMode", rawValue: rawValue)
        }
    }

    /// 数値が許容範囲内かを検証する
    ///
    /// - Parameters:
    ///   - value: 検証対象の値
    ///   - field: 検証対象のフィールド名
    ///   - range: 許容範囲
    /// - Throws: 範囲外の場合に投げる
    private static func validateRange(
        _ value: Int32,
        field: String,
        range: ClosedRange<Int32>
    ) throws {
        guard range.contains(value) else {
            throw ConfigError.valueOutOfRange(field: field, value: value, range: range)
        }
    }

    /// 設定ディレクトリのパスを返す
    ///
    /// 環境変数XDG_CONFIG_HOMEが絶対パスで設定されていれば (XDG Base Directory仕様に従い、相対パスは無効として扱う)、その配下のhazkey-communityを使用して、未設定時はホーム配下の既定位置を使用する
    ///
    /// - Returns: 設定ディレクトリのURLを返す
    static func getConfigDirectory() -> URL {
        if let xdgConfigHome = ProcessInfo.processInfo.environment["XDG_CONFIG_HOME"],
            xdgConfigHome.hasPrefix("/")
        {
            return URL(fileURLWithPath: xdgConfigHome).appendingPathComponent("hazkey-community")
        }

        // XDG_CONFIG_HOME未設定時の代替として、"~/.config/hazkey-community/"ディレクトリを使用する
        let homeDir = FileManager.default.homeDirectoryForCurrentUser
        return homeDir.appendingPathComponent(".config").appendingPathComponent("hazkey-community")
    }

    /// データディレクトリのパスを返す
    ///
    /// 環境変数XDG_DATA_HOMEが絶対パスで設定されていれば (XDG Base Directory仕様に従い、相対パスは無効として扱う)、その配下のhazkey-communityを使用して、未設定時はホーム配下の既定位置を使用する
    ///
    /// - Returns: データディレクトリのURLを返す
    static func getDataDirectory() -> URL {
        if let xdgDataHome = ProcessInfo.processInfo.environment["XDG_DATA_HOME"],
            xdgDataHome.hasPrefix("/")
        {
            return URL(fileURLWithPath: xdgDataHome).appendingPathComponent("hazkey-community")
        }

        // 環境変数XDG_DATA_HOME未設定時の代替として、"~/.local/share/hazkey-community/"ディレクトリを使用する
        let homeDir = FileManager.default.homeDirectoryForCurrentUser
        return homeDir.appendingPathComponent(".local").appendingPathComponent("share")
            .appendingPathComponent("hazkey-community")
    }

    /// 状態ディレクトリのパスを返す
    ///
    /// 環境変数XDG_STATE_HOMEが絶対パスで設定されていれば (XDG Base Directory仕様に従い、相対パスは無効として扱う)、その配下のhazkey-communityを使用して、未設定時はホーム配下の既定位置を使用する
    ///
    /// 学習メモリの配置基準になる
    ///
    /// - Returns: 状態ディレクトリのURLを返す
    static func getStateDirectory() -> URL {
        if let xdgStateHome = ProcessInfo.processInfo.environment["XDG_STATE_HOME"],
            xdgStateHome.hasPrefix("/")
        {
            return URL(fileURLWithPath: xdgStateHome).appendingPathComponent("hazkey-community")
        }

        // 環境変数XDG_STATE_HOME未設定時の代替として、"~/.local/state/hazkey-community/"を使用する
        let homeDir = FileManager.default.homeDirectoryForCurrentUser
        return homeDir.appendingPathComponent(".local").appendingPathComponent("state")
            .appendingPathComponent("hazkey-community")
    }

    /// キャッシュディレクトリのパスを返す
    ///
    /// 環境変数XDG_CACHE_HOMEが絶対パスで設定されていれば (XDG Base Directory仕様に従い、相対パスは無効として扱う)、その配下のhazkey-communityを使用して、未設定時はホーム配下の既定位置を使用する
    ///
    /// - Returns: キャッシュディレクトリのURLを返す
    static func getCacheDirectory() -> URL {
        if let xdgCacheHome = ProcessInfo.processInfo.environment["XDG_CACHE_HOME"],
            xdgCacheHome.hasPrefix("/")
        {
            return URL(fileURLWithPath: xdgCacheHome).appendingPathComponent("hazkey-community")
        }

        // 環境変数XDG_CACHE_HOME未設定時の代替として、"~/.cache/hazkey-community/"を使用する
        let homeDir = FileManager.default.homeDirectoryForCurrentUser
        return homeDir.appendingPathComponent(".cache").appendingPathComponent("hazkey-community")
    }

    /// 候補表示にリッチ候補を使うかを判定する
    ///
    /// 予測候補はuseRichSuggestionを、通常変換はuseRichCandidatesを使用する
    ///
    /// - Parameters:
    ///   - profile: 判定対象のプロファイル
    ///   - isSuggestion: 予測候補かどうかの真偽値
    /// - Returns: リッチ表示を使う場合に真を返す
    static func requestRichCandidates(
        for profile: Hazkey_Config_Profile,
        isSuggestion: Bool
    ) -> Bool {
        isSuggestion ? profile.useRichSuggestion : profile.useRichCandidates
    }

    /// 学習メモリのディレクトリを解決する
    ///
    /// [use_profile_independent_history]が無効の場合は、共有のmemory配下を返す
    ///
    /// 有効の場合はprofile_idをbase64url化した専用配下を返して、空の識別子はdefault扱いになる
    ///
    /// - Parameters:
    ///   - profile: 判定対象のプロファイル
    ///   - stateDirectory: 状態ディレクトリ (省略時は既定の状態位置)
    /// - Returns: 学習メモリのディレクトリを返す
    static func memoryDirectory(
        for profile: Hazkey_Config_Profile,
        stateDirectory: URL = HazkeyServerConfig.getStateDirectory()
    ) -> URL {
        let sharedDirectory = stateDirectory.appendingPathComponent("memory", isDirectory: true)
        guard profile.useProfileIndependentHistoryEffective else {
            return sharedDirectory
        }

        let profileIdentifier = profile.profileID.isEmpty
            ? "default"
            : Data(profile.profileID.utf8).base64EncodedString()
                .replacingOccurrences(of: "+", with: "-")
                .replacingOccurrences(of: "/", with: "_")
                .replacingOccurrences(of: "=", with: "")
        return sharedDirectory.appendingPathComponent(profileIdentifier, isDirectory: true)
    }

    /// 有効なニューラル変換モデルのパスを解決する
    ///
    /// カスタム重み指定が有効で実在する通常ファイルの場合はそのパスを返して、それ以外は探索済みパスを返す
    ///
    /// 通常ファイルでない指定は記録してnilを返す
    ///
    /// - Parameters:
    ///   - profile: カスタム重み設定を持つプロファイル
    ///   - discoveredModelPath: 探索で見つかったモデルパス
    /// - Returns: 有効なモデルパスを返して、解決できない場合はnilを返す
    static func resolveZenzaiModelPath(
        for profile: Hazkey_Config_Profile,
        discoveredModelPath: URL?
    ) -> URL? {
        guard profile.useZenzaiCustomWeight, !profile.zenzaiWeightPath.isEmpty else {
            return discoveredModelPath
        }

        let customModelPath = URL(fileURLWithPath: profile.zenzaiWeightPath)
        guard let values = try? customModelPath.resourceValues(forKeys: [.isRegularFileKey]),
            values.isRegularFile == true
        else {
            hazkeyLog("Configured Zenzai model is not a regular file: \(customModelPath.path)")
            return nil
        }
        return customModelPath
    }

    /// 現在のプロファイルに対応する学習メモリのディレクトリを返す
    ///
    /// - Returns: 学習メモリのディレクトリを返す
    func memoryDirectory() -> URL {
        Self.memoryDirectory(for: currentProfile)
    }

    /// 学習メモリのディレクトリを必要に応じて作成する
    ///
    /// - Throws: 作成に失敗した場合に投げる
    func createMemoryDirectoryIfNeeded() throws {
        try FileManager.default.createDirectory(
            at: memoryDirectory(), withIntermediateDirectories: true)
    }

    /// 現在有効なニューラル変換モデルのパスを解決する
    ///
    /// バックエンドデバイスが無い場合はnilを返す
    ///
    /// - Returns: 有効なモデルパスを返して、解決できない場合はnilを返す
    private func resolveActiveZenzaiModelPath() -> URL? {
        guard !ggmlBackendDevices.isEmpty else {
            return nil
        }
        return Self.resolveZenzaiModelPath(
            for: currentProfile, discoveredModelPath: getZenzaiModelPath())
    }

    /// バージョン依存のZenzai v3モードを生成する純関数
    ///
    /// profile / topic / style / preferenceとleftSideContextの導出は、genZenzaiModeの従来式と同一
    /// 右文脈フラグが無効のときは従来式と等しい値を返す
    ///
    /// - Parameters:
    ///   - profile: 有効なプロファイル
    ///   - leftContext: カーソル左側の文脈文字列
    ///   - rightContext: カーソル右側の文脈文字列 (接続単位の保持値)
    ///   - modelURL: 実体へ解決済みのモデルパス (nilは非対応扱い)
    ///   - sendsFullReadingForAlignment: 全文を送る場合に区切りを有効化する
    /// - Returns: 変換要求に渡すv3モードを返す
    static func makeZenzaiV3DependentMode(
        profile: Hazkey_Config_Profile,
        leftContext: String,
        rightContext: String,
        modelURL: URL?,
        sendsFullReadingForAlignment: Bool = false
    ) -> ConvertRequestOptions.ZenzaiV3DependentMode {
        let supported = ZenzaiModelCapabilities.supportsRightContext(modelURL: modelURL)
        let rightSideContext: String? =
            (profile.zenzaiRightContextEffective && profile.zenzaiContextualMode && supported
                && !rightContext.isEmpty) ? rightContext : nil
        return ConvertRequestOptions.ZenzaiV3DependentMode(
            profile: profile.zenzaiProfile,
            topic: profile.zenzaiTopic,
            style: profile.zenzaiStyle,
            preference: profile.zenzaiPreference,
            leftSideContext: profile.zenzaiContextualMode ? leftContext : nil,
            rightSideContext: rightSideContext,
            enableAlignmentSeparator: sendsFullReadingForAlignment
                && Self.alignmentSeparatorApplies(profile: profile, modelURL: modelURL)
        )
    }

    /// アラインメント区切り (U+EE08) をZenzai v3モードへ反映するかを判定する
    ///
    /// 区切りは組成中の読みの情報であり周辺テキストではないため、文脈変換設定には依存しない。
    /// カーソル末尾での適用可否は全文送信判定が受け持つ。
    static func alignmentSeparatorApplies(
        profile: Hazkey_Config_Profile,
        modelURL: URL?
    ) -> Bool {
        profile.zenzaiAlignmentSeparatorEffective
            && ZenzaiModelCapabilities.supportsAlignmentSeparator(modelURL: modelURL)
    }

    /// 変換要求用のニューラル変換モードを生成する
    ///
    /// 無効時や利用不可時は無効モードを返して、有効時は重みと推論上限と文脈付き条件を束ねる
    ///
    /// カーソル左側の文脈はleftContextで渡して、文脈モード有効時のみ参照する
    ///
    /// モデルパスは実体へ解決して渡すが、保持値は管理下リンクのままにする
    ///
    /// - Parameters:
    ///   - leftContext: カーソル左側の文脈文字列
    ///   - rightContext: カーソル右側の文脈文字列 (省略時は送らない)
    ///   - requestRichCandidates: リッチ候補要求の上書き (省略時は現設定を使用する)
    ///   - sendsFullReadingForAlignment: 全文を送る場合に区切りを有効化する
    /// - Returns: 変換要求に渡すニューラル変換モードを返す
    func genZenzaiMode(
        leftContext: String,
        rightContext: String = "",
        requestRichCandidates: Bool? = nil,
        sendsFullReadingForAlignment: Bool = false
    )
        -> ConvertRequestOptions.ZenzaiMode
    {
        genZenzaiMode(
            snapshot: makeZenzaiRequestSnapshot(),
            leftContext: leftContext,
            rightContext: rightContext,
            requestRichCandidates: requestRichCandidates,
            sendsFullReadingForAlignment: sendsFullReadingForAlignment)
    }

    /// 1回の変換要求で使うニューラル変換の解決結果
    enum ZenzaiRequestSnapshot {
        /// ニューラル変換を使わない (無効・利用不可・モデルなしのいずれか)
        case off
        /// ニューラル変換を使う (モデルパスは実体へ解決済み)
        case on(resolvedModelURL: URL, deviceConfig: ZenzaiDeviceConfig)
    }

    /// 1回の変換要求で使うニューラル変換の解決結果を作る
    ///
    /// モデルのリンク解決とバックエンドデバイスの列挙を、ここで1回だけ行う
    ///
    /// 管理下モデルのリンク切替へ要求ごとに追従させるため、結果は要求をまたいで保持しないこと
    ///
    /// ニューラル変換を使わない場合は、リンク解決もデバイス列挙も行わない
    ///
    /// - Returns: 要求1回分のスナップショットを返す
    func makeZenzaiRequestSnapshot() -> ZenzaiRequestSnapshot {
        guard zenzaiAvailable, let zenzaiModelPath = zenzaiModelPath, currentProfile.zenzaiEnable
        else {
            return .off
        }
        let deviceName =
            currentProfile.zenzaiBackendDeviceName.isEmpty
            ? "CPU" : currentProfile.zenzaiBackendDeviceName
        // 変換エンジンは読み込み済みモデルをプロセス全体のレジストリに保持して、重みパス文字列をキーにしている
        // (SharedZenzModelCache.cacheKey(path:deviceConfig:))
        //
        // 管理下のzenzai.ggufシンボリックリンクをそのまま渡すと、リンク先を切り替えても以前のモデルを供給し続けるため、
        // [Hazkey Community設定]画面でのモデル切替がサーバ再起動後まで反映されない
        //
        // ここでリンクを実体に解決することにより、キーが実ファイルを追跡するようにする
        // なお、zenzaiModelPath自体は意図的に管理下シンボリックリンクのままにしている
        // (CurrentConfig.zenzai_model_pathとそのテストが依存しているため)
        return .on(
            resolvedModelURL: zenzaiModelPath.resolvingSymlinksInPath(),
            deviceConfig: createDeviceConfig(deviceName: deviceName))
    }

    /// スナップショットから変換要求用のニューラル変換モードを生成する
    ///
    /// 同じ要求の中で判定とモード生成に同じスナップショットを使い、リンク解決とデバイス列挙の重複を避ける
    ///
    /// - Parameters:
    ///   - snapshot: makeZenzaiRequestSnapshot()で作った、この要求のスナップショット
    ///   - leftContext: カーソル左側の文脈文字列
    ///   - rightContext: カーソル右側の文脈文字列 (省略時は送らない)
    ///   - requestRichCandidates: リッチ候補要求の上書き (省略時は現設定を使用する)
    ///   - sendsFullReadingForAlignment: 全文を送る場合に区切りを有効化する
    /// - Returns: 変換要求に渡すニューラル変換モードを返す
    func genZenzaiMode(
        snapshot: ZenzaiRequestSnapshot,
        leftContext: String,
        rightContext: String = "",
        requestRichCandidates: Bool? = nil,
        sendsFullReadingForAlignment: Bool = false
    ) -> ConvertRequestOptions.ZenzaiMode {
        switch snapshot {
        case .off:
            return ConvertRequestOptions.ZenzaiMode.off
        case .on(let resolvedModelURL, let deviceConfig):
            return ConvertRequestOptions.ZenzaiMode.on(
                weight: resolvedModelURL,
                inferenceLimit: Int(currentProfile.zenzaiInferLimit),
                requestRichCandidates: requestRichCandidates ?? currentProfile.useRichCandidates,
                personalizationMode: nil,
                versionDependentMode: .v3(
                    Self.makeZenzaiV3DependentMode(
                        profile: currentProfile,
                        leftContext: leftContext,
                        rightContext: rightContext,
                        modelURL: resolvedModelURL,
                        sendsFullReadingForAlignment: sendsFullReadingForAlignment
                    )),
                deviceConfig: deviceConfig,
                // 再帰型モデル (Nagamochi) の訂正履歴は学習データと同じ場所に置く (再帰型でないモデルでは変換エンジンが使わない)
                correctionHistoryDirectory: memoryDirectory(),
                searchCorrectionCheckpoints: currentProfile.nagamochiCorrectionHistoryEffective,
                useUserDictionaryHistory: currentProfile.nagamochiUserDictionaryHistoryEffective
            )
        }
    }

    /// 基本の変換要求オプションを生成する
    ///
    /// [use_input_history]と新規履歴の保存可否から学習種別を決め、1頁の候補数と特殊候補と学習配置と誤字補正無効化を束ねる
    ///
    /// - Returns: 変換要求の基礎オプションを返す
    func genBaseConvertRequestOptions() -> ConvertRequestOptions {
        let learningType =
            switch (currentProfile.useInputHistory, currentProfile.stopStoreNewHistory) {
            case (true, false):
                LearningType.inputAndOutput
            case (true, true):
                LearningType.onlyOutput
            default:
                LearningType.nothing
            }

        let specialCandidateProviders: [any SpecialCandidateProvider] = {
            let mode = currentProfile.specialConversionMode
            let providers: [SpecialCandidateProvider?] = [
                mode.commaSeparatedNumber ? CommaSeparatedNumberSpecialCandidateProvider() : nil,
                mode.calendar ? CalendarSpecialCandidateProvider() : nil,
                mode.hazkeyVersion ? VersionSpecialCandidateProvider() : nil,
                mode.mailDomain ? EmailAddressSpecialCandidateProvider() : nil,
                mode.romanTypography ? TypographySpecialCandidateProvider() : nil,
                mode.time ? TimeExpressionSpecialCandidateProvider() : nil,
                mode.unicodeCodepoint ? UnicodeSpecialCandidateProvider() : nil,
            ]
            return providers.compactMap { $0 }
        }()

        let zenzaiMode = genZenzaiMode(leftContext: "")

        return ConvertRequestOptions.init(
            N_best: Int(currentProfile.numCandidatesPerPage),
            requireJapanesePrediction: .disabled,
            requireEnglishPrediction: .disabled,
            keyboardLanguage: .none,
            englishCandidateInRoman2KanaInput: false,
            fullWidthRomanCandidate: true,
            halfWidthKanaCandidate: currentProfile.specialConversionMode.halfwidthKatakana,
            learningType: learningType,
            maxMemoryCount: 65536,
            shouldResetMemory: false,
            memoryDirectoryURL: memoryDirectory(),
            sharedContainerURL: HazkeyServerConfig.getCacheDirectory().appendingPathComponent(
                "shared", isDirectory: true),
            textReplacer: .empty,
            specialCandidateProviders: specialCandidateProviders,
            zenzaiMode: zenzaiMode,
            preloadDictionary: false,
            // AzooKeyKanaKanjiConverterのフォーク (hazkeyブランチ) では、
            // 引数needTypoCorrection: BoolがtypoCorrectionMode: TypoCorrectionModeに置き換えている
            //
            // .disabledは、従来の"needTypoCorrection: false"と動作上完全に等価 (誤字補正を無条件に無効化)
            // (KanaKanjiConverter.isClassicTypoCorrectionEnabledを参照)
            typoCorrectionMode: .disabled,
            metadata: ConvertRequestOptions.Metadata.init(versionString: "Hazkey Community \(hazkeyVersion)")
        )
    }

    /// 有効なキーマップを読み込む
    ///
    /// 有効リストを逆順に辿って合成するため、先頭に近い項目ほど優先される
    ///
    /// 内蔵定義と利用者定義TSVを合成し、不明な定義や読み込み失敗は飛ばす
    ///
    /// 「JIS Kana」が有効な時は、どのキーマップにも対応が無いカタカナをひらがなへ直す
    ///
    /// - Returns: 合成済みキーマップと、JISかな配列のキーの種類ごとの対応表を返す
    func loadKeymap() -> (keymap: Keymap, jisKanaKeys: JISKanaKeyMap) {
        var maps: Keymap = [:]
        // 「JIS Kana」の対応が残っている入力文字 (「JIS Kana」が無効ならnil)
        var jisKanaInputs: Set<Character>?
        outer: for enabledKeymap in currentProfile.enabledKeymaps.reversed() {
            var newKeymapRule: Keymap
            if enabledKeymap.isBuiltIn {
                switch enabledKeymap.builtInIdentifier {
                case "JIS Kana":
                    newKeymapRule = JISKanaMap
                case "Japanese Symbol":
                    newKeymapRule = japaneseSymbolMap
                case "Fullwidth Period":
                    newKeymapRule = fullwidthPeriodMap
                case "Fullwidth Comma":
                    newKeymapRule = fullwidthCommaMap
                case "Fullwidth Symbol":
                    newKeymapRule = fullwidthSymbolMap
                case "Fullwidth Number":
                    newKeymapRule = fullwidthNumberMap
                case "Fullwidth Space":
                    newKeymapRule = fullwidthSpaceMap
                case "Fullwidth Basic Symbol":
                    newKeymapRule = fullwidthBasicSymbolMap
                case "Fullwidth Quotation":
                    newKeymapRule = fullwidthQuotationMap
                case "Typographic Quotation":
                    newKeymapRule = typographicQuotationMap
                case "Japanese Bracket":
                    newKeymapRule = japaneseBracketMap
                case "Fullwidth Bracket":
                    newKeymapRule = fullwidthBracketMap
                case "Halfwidth Bracket":
                    newKeymapRule = halfwidthBracketMap
                case "JIS Kana Fullwidth Period":
                    newKeymapRule = jisKanaFullwidthPeriodMap
                case "JIS Kana Fullwidth Comma":
                    newKeymapRule = jisKanaFullwidthCommaMap
                default:
                    hazkeyLog("Unknown built-in keymap: \(enabledKeymap.name)")
                    continue outer
                }
            } else {
                // ユーザ定義キーマップを読み込む
                do {
                    newKeymapRule = try Self.readValidatedCustomFile(
                        filename: enabledKeymap.filename, directory: "keymap", limit: KEYMAP_FILE_SIZE_LIMIT
                    ) { contents in
                        Self.parseCustomKeymap(contents)
                    }
                } catch {
                    hazkeyLog(
                        "Failed to load custom keymap \(enabledKeymap.name): \(error)"
                    )
                    continue outer
                }
            }
            maps.merge(newKeymapRule) { (_, second) in second }
            if enabledKeymap.isJISKana {
                jisKanaInputs = Set(newKeymapRule.keys)
            } else {
                jisKanaInputs?.subtract(newKeymapRule.keys)
            }
        }

        guard let jisKanaInputs else {
            return (maps, [:])
        }
        // 他のキーマップが決めた文字を変えないよう、残った対応の置き換えと、対応の無い文字の補完に限る
        var jisKanaKeys = jisKanaKeyOverrides.mapValues { rows in
            rows.filter { jisKanaInputs.contains($0.key) }
        }
        for (key, rows) in jisKanaKeyFallbacks {
            jisKanaKeys[key] = rows.filter { maps[$0.key] == nil }
        }
        maps.merge(katakanaToHiraganaMap) { (first, _) in first }
        return (maps, jisKanaKeys)
    }

    /// 単一ファイル名とサイズを検証し、設定ディレクトリ外の読み込みを拒否する
    static func validatedCustomFile(filename: String, directory: String, limit: Int) throws -> URL {
        guard !filename.isEmpty, filename != ".", filename != "..",
            !filename.contains("/"), !filename.utf8.contains(0) else { throw POSIXError(.EINVAL) }
        let root = getConfigDirectory().appendingPathComponent(directory, isDirectory: true)
            .standardizedFileURL.resolvingSymlinksInPath()
        let file = root.appendingPathComponent(filename).standardizedFileURL
        guard file.path.hasPrefix(root.path + "/"),
            file.resolvingSymlinksInPath().path.hasPrefix(root.path + "/") else { throw POSIXError(.EACCES) }
        var info = stat()
        guard lstat(file.path, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG,
            info.st_size >= 0, info.st_size < limit else { throw POSIXError(.EFBIG) }
        return file
    }

    /// 検証済みの利用者定義ファイルを開いたまま読み込む
    ///
    /// 検証後の差し替えやFIFOを避けるため、開いた記述子を再検証して上限付きで読む
    ///
    /// - Parameters:
    ///   - filename: 設定ディレクトリ内のファイル名
    ///   - directory: 設定ディレクトリ内のサブディレクトリ名
    ///   - limit: 許容するファイルサイズの上限 (この値未満)
    ///   - body: 上限付きで読み込んだ内容を受け取る処理
    ///     元のファイルを指すURLは渡さない (読み直すと、検証後に同じinodeへ追記された内容まで上限なしに読むため)
    /// - Returns: `body` の戻り値を返す
    static func readValidatedCustomFile<T>(
        filename: String, directory: String, limit: Int,
        _ body: (_ contents: String) throws -> T
    ) throws -> T {
        let file = try validatedCustomFile(filename: filename, directory: directory, limit: limit)
        return try withValidatedFileData(at: file, limit: limit) { _, data in
            guard let contents = String(data: data, encoding: .utf8) else { throw POSIXError(.EILSEQ) }
            return try body(contents)
        }
    }

    /// 上限付きで読み込んだ内容から入力テーブルを解析する
    ///
    /// キー列と値列のサイズを事前検査し、再帰によるスタック消費と解析時間を制限する
    ///
    /// 変換エンジンの[InputStyleManager.loadTable(from:)]はURLから全体を読み直すため、内容を書き込み封印した[memfd]へ写し、その複製だけを読ませる
    ///
    /// - Parameter contents: 上限付きで読み込んだTSVの内容
    /// - Returns: 解析した入力テーブルを返す
    /// - Throws: 列サイズが上限を超える場合は[InputTableValidationError]、[memfd]の作成・書き込み・封印や解析に失敗した場合はそのエラー
    static func loadInputTable(fromBoundedContents contents: String) throws -> InputTable {
        // キー要素数はキー列のUTF-8バイト数以下で、[TrieNode.add]の再帰深度はキー要素数に比例する
        // 実測のスタック消費は1要素あたり約175〜256バイトのため、1024バイトのキー列なら最悪時も1MiBを十分に下回る
        // [InputTable]の構築後では手遅れになるため、パーサへ渡す前に全行を検査する
        for (index, line) in contents.components(separatedBy: .newlines).enumerated() {
            // 変換エンジンのフォークと同じく、空白だけの行と空列を除いた列数が2未満の行は無視する
            // 空列を除いた後の先頭2列をキー・値として検査し、残りの列は検査対象にしない
            guard !line.trimmingCharacters(in: .whitespaces).isEmpty else { continue }
            let columns = line.split(separator: "\t")
            guard columns.count >= 2 else { continue }
            let keyBytes = columns[0].utf8.count
            guard keyBytes <= TABLE_KEY_COLUMN_BYTE_LIMIT else {
                throw InputTableValidationError.keyColumnTooLong(line: index + 1, bytes: keyBytes)
            }
            // [parseValue]が閉じられていない[{]ごとに残りの列を走査する二乗時間の処理も、解析前に制限する
            let valueBytes = columns[1].utf8.count
            guard valueBytes <= TABLE_VALUE_COLUMN_BYTE_LIMIT else {
                throw InputTableValidationError.valueColumnTooLong(line: index + 1, bytes: valueBytes)
            }
        }
        let fd = Array(contents.utf8).withUnsafeBytes { bytes in
            hazkey_sealed_memfd("hazkey-input-table", bytes.baseAddress, bytes.count)
        }
        guard fd >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        defer { close(fd) }
        return try InputStyleManager.loadTable(from: URL(fileURLWithPath: "/proc/self/fd/\(fd)"))
    }

    /// 利用者定義キーマップの内容を解釈する
    ///
    /// タブ区切り1列は無効化、2列以上は入力文字と修飾文字として取り込む
    ///
    /// - Parameter contents: TSVファイルの内容
    /// - Returns: 解釈済みキーマップを返す
    static func parseCustomKeymap(_ contents: String) -> Keymap {
        var keymap: Keymap = [:]
        for line in contents.split(separator: "\n", omittingEmptySubsequences: false) {
            let columns = line.split(separator: "\t", omittingEmptySubsequences: false)
            guard let firstColumn = columns.first, !firstColumn.isEmpty else { continue }
            guard firstColumn.count == 1,
                columns.dropFirst().prefix(2).allSatisfy({ $0.count <= 1 }) else {
                hazkeyLog("Skipping custom keymap line with multi-character key or value: \(line)")
                continue
            }
            guard let key = firstColumn.first else { continue }

            switch columns.count {
            case 1:
                keymap[key] = nil
            case 2...:
                guard let input = columns[1].first else { continue }
                keymap[key] = (input, columns.count > 2 ? columns[2].first : nil)
            default:
                continue
            }
        }
        return keymap
    }

    /// 指定名の入力テーブルを読み込んで登録する
    ///
    /// 区切り表を土台に、有効な入力表を後勝ちで合成する
    ///
    /// 不明な定義や読み込み失敗は飛ばす
    ///
    /// - Parameter tableName: 登録先の入力方式名
    func loadInputTable(tableName: String) {
        var tables: [InputTable] = [compositionSeparatorTable]
        outer: for enabledTable in currentProfile.enabledTables.reversed() {
            let tableToAdd: InputTable
            if enabledTable.isBuiltIn {
                switch enabledTable.filename {
                case "Romaji":
                    tableToAdd = romajiTable
                case "Kana":
                    tableToAdd = kanaTable
                default:
                    debugLog("Unknown built-in input table: \(enabledTable.name)")
                    continue outer
                }
            } else {
                // ユーザ定義入力テーブルを読み込む
                do {
                    tableToAdd = try Self.readValidatedCustomFile(
                        filename: enabledTable.filename, directory: "table", limit: TABLE_FILE_SIZE_LIMIT
                    ) { contents in
                        try Self.loadInputTable(fromBoundedContents: contents)
                    }
                } catch {
                    hazkeyLog("Failed to load custom table \(enabledTable.name): \(error.localizedDescription)")
                    continue outer
                }
            }
            tables.append(tableToAdd)
        }

        let inputTable = InputTable(tables: tables, order: InputTable.Ordering.lastInputWins)
        InputStyleManager.registerInputStyle(table: inputTable, for: tableName)
    }

    /// 直接入力サブモードへ入る文字列を返す
    ///
    /// [Shift]キー同時押下で、直接入力へ切り替える対象文字である
    ///
    /// - Returns: 対象文字の配列を返す
    func getSubModeEntryPointChars() -> [Character] {
        return Array(currentProfile.submodeEntryPointChars)
    }

    /// 有効なニューラル変換モデルを解決し直して準備する
    ///
    /// 起動時と設定適用後の初回打鍵の待ち時間を抑える
    func reloadZenzaiModel() {
        zenzaiModelPath = resolveActiveZenzaiModelPath()
        self.zenzaiAvailable = (ggmlBackendDevices.count > 0) && (zenzaiModelPath != nil)
        applyCPUTiledMatmul()
        applyGPUKeepalive()
    }

    /// CPUの一括行列積 (tiled) の設定をllama.cppへ反映する
    ///
    /// 起動時と設定の適用後に呼ばれ、サーバを再起動せずに切り替わる
    ///
    /// - Note: 推論は同じスレッドで同期的に行うため、CPUのグラフ計算中に切り替わることはない
    /// - Note: 環境変数[GGML_CPU_TILED_MM]より、この設定を優先する
    private func applyCPUTiledMatmul() {
        guard !ggmlBackendDevices.isEmpty else {
            return
        }
        let enabled = currentProfile.zenzaiCpuTiledMatmulEffective
        let applied = setGGMLCPUTiledMatmul(enabled)
        hazkeyLog("[hazkey] CPU tiled matmul: enabled=\(enabled), applied=\(applied)")
    }

    /// GPUのスリープ防止の設定をllama.cppへ反映する
    ///
    /// 利用者の設定[zenzai_gpu_keepalive]と[zenzai_gpu_keepalive_seconds]の実効値を渡す
    ///
    /// - Note: 対象は選択中のデバイスがVulkanのときだけとし、それ以外では解除する
    /// - Note: 環境変数[GGML_VK_KEEPALIVE]が指定されている場合はllama.cpp側が優先する
    private func applyGPUKeepalive() {
        guard !ggmlBackendDevices.isEmpty else {
            return
        }
        let configuredName = currentProfile.zenzaiBackendDeviceName
        let selectedName = configuredName.isEmpty ? "CPU" : configuredName
        let targetsVulkan = ggmlBackendDevices.contains {
            $0.name == selectedName && $0.name.hasPrefix("Vulkan")
        }
        let canApply =
            zenzaiAvailable && currentProfile.zenzaiEnable
            && currentProfile.zenzaiGpuKeepaliveEffective
        guard canApply && targetsVulkan else {
            setGGMLVulkanKeepalive(device: "", seconds: 0)
            return
        }
        setGGMLVulkanKeepalive(
            device: selectedName, seconds: currentProfile.zenzaiGpuKeepaliveSecondsEffective)
    }
}

/// 組み込みキーマップの識別を提供する
extension Hazkey_Config_Profile.EnabledKeymap {
    /// 組み込みキーマップを選ぶ名前である
    ///
    /// 設定画面は、接続中のサーバが知らない組み込みキーマップの[filename]を空で保存するため、空の場合は[name]を使用する
    var builtInIdentifier: String {
        filename.isEmpty ? name : filename
    }

    /// 組み込みの「JIS Kana」かどうかである
    var isJISKana: Bool {
        isBuiltIn && builtInIdentifier == "JIS Kana"
    }
}

/// 設定プロファイルの欠落時実効値を提供する
///
/// 旧設定との互換のため、項目欠落時の代替値を一箇所で定義する
extension Hazkey_Config_Profile {
    /// プロファイル非依存の入力履歴設定[use_profile_independent_history]の実効値である
    ///
    /// 旧設定または項目欠落時はfalseとする (従来動作を維持)
    var useProfileIndependentHistoryEffective: Bool {
        hasUseProfileIndependentHistory ? useProfileIndependentHistory : false
    }

    /// 拡張絵文字候補設定の実効値である
    ///
    /// 旧設定または項目欠落時は、既存動作を維持するためtrueとする
    var extendedEmojiEffective: Bool {
        let mode = specialConversionMode
        return mode.hasExtendedEmoji ? mode.extendedEmoji : true
    }

    /// 記号変換設定[special_conversion_mode.symbol]の実効値である
    ///
    /// 記号候補の繰り上げと補助記号辞書の候補の両方を切り替える
    ///
    /// 旧設定または項目欠落時 (特殊変換の設定全体が無い場合を含む) は既定の無効として扱う
    var symbolConversionEffective: Bool {
        let mode = specialConversionMode
        return mode.hasSymbol ? mode.symbol : false
    }

    /// 住所辞書設定[use_address_dictionary]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の無効として扱う
    var useAddressDictionaryEffective: Bool {
        hasUseAddressDictionary ? useAddressDictionary : false
    }

    /// 工学辞書設定[use_engineering_dictionary]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の無効として扱う
    var useEngineeringDictionaryEffective: Bool {
        hasUseEngineeringDictionary ? useEngineeringDictionary : false
    }

    /// 郵便番号変換設定[use_postal_code_conversion]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の無効として扱う
    var usePostalCodeConversionEffective: Bool {
        hasUsePostalCodeConversion ? usePostalCodeConversion : false
    }

    var useTypoCorrectionEffective: Bool {
        hasUseTypoCorrection ? useTypoCorrection : false
    }

    /// 英字の名前の変換設定[use_roman_name_conversion]の実効値
    ///
    /// 旧設定または項目欠落時は既定の有効として扱う
    ///
    /// 打鍵とかなの対応が違う入力テーブルでは誤検出を防げないため、組み込みのローマ字入力のみの場合に限る
    var romanNameConversionEffective: Bool {
        (hasUseRomanNameConversion ? useRomanNameConversion : true)
            && enabledTables.count == 1 && enabledTables[0].isBuiltIn && enabledTables[0].filename == "Romaji"
    }

    var zenzaiRightContextEffective: Bool {
        hasZenzaiRightContext ? zenzaiRightContext : false
    }

    var zenzaiAlignmentSeparatorEffective: Bool {
        hasZenzaiAlignmentSeparator ? zenzaiAlignmentSeparator : false
    }

    /// CPUの一括行列積設定[zenzai_cpu_tiled_matmul]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の無効として扱う
    var zenzaiCpuTiledMatmulEffective: Bool {
        hasZenzaiCpuTiledMatmul ? zenzaiCpuTiledMatmul : false
    }

    /// GPUのスリープ防止設定[zenzai_gpu_keepalive]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の無効として扱う
    var zenzaiGpuKeepaliveEffective: Bool {
        hasZenzaiGpuKeepalive ? zenzaiGpuKeepalive : false
    }

    /// Nagamochiの訂正履歴の設定[nagamochi_correction_history]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の有効として扱う
    var nagamochiCorrectionHistoryEffective: Bool {
        hasNagamochiCorrectionHistory ? nagamochiCorrectionHistory : true
    }

    /// Nagamochiでユーザ辞書の語を履歴に加える設定[nagamochi_user_dictionary_history]の実効値である
    ///
    /// 旧設定または項目欠落時は既定の有効として扱う
    var nagamochiUserDictionaryHistoryEffective: Bool {
        hasNagamochiUserDictionaryHistory ? nagamochiUserDictionaryHistory : true
    }

    /// GPUのスリープ防止の間隔[zenzai_gpu_keepalive_seconds]の実効値である
    ///
    /// 値があり1〜60秒の範囲内ならその値とし、それ以外は既定の3秒とする
    ///
    /// - Note: 正規化前のプロファイルでも、範囲外の値をllama.cppへ渡さない
    var zenzaiGpuKeepaliveSecondsEffective: Int32 {
        guard hasZenzaiGpuKeepaliveSeconds, (1...60).contains(zenzaiGpuKeepaliveSeconds) else {
            return 3
        }
        return zenzaiGpuKeepaliveSeconds
    }

    /// テンキーの入力設定[keypad_input_mode]の実効値である
    ///
    /// 旧設定または項目欠落時と未設定[UNSPECIFIED]は、従来動作を維持するため[.keypadInputPassthrough]とする
    ///
    /// - Note: サーバは変換にこの値を使わず、フロントエンドがテンキーの文字を決めるために使う
    var keypadInputModeEffective: Hazkey_Config_Profile.KeypadInputMode {
        guard hasKeypadInputMode, keypadInputMode != .unspecified else {
            return .keypadInputPassthrough
        }
        return keypadInputMode
    }
}

/// 利用可能なllama.cpp(GGML)のバックエンドデバイスを列挙する
///
/// バックエンドの探索ディレクトリは、次の優先順位で決める
///
/// 1. 引数backendDirectoryOverride(nil以外の場合)
///
/// 2. 環境変数GGML_BACKEND_DIR
///
/// 3. システム既定値 (配下のlibllama/backends/)
///
/// backendDirectoryOverrideは、安全確認処理がVulkanを含まない隔離配置を指定するために使用する
///
/// 危険と判定した組み合わせの再読み込みを避ける
///
/// - Parameter backendDirectoryOverride: 探索先の上書き (省略時は、環境変数と既定値を使用する)
/// - Returns: 列挙したバックエンドデバイスを返す
func getZenzaiDevices(backendDirectoryOverride: String? = nil) -> [GGMLBackendDevice] {
    var ggmlBackendDirectory =
        backendDirectoryOverride
        ?? ProcessInfo.processInfo.environment["GGML_BACKEND_DIR"]
        ?? (systemLibraryPath + "/libllama/backends/")
    // GGMLはディレクトリ名の末尾に/が必要なため、無ければ補う
    if !ggmlBackendDirectory.hasSuffix("/") {
        ggmlBackendDirectory.append("/")
    }
    loadGGMLBackends(from: ggmlBackendDirectory)

    let backendDevices = enumerateGGMLBackendDevices()
    #if DEBUG
        for device in backendDevices {
            hazkeyLog(
                "GGML Backend Device: \(device.name), Type: \(device.type), Description: \(device.description)"
            )
        }
    #endif
    return backendDevices
}

/// 有効なニューラル変換モデルのパスを探索する
///
/// 探索順は[HAZKEY_ZENZAI_MODEL]の指定、利用者配下のzenzai.gguf、システム配備の順である
///
/// 最初に見つかった通常ファイルを返す
///
/// - Returns: 有効なモデルパスを返して、見つからない場合はnilを返す
func getZenzaiModelPath() -> URL? {
    let systemZenzaiModelPath = URL(fileURLWithPath: systemResourcePath)
        .appendingPathComponent("zenzai.gguf", isDirectory: false)
    let userZenzaiModelPath = HazkeyServerConfig.getDataDirectory()
        .appendingPathComponent("zenzai", isDirectory: true)
        .appendingPathComponent("zenzai.gguf", isDirectory: false)

    let paths: [URL] = [
        ProcessInfo.processInfo.environment["HAZKEY_ZENZAI_MODEL"].map { URL(filePath: $0) },
        userZenzaiModelPath,
        systemZenzaiModelPath,
    ].compactMap { $0 }

    for url in paths {
        if let values = try? url.resourceValues(forKeys: [.isDirectoryKey]),
            values.isDirectory == false
        {
            hazkeyLog(url.path)
            return url
        }
    }
    return nil
}
