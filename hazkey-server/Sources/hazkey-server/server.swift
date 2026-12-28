import Foundation
import Glibc

/// 所有者と権限を確認してランタイムディレクトリを選ぶ
enum ServerRuntimeDirectory {
    static func select(environment: [String: String], uid: uid_t = getuid()) -> String {
        validatedXDGDirectory(environment: environment, uid: uid) ?? "/tmp/hazkey-community-runtime-\(uid)"
    }

    static func validatedXDGDirectory(environment: [String: String], uid: uid_t = getuid()) -> String? {
        if let path = environment["XDG_RUNTIME_DIR"], path.hasPrefix("/") {
            var info = stat()
            if stat(path, &info) == 0, isPrivateDirectory(info, uid: uid) { return path }
        }
        return nil
    }

    /// 既存のフォールバックはシンボリックリンクを辿らずに検証する
    static func prepare(_ path: String, uid: uid_t = getuid()) throws {
        if mkdir(path, 0o700) == 0 { return }
        guard errno == EEXIST else {
            throw SocketError.readFailed("Failed to create runtime directory", errno)
        }
        var info = stat()
        guard lstat(path, &info) == 0, isPrivateDirectory(info, uid: uid) else {
            throw SocketError.readFailed("Untrusted runtime directory: \(path)", EACCES)
        }
    }

    private static func isPrivateDirectory(_ info: stat, uid: uid_t) -> Bool {
        (info.st_mode & S_IFMT) == S_IFDIR && info.st_uid == uid && (info.st_mode & 0o077) == 0
    }
}

/// SocketManagerDelegateに準拠したサーバ本体
///
/// 起動時の排他ロックとソケット待受と全接続のセッション管理を担う
///
/// 変換エンジン自体はHazkeySharedResourcesに置き、全接続で共有する
class HazkeyServer: SocketManagerDelegate {
    /// 実行中プロセスの排他ロックを管理する
    ///
    /// ロックファイルの取得と強制置換を担当する
    private let processManager: ProcessManager
    /// Unixドメインソケットの待受と送受信を担当する
    ///
    /// デリゲートに自身を設定して使用する
    private var socketManager: SocketManager
    /// 全接続で共有される変換エンジンと設定と学習状態
    ///
    /// ロック取得後に1度だけ生成される
    ///
    /// - Note: 通常はロック取得後に生成するが、テストからは差し替えて使う
    var shared: HazkeySharedResources?
    /// クライアントfdをキーとした接続単位の入力セッション
    ///
    /// サーバループはシングルスレッドのため通常のDictionaryで十分である
    private var sessions: [Int32: HazkeyServerState] = [:]
    /// 最後に要求を処理した時刻
    private var lastRequestTime = ContinuousClock.now

    /// ランタイムディレクトリのパス
    ///
    /// [XDG_RUNTIME_DIR]から導出し、未設定時はフォールバックを使う
    private let runtimeDir: URL
    private let usesFallbackRuntimeDirectory: Bool
    /// ソケットファイルのパス
    ///
    /// ランタイムディレクトリ直下のサーバ名とUIDから作られる
    private let socketPath: String
    /// ロックファイルのパス
    ///
    /// ランタイムディレクトリ直下のサーバ名とUIDから作られる
    private let lockFilePath: String

    /// パスを組み立ててProcessManagerとSocketManagerを生成する
    ///
    /// [XDG_RUNTIME_DIR]が未設定の場合は、一時ディレクトリへのフォールバックを使う
    ///
    /// - Note: デリゲートに自身を設定する
    init() {
        let uid = getuid()
        let environment = ProcessInfo.processInfo.environment
        let trustedRuntimePath = ServerRuntimeDirectory.validatedXDGDirectory(environment: environment, uid: uid)
        let runtimePath = trustedRuntimePath ?? "/tmp/hazkey-community-runtime-\(uid)"
        self.usesFallbackRuntimeDirectory = trustedRuntimePath == nil
        self.runtimeDir = URL(fileURLWithPath: runtimePath, isDirectory: true)

        self.socketPath = "\(runtimeDir.path)/hazkey-community-server.\(uid).sock"
        self.lockFilePath = "\(runtimeDir.path)/hazkey-community-server.\(uid).lock"

        self.processManager = ProcessManager(lockFilePath: lockFilePath)
        self.socketManager = SocketManager(socketPath: socketPath)
        socketManager.delegate = self
    }

    /// コマンドライン引数を調べて強制置換の有無を返す
    ///
    /// [-r]または[--replace]が含まれる場合に真を返す
    ///
    /// - Returns: 強制置換が指定された場合は真、無い場合は偽
    func parseCommandLineArguments() -> Bool {
        let arguments = CommandLine.arguments
        for arg in arguments {
            if arg == "-r" || arg == "--replace" {
                return true
            }
        }
        return false
    }

