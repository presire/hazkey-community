import Foundation
import Glibc
import KanaKanjiConverterModule

/// テスト専用のリクエスト計測シンク
///
/// [HAZKEY_PERF_EVIDENCE]がファイルを指定するときだけ生成される
///
/// 有効でない場合sharedはnilになり計測は行わない
///
/// - Note: テスト証跡のための常駐記録器であり通常動作には影響しない
final class PerfProbe: @unchecked Sendable {
    /// 1リクエスト分の計測値
    ///
    /// リクエスト種別名と開始時刻 (ナノ秒) を保持する
    ///
    /// - Note: begin(type:)が生成しfinish(_:)が消費する
    struct RequestMeasurement {
        /// リクエスト種別名
        fileprivate let type: String
        /// 開始時刻の単調時計値 (ナノ秒)
        fileprivate let startedAt: UInt64
    }

    /// AKKC呼び出しを積む枠
    ///
    /// 本変換と本変換以外の呼び出しを別の証跡のキーへ積む
    enum CallBucket {
        /// 本変換の枠
        case main
        /// 本変換以外の呼び出しの枠
        case aux
    }

    /// 1つの枠へ積むAKKC呼び出しの値
    private struct BucketAccumulator {
        /// 区間の壁時計の和 (ナノ秒)
        var callNanoseconds: UInt64 = 0
        /// AKKCが回収した推論時間の和 (ナノ秒)
        var inferenceNanoseconds: UInt64 = 0
        /// 呼び出しごとに回収したAKKCの計数
        var counters: [ZenzInferencePerfCounters] = []
    }

    /// 初回の参照時に生成する計測器
    ///
    /// [HAZKEY_PERF_EVIDENCE]が設定された場合のみ生成し、未設定や空文字ではnilになる
    private static let instance: PerfProbe? = makeIfEnabled()

    /// プロセス全体で共有する計測器
    ///
    /// 計測が無効の場合と、証跡の書き込みに失敗した後はnilになる
    static var shared: PerfProbe? {
        guard let instance, !instance.hasStopped else { return nil }
        return instance
    }

    /// 証跡ファイルへの書き込みハンドル
    private let fileHandle: FileHandle
    /// 計測状態を守る排他ロック
    private let lock = NSLock()
    /// 書き込みに失敗し、証跡の出力を停止したかどうか
    private var isStopped = false
    /// 書き込み済みイベントの通番
    private var sequence = 0
    /// 段階別所要時間の集計(ミリ秒)
    private var stages: [String: Double] = [:]
    /// 直近に記録したZenzai動作モード
    private var zenzai: String?
    /// 回数の集計 (1要求分。空の場合は証跡に書かない)
    private var counters: [String: Int] = [:]
    /// 本変換の枠へ積んだAKKC呼び出し
    private var mainBucket = BucketAccumulator()
    /// 本変換以外の枠へ積んだAKKC呼び出し
    private var auxBucket = BucketAccumulator()