    /// サーバを起動してメインループに入る
    ///
    /// ランタイムディレクトリの作成と排他ロックの取得と共有状態の生成とソケットの準備を順に行う
    ///
    /// 実行中の別サーバがいる場合は想定内のため静かに戻る
    ///
    /// ニューラル変換モデルを先に温めておき、最初の打鍵を速くする
    ///
    /// 終了時に学習データを保存する
    ///
    /// - Throws: ランタイムディレクトリの作成やソケットの準備に失敗した場合
    /// - Note: ウォームアップ中はソケットがlisten済みのため、接続は待機列で待つ
    func start() throws {
        let forceRestart = parseCommandLineArguments()
        if usesFallbackRuntimeDirectory {
            do { try ServerRuntimeDirectory.prepare(runtimeDir.path) }
            catch {
                hazkeyLog("Failed to prepare runtime directory: \(error)")
                exit(1)
            }
        }
        do {
            try processManager.tryLock(force: forceRestart)
        } catch ProcessManagerError.anotherInstanceRunning {
            // 別のサーバが既に動作している (ログはtryLock()内で出力済み)
            // 想定内のため、エラーにせず終了する
            return
        } catch {
            hazkeyLog("Failed to start hazkey-community-server: \(error)")
            exit(1)
        }
        self.shared = HazkeySharedResources(emojiDictionaryURL: nil)
        try socketManager.setupSocket()
        // サーバ起動時に、ニューラル変換モデルをウォームアップする
        // 初回の推論ではモデルのロードとバックエンド(Vulkan)のデバイス・パイプライン初期化が走るため、
        // メインループの開始前に済ませて、最初の打鍵が遅くならないようにする
        //
        // この時点でソケットはlisten済みのため、ウォームアップ中に接続したクライアントは接続待ちキュー(バックログ)で待機し、拒否されない
        if let shared {
            NSLog("Warming up the neural conversion model...")
            let warmup = shared.reloadZenzaiModel()
            if warmup.status == .failed {
                hazkeyLog("[hazkey] \(warmup.errorMessage)")
            } else {
                NSLog("Neural conversion model warmup finished.")
            }
        }
        // メインループ開始
        NSLog("start listening...")
        socketManager.startListening()
        // プロセス終了処理 (全接続の保留確定を解決してから学習データを保存する)
        // 切断の通知が無い接続の部分確定も記録する
        shared?.recordAllNagamochiCompositions()
        let _ = shared?.saveLearningData()
    }

    /// 受信データを対応する接続のセッションへ振り分ける
    ///
    /// セッションに対応するProtocolHandlerを作り、要求1件を処理する
    ///
    /// セッションが無いfdからの要求は破棄する
    ///
    /// - Parameters:
    ///   - manager: 通知元のSocketManager
    ///   - data: 受信した要求バイト列
    ///   - clientFd: 送信元クライアントのfd
    /// - Returns: 応答バイト列、セッションが無い場合は空である
    func socketManager(_ manager: SocketManager, didReceiveData data: Data, from clientFd: Int32)
        -> Data
    {
        guard let session = sessions[clientFd] else {
            hazkeyLog("No session for client fd \(clientFd); dropping request.")
            return Data()
        }
        defer { lastRequestTime = .now }
        // ProtocolHandlerは薄いラッパーで要求ごとに生成され、自身は状態を持たない
        return ProtocolHandler(state: session).processProto(data: data)
    }

    /// 接続に対応する入力セッションを生成する
    ///
    /// 同じfdに古いセッションが残る場合は先に破棄する
    ///
    /// OSが閉じた直後のfd番号を再利用するためである
    ///
    /// - Parameters:
    ///   - manager: 通知元のSocketManager
    ///   - clientFd: 接続したクライアントのfd
    func socketManager(_ manager: SocketManager, clientDidConnect clientFd: Int32) {
        guard let shared else { return }
        // fd再利用への対策:
        // OSは閉じたばかりの接続と同じfd番号を新しい接続に割り当てることがある
        // 新規セッションを作る前に、このfdに結び付く古いセッションを破棄しておく
        sessions.removeValue(forKey: clientFd)?.close()
        sessions[clientFd] = HazkeyServerState(shared: shared)
        hazkeyLog("Session created for client fd \(clientFd) (\(sessions.count) active)")
    }

    /// 組成が空のセッションだけを、接続上限時の回収対象として許可する
    ///
    /// - Parameters:
    ///   - manager: 問い合わせ元のSocketManager
    ///   - clientFd: 回収候補のクライアントfd
    /// - Returns: 未確定の組成が無ければtrue
    func socketManager(_ manager: SocketManager, canReclaimIdleClient clientFd: Int32) -> Bool {
        sessions[clientFd]?.composingText.value.isEmpty ?? true
    }

    /// Nagamochiの先読みの予約か、訂正履歴の積み直しが残っているかどうか
    var hasIdleWork: Bool {
        shared?.converter.hasReadingReservation == true || canRebuildNagamochiHistory
    }

    /// 訂正履歴の積み直しが残っていて、打鍵を待たせずに進められるかどうか (入力が止まっている間のみtrueにする)
    private var canRebuildNagamochiHistory: Bool {
        shared?.converter.needsNagamochiHistoryRebuild == true && .now - lastRequestTime >= .milliseconds(500)
    }

    /// 要求が無い間に、次の打鍵に備えた先読みか、訂正履歴の1件の積み直しを実行する
    func socketManagerDidBecomeIdle() {
        guard let shared else { return }
        if shared.converter.hasReadingReservation {
            shared.prepareReadingState()
        } else {
            shared.rebuildNagamochiHistoryStep()
        }
    }

    /// 切断された接続のセッションを破棄して学習データを保存する
    ///
    /// - Parameters:
    ///   - manager: 通知元のSocketManager
    ///   - clientFd: 切断したクライアントのfd
    func socketManager(_ manager: SocketManager, clientDidDisconnect clientFd: Int32) {
        guard let session = sessions.removeValue(forKey: clientFd) else { return }
        session.close()
        // 当該接続の保留確定だけをclose()で解決し、他の接続の保留確定は維持したまま永続化する
        let _ = shared?.persistLearningData()
        hazkeyLog("Session closed for client fd \(clientFd) (\(sessions.count) active)")
    }
}