    /// 証跡ファイルを開く
    ///
    /// 存在しない場合は空ファイルを作成し末尾に追記できる状態で開く
    ///
    /// 開けない場合はNSLogで記録してnilを返す
    ///
    /// - Parameter path: 証跡ファイルのパス
    /// - Note: 失敗時は呼び出し側のmakeIfEnabled()がnilを返す
    private init?(path: String) {
        let fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0o600)
        guard fd >= 0 else {
            hazkeyLog("Failed to open HAZKEY_PERF_EVIDENCE: errno \(errno); evidence output disabled")
            return nil
        }
        var info = stat()
        guard fstat(fd, &info) == 0, (info.st_mode & S_IFMT) == S_IFREG,
            info.st_uid == getuid(), info.st_nlink == 1, fchmod(fd, 0o600) == 0
        else {
            NSLog("HAZKEY_PERF_EVIDENCE is not a private regular file; evidence output disabled")
            close(fd)
            return nil
        }
        fileHandle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }

    /// ファイルハンドルを閉じる
    deinit {
        try? fileHandle.close()
    }

    /// 証跡の出力を停止したかどうかを排他ロックを取得して返す
    private var hasStopped: Bool {
        lock.lock()
        defer { lock.unlock() }
        return isStopped
    }

    /// ペイロード種別を短い要求名に変換する
    ///
    /// 未設定はnoneを返す
    ///
    /// - Parameter payload: 変換対象の要求ペイロード
    /// - Returns: 証跡に記録する要求名
    static func payloadType(_ payload: Hazkey_RequestEnvelope.OneOf_Payload?) -> String {
        switch payload {
        case .setContext: return "setContext"
        case .newComposingText: return "newComposingText"
        case .inputChar: return "inputChar"
        case .modifierEvent: return "modifierEvent"
        case .deleteLeft: return "deleteLeft"
        case .deleteRight: return "deleteRight"
        case .prefixComplete: return "prefixComplete"
        case .acceptPrediction: return "acceptPrediction"
        case .moveCursor: return "moveCursor"
        case .adjustClauseBoundary: return "adjustClauseBoundary"
        case .getHiraganaWithCursor: return "getHiraganaWithCursor"
        case .getComposingString: return "getComposingString"
        case .getCandidates: return "getCandidates"
        case .getCurrentInputMode: return "getCurrentInputMode"
        case .saveLearningData: return "saveLearningData"
        case .getConfig: return "getConfig"
        case .setConfig: return "setConfig"
        case .clearAllHistory_p: return "clearAllHistory"
        case .reloadZenzaiModel: return "reloadZenzaiModel"
        case .getDefaultProfile: return "getDefaultProfile"
        // 学習履歴の操作をそれぞれの要求名で記録する
        case .getLearningHistory: return "getLearningHistory"
        case .deleteLearningEntries: return "deleteLearningEntries"
        case .deleteCandidateLearningData: return "deleteCandidateLearningData"
        case .toggleZenzai: return "toggleZenzai"
        case .commitComposition: return "commitComposition"
        case .undoLastCommit: return "undoLastCommit"
        case .unpinCandidate: return "unpinCandidate"
        case .toggleFullwidthDirect: return "toggleFullwidthDirect"
        case .none:
            return "none"
        }
    }

    /// 計測を開始する
    ///
    /// 段階集計とZenzai記録とAKKC呼び出しの枠を初期化して開始時刻を刻む
    ///
    /// - Parameter type: 記録する要求名
    /// - Returns: 開始時刻を持つ計測値
    func begin(type: String) -> RequestMeasurement {
        // 起動時のウォームアップや前の要求の失敗の残りを回収して捨てる
        _ = ZenzInferencePerf.shared.consumeElapsedNanoseconds()
        _ = ZenzInferencePerf.shared.consumeCounters()
        lock.lock()
        stages = [:]
        zenzai = nil
        counters = [:]
        mainBucket = BucketAccumulator()
        auxBucket = BucketAccumulator()
        lock.unlock()
        return RequestMeasurement(type: type, startedAt: now())
    }

    /// 現在時刻をナノ秒で返す
    ///
    /// DispatchTimeの単調時計値を用いる
    ///
    /// - Returns: 起動起点からの経過ナノ秒
    func now() -> UInt64 {
        DispatchTime.now().uptimeNanoseconds
    }

    /// 指定時刻から現在までの経過時間をミリ秒で返す
    ///
    /// - Parameter start: 開始時刻 (ナノ秒)
    /// - Returns: 経過時間 (ミリ秒)
    func elapsedMilliseconds(since start: UInt64) -> Double {
        milliseconds(from: start, to: now())
    }

    /// 段階別の所要時間を加算する
    ///
    /// - Parameters:
    ///   - name: 証跡のstagesに書くキー
    ///   - milliseconds: 加算する時間 (ミリ秒)
    ///   非有限の値は0にせず欠測として書かない
    func addStage(_ name: String, milliseconds: Double) {
        guard milliseconds.isFinite else { return }
        lock.lock()
        let updated = stages[name, default: 0] + milliseconds
        if updated.isFinite {
            stages[name] = updated
        }
        lock.unlock()
    }

    /// 回数を1要求分の集計へ加算する
    ///
    /// - Parameters:
    ///   - name: 証跡のcountersに書くキー
    ///   - value: 加算する回数
    func addCount(_ name: String, _ value: Int = 1) {
        lock.lock()
        counters[name, default: 0] += value
        lock.unlock()
    }

    /// 本体からAKKCへの最外の呼び出しを計測する
    ///
    /// [PerfProbe.shared]がnilの場合は計測せずに本体のみを呼び出す
    ///
    /// - Parameters:
    ///   - bucket: 値を積む枠
    ///   - body: 計測するAKKCの呼び出し
    /// - Returns: bodyの戻り値
    ///   区間の壁時計とAKKCが回収する推論時間と計数を同じ枠へ積む
    static func akkcCall<T>(_ bucket: CallBucket, _ body: () throws -> T) rethrows -> T {
        guard let probe = shared else {
            return try body()
        }
        return try probe.measureAKKCCall(bucket, body)
    }

    /// AKKC呼び出しの区間を測り、終わりに回収した値を指定の枠へ積む
    ///
    /// - Parameters:
    ///   - bucket: 値を積む枠
    ///   - body: 計測するAKKCの呼び出し
    /// - Returns: bodyの戻り値
    private func measureAKKCCall<T>(_ bucket: CallBucket, _ body: () throws -> T) rethrows -> T {
        let startedAt = now()
        defer {
            let elapsed = now() &- startedAt
            let inferenceNanoseconds = ZenzInferencePerf.shared.consumeElapsedNanoseconds()
            let callCounters = ZenzInferencePerf.shared.consumeCounters()
            lock.lock()
            switch bucket {
            case .main:
                mainBucket.callNanoseconds &+= elapsed
                mainBucket.inferenceNanoseconds &+= inferenceNanoseconds
                mainBucket.counters.append(callCounters)
            case .aux:
                auxBucket.callNanoseconds &+= elapsed
                auxBucket.inferenceNanoseconds &+= inferenceNanoseconds
                auxBucket.counters.append(callCounters)
            }
            lock.unlock()
        }
        return try body()
    }

    /// 候補生成の段階時間を記録する
    ///
    /// [user_dictionary_reload_ms]と[candidate_generation_ms]を確定する
    ///
    /// Zenzai動作モード文字列も同時に保持する
    ///
    /// - Parameters:
    ///   - userDictionaryStartedAt: ユーザ辞書再読込の開始時刻 (ナノ秒)
    ///   - userDictionaryFinishedAt: ユーザ辞書再読込の終了時刻 (ナノ秒)
    ///   - candidateStartedAt: 候補生成の開始時刻 (ナノ秒)
    ///   - zenzai: Zenzai動作モード文字列
    ///   Zenzaiの推論時間と計数は[akkcCall(_:_:)]の本変換の枠へ積む
    func recordCandidateStages(
        userDictionaryStartedAt: UInt64,
        userDictionaryFinishedAt: UInt64,
        candidateStartedAt: UInt64,
        zenzai: String
    ) {
        let finishedAt = now()
        lock.lock()
        stages["user_dictionary_reload_ms"] = milliseconds(from: userDictionaryStartedAt, to: userDictionaryFinishedAt)
        stages["candidate_generation_ms"] = milliseconds(from: candidateStartedAt, to: finishedAt)
        self.zenzai = zenzai
        lock.unlock()
    }

    /// 回数を1要求分の集計に記録する (同じ名前は上書きする)
    ///
    /// - Parameters:
    ///   - name: 証跡のcountersに書くキー
    ///   - value: 回数
    func recordCount(_ name: String, _ value: Int) {
        lock.lock()
        counters[name] = value
        lock.unlock()
    }

    /// Zenzaiの推論の内訳を証跡のキーへ対応付ける
    private static func counterValues(_ counters: ZenzInferencePerfCounters) -> [String: Int] {
        [
            "zenzai_inference_count": counters.inferenceCount,
            "zenzai_fed_tokens": counters.fedTokenCount,
            "zenzai_reused_tokens": counters.reusedTokenCount,
            "zenzai_reading_state_prepared_count": counters.readingStatePreparedCount,
            "zenzai_reading_state_hit_count": counters.readingStateHitCount,
            "zenzai_evaluation_count": counters.evaluationCount,
            "zenzai_redraft_count": counters.redraftCount,
            "zenzai_retry_count": counters.retryCount,
            "zenzai_draft_count": counters.draftCount,
            "zenzai_alternative_draft_count": counters.alternativeDraftCount,
            "zenzai_evaluation_cache_hit": counters.evaluationCacheHitCount,
            "zenzai_evaluation_cache_miss": counters.evaluationCacheMissCount,
            "zenzai_resolved_conversion_cache_hit": counters.resolvedConversionCacheHitCount,
            "zenzai_resolved_conversion_cache_miss": counters.resolvedConversionCacheMissCount,
            "zenzai_draft_cache_hit": counters.draftConversionCacheHitCount,
            "zenzai_draft_cache_miss": counters.draftConversionCacheMissCount,
            "zenzai_prompt_token_cache_hit": counters.promptTokenCacheHitCount,
            "zenzai_prompt_token_cache_miss": counters.promptTokenCacheMissCount,
            "zenzai_rich_inference_count": counters.richInferenceCount,
            "zenzai_rich_fed_tokens": counters.richFedTokenCount,
            "zenzai_rich_reused_tokens": counters.richReusedTokenCount,
            "zenzai_rich_fully_reused_count": counters.richFullyReusedCount,
        ]
    }

    /// 呼び出しごとに回収したAKKCの計数を項目ごとに足し合わせる
    ///
    /// - Parameter values: 回収した計数の一覧
    /// - Returns: 項目ごとの合計
    private static func summedCounters(_ values: [ZenzInferencePerfCounters]) -> ZenzInferencePerfCounters {
        var total = ZenzInferencePerfCounters()
        for value in values {
            total.inferenceCount += value.inferenceCount
            total.fedTokenCount += value.fedTokenCount
            total.reusedTokenCount += value.reusedTokenCount
            total.readingStatePreparedCount += value.readingStatePreparedCount
            total.readingStateHitCount += value.readingStateHitCount
            total.evaluationCount += value.evaluationCount
            total.redraftCount += value.redraftCount
            total.retryCount += value.retryCount
            total.draftCount += value.draftCount
            total.alternativeDraftCount += value.alternativeDraftCount
            total.draftNanoseconds &+= value.draftNanoseconds
            total.vocabScanNanoseconds &+= value.vocabScanNanoseconds
            total.evaluationCacheHitCount += value.evaluationCacheHitCount
            total.evaluationCacheMissCount += value.evaluationCacheMissCount
            total.resolvedConversionCacheHitCount += value.resolvedConversionCacheHitCount
            total.resolvedConversionCacheMissCount += value.resolvedConversionCacheMissCount
            total.draftConversionCacheHitCount += value.draftConversionCacheHitCount
            total.draftConversionCacheMissCount += value.draftConversionCacheMissCount
            total.promptTokenCacheHitCount += value.promptTokenCacheHitCount
            total.promptTokenCacheMissCount += value.promptTokenCacheMissCount
            total.richInferenceCount += value.richInferenceCount
            total.richFedTokenCount += value.richFedTokenCount
            total.richReusedTokenCount += value.richReusedTokenCount
            total.richFullyReusedCount += value.richFullyReusedCount
            total.richInferenceNanoseconds &+= value.richInferenceNanoseconds
            total.llamaPerf.add(value.llamaPerf)
            total.llamaPerfUnavailableCount += value.llamaPerfUnavailableCount
            total.llamaWaitUnmeasuredCount += value.llamaWaitUnmeasuredCount
            total.llamaMemoryOpNanoseconds &+= value.llamaMemoryOpNanoseconds
            total.dicdataUpdateNanoseconds &+= value.dicdataUpdateNanoseconds
            total.latticeNanoseconds &+= value.latticeNanoseconds
            total.latticeAllCount += value.latticeAllCount
            total.latticeNoChangeCount += value.latticeNoChangeCount
            total.latticeAfterCompleteCount += value.latticeAfterCompleteCount
            total.latticeChangedCount += value.latticeChangedCount
            total.zenzaiLatticeCount += value.zenzaiLatticeCount
            total.processResultNanoseconds &+= value.processResultNanoseconds
            total.neuralPredictionNanoseconds &+= value.neuralPredictionNanoseconds
            total.modelLoadNanoseconds &+= value.modelLoadNanoseconds
            total.modelCacheHitCount += value.modelCacheHitCount
            total.modelLoadCount += value.modelLoadCount
            total.modelLoadFailureCount += value.modelLoadFailureCount
            total.tokenizeNanoseconds &+= value.tokenizeNanoseconds
            total.tokenizeRetryCount += value.tokenizeRetryCount
            total.richAssembleNanoseconds &+= value.richAssembleNanoseconds
            total.checkpointNanoseconds &+= value.checkpointNanoseconds
            total.checkpointCount += value.checkpointCount
            total.nagamochiTermsNanoseconds &+= value.nagamochiTermsNanoseconds
            total.deadlineExpiredCount += value.deadlineExpiredCount
            total.readingLength = max(total.readingLength, value.readingLength)
            total.zenzaiSearchNanoseconds &+= value.zenzaiSearchNanoseconds
            total.constraintNanoseconds &+= value.constraintNanoseconds
            total.latticePrepareNanoseconds &+= value.latticePrepareNanoseconds
            total.candidateBuildNanoseconds &+= value.candidateBuildNanoseconds
            total.evaluationNanoseconds &+= value.evaluationNanoseconds
            total.constraintGiveUpCount += value.constraintGiveUpCount
        }
        return total
    }

    /// AKKCの段階時間を証跡のstagesへ加える
    ///
    /// - Parameters:
    ///   - perf: 足し合わせたAKKCの計数
    ///   - prefix: キーの前置き
    ///   - includeZero: 0の項目も書くかどうか
    ///   - stages: 書き込み先のstages
    private static func appendAKKCStages(
        _ perf: ZenzInferencePerfCounters,
        prefix: String,
        includeZero: Bool,
        into stages: inout [String: Double]
    ) {
        let entries: [(String, UInt64)] = [
            ("dicdata_update_ms", perf.dicdataUpdateNanoseconds),
            ("lattice_ms", perf.latticeNanoseconds),
            ("process_result_ms", perf.processResultNanoseconds),
            ("model_load_ms", perf.modelLoadNanoseconds),
            ("tokenize_ms", perf.tokenizeNanoseconds),
            ("checkpoint_ms", perf.checkpointNanoseconds),
            ("nagamochi_terms_ms", perf.nagamochiTermsNanoseconds),
            ("rich_assemble_ms", perf.richAssembleNanoseconds),
            ("neural_prediction_ms", perf.neuralPredictionNanoseconds),
            ("zenzai_search_ms", perf.zenzaiSearchNanoseconds),
            ("constraint_ms", perf.constraintNanoseconds),
            ("lattice_prepare_ms", perf.latticePrepareNanoseconds),
            ("candidate_build_ms", perf.candidateBuildNanoseconds),
            ("evaluation_ms", perf.evaluationNanoseconds),
        ]
        for (name, nanoseconds) in entries where includeZero || nanoseconds != 0 {
            stages[prefix + name] = milliseconds(nanoseconds)
        }
    }

    /// AKKCの回数を証跡のcountersへ加える
    ///
    /// - Parameters:
    ///   - perf: 足し合わせたAKKCの計数
    ///   - prefix: キーの前置き
    ///   - includeZero: 0の項目も書くかどうか
    ///   - counters: 書き込み先のcounters
    private static func appendAKKCCounters(
        _ perf: ZenzInferencePerfCounters,
        prefix: String,
        includeZero: Bool,
        into counters: inout [String: Int]
    ) {
        let entries: [(String, Int)] = [
            ("lattice_all_count", perf.latticeAllCount),
            ("lattice_no_change_count", perf.latticeNoChangeCount),
            ("lattice_after_complete_count", perf.latticeAfterCompleteCount),
            ("lattice_changed_count", perf.latticeChangedCount),
            ("lattice_zenzai_count", perf.zenzaiLatticeCount),
            ("model_cache_hit_count", perf.modelCacheHitCount),
            ("model_load_count", perf.modelLoadCount),
            ("model_load_failure_count", perf.modelLoadFailureCount),
            ("checkpoint_count", perf.checkpointCount),
            ("tokenize_retry_count", perf.tokenizeRetryCount),
            ("reading_length", perf.readingLength),
            ("constraint_give_up_count", perf.constraintGiveUpCount),
        ]
        for (name, value) in entries where includeZero || value != 0 {
            counters[prefix + name] = value
        }
    }

    /// llama.cppの段階の名前 (llama_hz_phaseの順)
    private static let llamaPhaseNames = [
        "batch", "reserve", "memory_update", "output_reserve", "set_inputs",
        "build", "alloc", "compute", "output", "get_logits", "state_io",
    ]

    /// llama.cppの計時を証跡のstagesへ加える
    ///
    /// 待機の計測が欠測の場合は待機のキーを書かない
    ///
    /// - Parameters:
    ///   - perf: 足し合わせたAKKCの計数
    ///   - prefix: キーの前置き
    ///   - stages: 書き込み先のstages
    private static func appendLlamaStages(
        _ perf: ZenzInferencePerfCounters,
        prefix: String,
        into stages: inout [String: Double]
    ) {
        let llama = perf.llamaPerf
        let waitMeasured = perf.llamaWaitMeasured
        stages[prefix + "api_ms"] = milliseconds(llama.apiNanoseconds)
        if waitMeasured {
            stages[prefix + "wait_ms"] = milliseconds(llama.waitNanoseconds)
        }
        var phaseTotal: UInt64 = 0
        var waitTotal: UInt64 = 0
        for (index, name) in llamaPhaseNames.enumerated() {
            let phaseNanoseconds = index < llama.phaseNanoseconds.count ? llama.phaseNanoseconds[index] : 0
            phaseTotal &+= phaseNanoseconds
            stages[prefix + name + "_ms"] = milliseconds(phaseNanoseconds)
            if waitMeasured {
                let waitNanoseconds =
                    index < llama.phaseWaitNanoseconds.count ? llama.phaseWaitNanoseconds[index] : 0
                waitTotal &+= waitNanoseconds
                stages[prefix + "wait_" + name + "_ms"] = milliseconds(waitNanoseconds)
            }
        }
        let otherNanoseconds = Int64(clamping: llama.apiNanoseconds) - Int64(clamping: phaseTotal)
        stages[prefix + "other_ms"] = Double(otherNanoseconds) / 1_000_000
        if waitMeasured {
            let waitOtherNanoseconds = Int64(clamping: llama.waitNanoseconds) - Int64(clamping: waitTotal)
            stages[prefix + "wait_other_ms"] = Double(waitOtherNanoseconds) / 1_000_000
        }
        stages[prefix + "cpu_split_ms"] = milliseconds(llama.cpuSplitNanoseconds)
        stages[prefix + "memory_op_ms"] = milliseconds(perf.llamaMemoryOpNanoseconds)
        if llama.gpuSpansMeasured >= 1 {
            stages[prefix + "gpu_span_ms"] = milliseconds(llama.gpuSpanNanoseconds)
        }
    }

    /// llama.cppの回数を証跡のcountersへ加える
    ///
    /// - Parameters:
    ///   - perf: 足し合わせたAKKCの計数
    ///   - prefix: キーの前置き
    ///   - includeZero: 0の項目も書くかどうか
    ///   - counters: 書き込み先のcounters
    private static func appendLlamaCounters(
        _ perf: ZenzInferencePerfCounters,
        prefix: String,
        includeZero: Bool,
        into counters: inout [String: Int]
    ) {
        let llama = perf.llamaPerf
        let entries: [(String, Int)] = [
            ("api_calls", llama.apiCalls),
            ("ubatch_count", llama.ubatchCount),
            ("graph_build_count", llama.graphBuildCount),
            ("graph_reuse_count", llama.graphReuseCount),
            ("split_count", llama.splitCount),
            ("cpu_split_count", llama.cpuSplitCount),
            ("gpu_spans_measured", llama.gpuSpansMeasured),
            ("gpu_spans_missing", llama.gpuSpansMissing),
            ("wait_measured", perf.llamaWaitMeasured ? 1 : 0),
        ]
        for (name, value) in entries where includeZero || value != 0 {
            counters[prefix + name] = value
        }
    }

    /// 1件分の証跡をJSON1行で書き込む
    ///
    /// 時刻差から総所要時間を算出し通番と要求名と段階集計を1行にする
    ///
    /// Zenzai記録がある場合のみ追加し、最後に改行 (0x0A) を付ける
    ///
    /// 書き込みに失敗した場合は1回のみ記録し、以後の証跡の出力を停止する
    ///
    /// - Parameter measurement: begin(type:)が返した計測値
    ///   本変換とそれ以外のAKKC呼び出しの値を枠ごとに証跡へ書く
    func finish(_ measurement: RequestMeasurement) {
        let finishedAt = now()
        // ログの出力の待機をロックの区間に含めないため、ロックの解放後に記録する
        var writeFailure: (any Error)?
        defer {
            if let writeFailure {
                hazkeyLog(
                    "Failed to write HAZKEY_PERF_EVIDENCE: \(writeFailure); evidence output disabled until restart")
            }
        }
        lock.lock()
        defer { lock.unlock() }
        guard !isStopped else { return }
        sequence += 1

        var eventStages = stages
        var eventCounters = counters
        let main = mainBucket
        let aux = auxBucket
        let mainCounters = Self.summedCounters(main.counters)
        let auxCounters = Self.summedCounters(aux.counters)

        // 本変換の枠のAKKC呼び出しはZenzaiのON / OFFに関わらず常に書く
        eventStages["akkc_call_ms"] = Self.milliseconds(main.callNanoseconds)
        Self.appendAKKCStages(mainCounters, prefix: "akkc_", includeZero: true, into: &eventStages)
        Self.appendAKKCCounters(mainCounters, prefix: "akkc_", includeZero: true, into: &eventCounters)
        eventCounters["typo_budget_cut_count"] = eventCounters["typo_budget_cut_count"] ?? 0

        if zenzai == "on" {
            eventStages["zenzai_inference_ms"] = Self.milliseconds(main.inferenceNanoseconds)
            eventStages["zenzai_draft_ms"] = Self.milliseconds(mainCounters.draftNanoseconds)
            eventStages["zenzai_vocab_scan_ms"] = Self.milliseconds(mainCounters.vocabScanNanoseconds)
            eventStages["zenzai_rich_inference_ms"] = Self.milliseconds(mainCounters.richInferenceNanoseconds)
            eventCounters.merge(Self.counterValues(mainCounters)) { _, new in new }
            eventCounters["zenzai_deadline_expired_count"] = mainCounters.deadlineExpiredCount
            if mainCounters.llamaPerfAvailable {
                Self.appendLlamaStages(mainCounters, prefix: "llama_", into: &eventStages)
                Self.appendLlamaCounters(
                    mainCounters, prefix: "llama_", includeZero: true, into: &eventCounters)
            }
        }

        // 本変換以外の枠は、0でない項目と推論かllamaの呼び出しがあった時のもののみ書く
        if aux.callNanoseconds > 0 {
            eventStages["aux_akkc_call_ms"] = Self.milliseconds(aux.callNanoseconds)
        }
        Self.appendAKKCStages(auxCounters, prefix: "aux_akkc_", includeZero: false, into: &eventStages)
        Self.appendAKKCCounters(auxCounters, prefix: "aux_akkc_", includeZero: false, into: &eventCounters)
        let auxHadInference =
            auxCounters.llamaPerf.apiCalls > 0
            || auxCounters.llamaMemoryOpNanoseconds > 0
            || aux.inferenceNanoseconds > 0
            || auxCounters.llamaPerfUnavailableCount > 0
        if auxHadInference {
            eventStages["aux_zenzai_inference_ms"] = Self.milliseconds(aux.inferenceNanoseconds)
            eventStages["aux_zenzai_draft_ms"] = Self.milliseconds(auxCounters.draftNanoseconds)
            eventStages["aux_zenzai_vocab_scan_ms"] = Self.milliseconds(auxCounters.vocabScanNanoseconds)
            eventStages["aux_zenzai_rich_inference_ms"] = Self.milliseconds(auxCounters.richInferenceNanoseconds)
            for (name, value) in Self.counterValues(auxCounters) where value != 0 {
                eventCounters["aux_" + name] = value
            }
            if auxCounters.deadlineExpiredCount != 0 {
                eventCounters["aux_zenzai_deadline_expired_count"] = auxCounters.deadlineExpiredCount
            }
            if auxCounters.llamaPerfAvailable {
                Self.appendLlamaStages(auxCounters, prefix: "aux_llama_", into: &eventStages)
                Self.appendLlamaCounters(
                    auxCounters, prefix: "aux_llama_", includeZero: false, into: &eventCounters)
            }
        }

        let line = Self.encodeEvent(
            sequence: sequence, type: measurement.type,
            totalMilliseconds: milliseconds(from: measurement.startedAt, to: finishedAt),
            stages: eventStages, counters: eventCounters, zenzai: zenzai)
        do {
            // write(_:)は失敗時にプロセスを異常終了させるため使用しない
            try fileHandle.write(contentsOf: Data(line.utf8))
        } catch {
            isStopped = true
            writeFailure = error
            // 利用者が証跡を削除した時に、サーバの再起動を待たずに空き容量を戻す
            try? fileHandle.close()
        }
    }

    /// 証跡の1件をキーの昇順のJSONの1行にする
    ///
    /// LinuxのJSONSerializationは層ごとの切り分けのキーを含む記録で1件あたり約1msかかり、応答までの時間がL1として計上されるため、直接組み立てる
    ///
    /// - Parameters:
    ///   - sequence: 通番
    ///   - type: 要求の種類
    ///   - totalMilliseconds: 要求の処理時間 (ミリ秒)
    ///   - stages: 段階ごとの時間
    ///   - counters: 回数、空の場合は書かない
    ///   - zenzai: ZenzaiのON / OFF、nilの場合は書かない
    /// - Returns: 改行で終わるJSONの1行
    private static func encodeEvent(
        sequence: Int, type: String, totalMilliseconds: Double,
        stages: [String: Double], counters: [String: Int], zenzai: String?
    ) -> String {
        var line = "{"
        if !counters.isEmpty {
            line += "\"counters\":{"
            line += counters.sorted { $0.key < $1.key }.map { "\(jsonString($0.key)):\($0.value)" }.joined(separator: ",")
            line += "},"
        }
        line += "\"seq\":\(sequence),\"stages\":{"
        line += stages.sorted { $0.key < $1.key }.map { "\(jsonString($0.key)):\($0.value)" }.joined(separator: ",")
        line += "},\"total_ms\":\(totalMilliseconds),\"type\":\(jsonString(type))"
        if let zenzai {
            line += ",\"zenzai\":\(jsonString(zenzai))"
        }
        return line + "}\n"
    }

    /// 文字列をJSONの文字列リテラルにする
    ///
    /// - Parameter value: 変換する文字列
    /// - Returns: 引用符で囲み、引用符・逆斜線・制御文字をエスケープした文字列
    private static func jsonString(_ value: String) -> String {
        var escaped = "\""
        for scalar in value.unicodeScalars {
            switch scalar {
            case "\"": escaped += "\\\""
            case "\\": escaped += "\\\\"
            case _ where scalar.value < 0x20: escaped += String(format: "\\u%04x", scalar.value)
            default: escaped.unicodeScalars.append(scalar)
            }
        }
        return escaped + "\""
    }

    /// 環境変数が指定するときだけ計測器を作る
    ///
    /// [HAZKEY_PERF_EVIDENCE]が未設定や空文字の場合はnilを返す
    ///
    /// - Returns: 有効な場合の計測器、無効な場合はnil
    private static func makeIfEnabled() -> PerfProbe? {
        guard let path = ProcessInfo.processInfo.environment["HAZKEY_PERF_EVIDENCE"], !path.isEmpty else {
            return nil
        }
        return PerfProbe(path: path)
    }

    /// ナノ秒をミリ秒に変換する
    ///
    /// - Parameter nanoseconds: 時間 (ナノ秒)
    /// - Returns: ミリ秒単位の時間
    private static func milliseconds(_ nanoseconds: UInt64) -> Double {
        Double(nanoseconds) / 1_000_000
    }

    /// 単調時計の経過時間をミリ秒に変換する
    ///
    /// - Parameter duration: 経過時間
    /// - Returns: ミリ秒単位の時間
    static func milliseconds(_ duration: ContinuousClock.Duration) -> Double {
        let components = duration.components
        return Double(components.seconds) * 1000 + Double(components.attoseconds) / 1_000_000_000_000_000
    }

    /// ナノ秒差をミリ秒に変換する
    ///
    /// - Parameters:
    ///   - from: 開始時刻(ナノ秒)
    ///   - to: 終了時刻(ナノ秒)
    /// - Returns: ミリ秒単位の差
    private func milliseconds(from start: UInt64, to end: UInt64) -> Double {
        Double(end - start) / 1_000_000
    }
}
