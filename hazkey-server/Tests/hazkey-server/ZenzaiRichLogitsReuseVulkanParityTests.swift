import Foundation
import SwiftProtobuf
import XCTest

@testable import hazkey_server

/// リッチ評価のロジット行の使い回しが、同じGPU (Vulkan) 上で全応答を変えないことを確かめる
///
/// [HAZKEY_RICH_LOGITS_REUSE_PARITY_VULKAN]が[1]のときだけ実行されるオプトインのテスト
///
/// 実モデルは[HAZKEY_ZENZAI_MODEL]、要求するデバイス名は[HAZKEY_PARITY_DEVICE] (例: [Vulkan1])、GGMLのバックエンドは[GGML_BACKEND_DIR]で受け取る
///
/// 実行回数は[HAZKEY_PARITY_RUNS] (既定4、2〜4) で先頭から絞れるため、計測用に2を指定できる
///
/// - Note: 実サーババイナリを毎回別プロセスで起動し、[HAZKEY_ZENZAI_RICH_LOGITS_REUSE]だけを変えて応答のバイト列を比べる
/// - Note: 同じプロセスで状態を作り直すと、XCTestのランナーでは[--probe-backends]が失敗してCPUへ縮退し、続く状態ではフォークのVulkan ICDのピン留めでVulkanが読み込まれる
/// - Note: そのため、同じプロセス内の比較はCPUとVulkanの比較になりうる
/// - Note: 子プロセスへ[VK_*]は渡さない (実サーバのバックエンドプローブを利用者の上書き指定とみなさせないため)
final class ZenzaiRichLogitsReuseVulkanParityTests: XCTestCase {
    /// 難読語を含む文 (ローマ字)
    private static let sentences = [
        "keikakuhazusannnakanrideshita",
        "ryoushanoninsikinisogogaatta",
        "joushinisontakusurunohayameyou",
        "hiikinochiimuwoouennsuru",
    ]

    /// 一連の操作で得た応答のバイト列とラベル、および証跡から合算した計数
    private struct RunResult {
        /// 応答のバイト列
        var responses: [Data] = []
        /// 応答のラベル
        var labels: [String] = []
        /// 使い回したトークン数
        var reusedTokens = 0
        /// リッチ評価の推論回数
        var richInferenceCount = 0
        /// 非サジェストの変換応答ごとの候補数
        var nonSuggestCandidateCounts: [Int] = []
    }

    /// モデルのロードに使われたデバイスの証跡
    private struct DeviceEvidence: Equatable {
        /// [using device]から行末までの記述 (空きメモリの値は除く)
        let deviceLine: String
        /// 層のオフロードの[N/N] (該当が無ければ[none])
        let offloadedLayers: String
    }

    /// 事前確認に失敗したことを表す
    ///
    /// [XCTFail]で記録したうえで実行を打ち切るために使う
    private struct Failure: Error, CustomStringConvertible {
        let message: String
        var description: String { message }
    }

    /// リッチな提案の有無それぞれで、使い回しのON/OFFを交互に実行し、応答が一致することを確かめる
    ///
    /// 同じ設定の繰り返し同士の応答も比べ、全実行でモデルのロード先のデバイスが同じであることも確かめる
    ///
    /// - Note: [HAZKEY_RICH_LOGITS_REUSE_PARITY_VULKAN]が[1]でない場合はスキップする
    func testOptInRichLogitsReuseKeepsEveryResponseIdenticalOnVulkan() throws {
        try XCTSkipUnless(
            ProcessInfo.processInfo.environment["HAZKEY_RICH_LOGITS_REUSE_PARITY_VULKAN"] == "1",
            "Set HAZKEY_RICH_LOGITS_REUSE_PARITY_VULKAN=1 to run the Vulkan parity test.")
        let (modelPath, device, runCount) = try requireEnvironment()
        print("Vulkan parity: device=\(device) runs=\(runCount)")

        var evidence: [(run: String, value: DeviceEvidence)] = []
        for richSuggestion in [false, true] {
            var results: [RunResult] = []
            var tags: [String] = []
            let matrixStarted = Date()
            for index in 0..<runCount {
                let reuse = index % 2 == 0
                let tag = "\(reuse ? "ON" : "OFF")#\(index / 2 + 1)"
                let runLabel = "richSuggestion=\(richSuggestion) run=\(tag)"
                let started = Date()
                let outcome: (result: RunResult, deviceEvidence: DeviceEvidence)
                do {
                    outcome = try runOnce(
                        modelPath: modelPath, device: device, richSuggestion: richSuggestion,
                        reuse: reuse)
                } catch {
                    XCTFail("\(runLabel) failed: \(error)")
                    throw error
                }
                print(
                    "Vulkan parity: \(runLabel) "
                        + "elapsed=\(String(format: "%.2f", Date().timeIntervalSince(started)))s "
                        + "richInference=\(outcome.result.richInferenceCount) "
                        + "reusedTokens=\(outcome.result.reusedTokens) "
                        + "device=\(outcome.deviceEvidence.deviceLine) "
                        + "offloaded=\(outcome.deviceEvidence.offloadedLayers)")
                results.append(outcome.result)
                tags.append(tag)
                evidence.append((runLabel, outcome.deviceEvidence))
            }
            compare(
                results: results, tags: tags, richSuggestion: richSuggestion)
            print(
                "Vulkan parity: richSuggestion=\(richSuggestion) runs=\(runCount) "
                    + "matrix=\(String(format: "%.2f", Date().timeIntervalSince(matrixStarted)))s")
        }
        verifyDeviceEvidenceIsIdentical(evidence)
    }

    // MARK: - 環境

    /// 実行に必要な環境変数を読み、満たさなければ失敗する
    ///
    /// - Returns: モデルのパス、要求するデバイス名、実行回数
    /// - Throws: いずれかが欠けている場合
    private func requireEnvironment() throws -> (String, String, Int) {
        let environment = ProcessInfo.processInfo.environment
        guard let modelPath = environment["HAZKEY_ZENZAI_MODEL"], !modelPath.isEmpty,
            FileManager.default.fileExists(atPath: modelPath)
        else {
            XCTFail("HAZKEY_ZENZAI_MODEL must point to an existing Zenzai model file")
            throw Failure(message: "HAZKEY_ZENZAI_MODEL is missing or does not exist")
        }
        guard let device = environment["HAZKEY_PARITY_DEVICE"], !device.isEmpty else {
            XCTFail("HAZKEY_PARITY_DEVICE must name the Vulkan device to require (for example Vulkan1)")
            throw Failure(message: "HAZKEY_PARITY_DEVICE is missing")
        }
        guard let backendDirectory = environment["GGML_BACKEND_DIR"], !backendDirectory.isEmpty else {
            XCTFail("GGML_BACKEND_DIR must point at the GGML backends of the real hardware build")
            throw Failure(message: "GGML_BACKEND_DIR is missing")
        }
        let runCount = min(max(Int(environment["HAZKEY_PARITY_RUNS"] ?? "") ?? 4, 2), 4)
        return (modelPath, device, runCount)
    }

    // MARK: - 1回分の実行

    /// 別プロセスのサーバを起動し、設定の適用・全シーケンスの実行・事前確認を1回分行う
    ///
    /// 失敗した場合はサーバのログの末尾を添えて投げる
    ///
    /// - Parameters:
    ///   - modelPath: モデルのパス
    ///   - device: 要求するデバイス名
    ///   - richSuggestion: リッチな提案を使うかどうか
    ///   - reuse: ロジット行を使い回すかどうか
    /// - Returns: 応答と証跡の計数、モデルのロードに使われたデバイスの証跡
    /// - Throws: 起動・RPC・事前確認のいずれかに失敗した場合
    private func runOnce(
        modelPath: String, device: String, richSuggestion: Bool, reuse: Bool
    ) throws -> (result: RunResult, deviceEvidence: DeviceEvidence) {
        let session = try RealServerSession.launch(
            modelPath: modelPath, reuse: reuse, extraEnvironment: [:])
        defer { session.cleanup() }
        print(
            "Vulkan parity: server executable=\(session.executablePath) pid=\(session.launchedPID)")
        do {
            let leaked = session.launchedEnvironment.keys.filter { $0.hasPrefix("VK_") }
            guard leaked.isEmpty else {
                throw Failure(message: "the child process received \(leaked.sorted())")
            }
            try setProfile(
                session: session, modelPath: modelPath, device: device,
                richSuggestion: richSuggestion)
            try verifyDeviceEnumeration(session: session, device: device)
            var result = try collectResponses(session: session)
            let deviceEvidence = try verifyServerLog(session: session, device: device)
            try verifyPerfEvidence(session: session, reuse: reuse, into: &result)
            try verifyNonSuggestCandidates(result)
            try session.shutdown()
            return (result, deviceEvidence)
        } catch {
            throw Failure(
                message: "\(error)\nserver.log tail (last 40 lines):\n"
                    + session.serverLogTail(lines: 40))
        }
    }

    /// テスト用のプロファイルを送り、サーバが受理したことを確かめる
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - modelPath: モデルのパス
    ///   - device: 要求するデバイス名
    ///   - richSuggestion: リッチな提案を使うかどうか
    /// - Throws: 設定が受理されなかった場合
    private func setProfile(
        session: RealServerSession, modelPath: String, device: String, richSuggestion: Bool
    ) throws {
        var profile = HazkeyServerConfig.genDefaultConfig()
        profile.useInputHistory = true
        profile.useUserDictionary = false
        profile.useRichCandidates = true
        profile.useRichSuggestion = richSuggestion
        profile.zenzaiEnable = true
        profile.zenzaiBackendDeviceName = device
        profile.zenzaiRightContext = true
        profile.zenzaiAlignmentSeparator = true
        profile.useTypoCorrection = false
        profile.specialConversionMode = .init()
        profile.useZenzaiCustomWeight = true
        profile.zenzaiWeightPath = modelPath

        var request = Hazkey_RequestEnvelope()
        request.setConfig = Hazkey_Config_SetConfig.with { $0.profiles = [profile] }
        let response = try session.send(request)
        guard response.status == .success else {
            throw Failure(
                message: "setConfig was rejected: status=\(response.status) "
                    + "message=\(response.errorMessage)")
        }
    }

    /// サーバが要求したデバイスを列挙していて、プローブで縮退していないことを確かめる
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - device: 要求するデバイス名
    /// - Throws: デバイスが列挙されない、または縮退している場合
    private func verifyDeviceEnumeration(session: RealServerSession, device: String) throws {
        var request = Hazkey_RequestEnvelope()
        request.getConfig = Hazkey_Config_GetConfig()
        let response = try session.send(request)
        guard response.status == .success else {
            throw Failure(
                message: "getConfig failed: status=\(response.status) "
                    + "message=\(response.errorMessage)")
        }
        let config = response.currentConfig
        let names = config.availableZenzaiBackendDevices.map(\.name)
        guard names.contains(device) else {
            throw Failure(
                message: "availableZenzaiBackendDevices does not contain the requested device; "
                    + "requested=\(device) available=\(names) "
                    + "zenzaiGpuProbeFallback=\(config.zenzaiGpuProbeFallback)")
        }
        guard !config.zenzaiGpuProbeFallback else {
            throw Failure(
                message: "zenzaiGpuProbeFallback=true; requested=\(device) available=\(names)")
        }
    }

    /// 一連の要求を送り、応答のバイト列を集める
    ///
    /// 設定の要求 (setConfig/getConfig) はXDGのパスを含むため、比較の対象に含めない
    ///
    /// - Parameter session: 起動済みのサーバ
    /// - Returns: 応答のバイト列とラベル
    /// - Throws: いずれかの要求が失敗した場合
    private func collectResponses(session: RealServerSession) throws -> RunResult {
        var result = RunResult()
        func send(
            _ label: String, _ build: (inout Hazkey_RequestEnvelope) -> Void
        ) throws -> Hazkey_ResponseEnvelope {
            var request = Hazkey_RequestEnvelope()
            build(&request)
            let data = try session.sendRaw(request)
            let response = try Hazkey_ResponseEnvelope(serializedBytes: data)
            guard response.status == .success else {
                throw Failure(
                    message: "RPC \(label) failed: status=\(response.status) "
                        + "message=\(response.errorMessage)")
            }
            result.responses.append(data)
            result.labels.append(label)
            return response
        }
        for round in 0..<2 {
            for sentence in Self.sentences {
                let tag = "r\(round) \(sentence)"
                _ = try send("\(tag) new") { $0.newComposingText = .init() }
                _ = try send("\(tag) context") {
                    $0.setContext = .with { $0.context = "今日の日記。と思う。"; $0.anchor = 6 }
                }
                for character in sentence {
                    _ = try send("\(tag) input \(character)") {
                        $0.inputChar = .with { $0.text = String(character) }
                    }
                    _ = try send("\(tag) hiragana") { $0.getHiraganaWithCursor = .init() }
                    _ = try send("\(tag) suggest") { $0.getCandidates = .with { $0.isSuggest = true } }
                }
                let convert = try send("\(tag) convert") {
                    $0.getCandidates = .with { $0.isSuggest = false }
                }
                result.nonSuggestCandidateCounts.append(convert.candidates.candidates.count)
                _ = try send("\(tag) cursor -3") { $0.moveCursor = .with { $0.offset = -3 } }
                let convertMid = try send("\(tag) convert mid") {
                    $0.getCandidates = .with { $0.isSuggest = false }
                }
                result.nonSuggestCandidateCounts.append(convertMid.candidates.candidates.count)
                _ = try send("\(tag) cursor +3") { $0.moveCursor = .with { $0.offset = 3 } }
                let convertEnd = try send("\(tag) convert end") {
                    $0.getCandidates = .with { $0.isSuggest = false }
                }
                result.nonSuggestCandidateCounts.append(convertEnd.candidates.candidates.count)
                _ = try send("\(tag) adjust -1") { $0.adjustClauseBoundary = .with { $0.offset = -1 } }
                _ = try send("\(tag) adjust +2") { $0.adjustClauseBoundary = .with { $0.offset = 2 } }
                // 先頭候補で確定し終えるまで繰り返す (候補が無くなったら止める)
                for step in 0..<8 {
                    let hiragana = try send("\(tag) commit \(step) hiragana") {
                        $0.getHiraganaWithCursor = .init()
                    }
                    let remaining = hiragana.textWithCursor
                    if (remaining.beforeCursosr + remaining.onCursor + remaining.afterCursor).isEmpty {
                        break
                    }
                    let candidates = try send("\(tag) commit \(step) candidates") {
                        $0.getCandidates = .with { $0.isSuggest = false }
                    }
                    if candidates.candidates.candidates.isEmpty { break }
                    _ = try send("\(tag) commit \(step) complete") {
                        $0.prefixComplete = .with { $0.index = 0 }
                    }
                }
                _ = try send("\(tag) delete new") { $0.newComposingText = .init() }
                for character in sentence.prefix(6) {
                    _ = try send("\(tag) delete input \(character)") {
                        $0.inputChar = .with { $0.text = String(character) }
                    }
                }
                _ = try send("\(tag) delete candidates") {
                    $0.getCandidates = .with { $0.isSuggest = false }
                }
                _ = try send("\(tag) delete learning") {
                    $0.deleteCandidateLearningData = .with { $0.index = 0 }
                }
            }
        }
        return result
    }

    /// モデルのロードに使われたバックエンドが、要求したデバイスであることをログで確かめる
    ///
    /// 設定の適用 (setConfig) の後に起きる最後のモデルロードの区間だけを見る
    ///
    /// 起動直後のロードは既定のプロファイル (CPU) で行われるため、区間を最後に絞る
    ///
    /// [CPU]以外を要求した場合は、Vulkanのデバイス名であり、0より大きい全層のGPUへのオフロードが報告されることも確かめる
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - device: 要求するデバイス名
    /// - Returns: ロードに使われたデバイスと層のオフロードの証跡
    /// - Throws: バックエンドが読み込まれていない、または別のデバイスで動いている場合
    private func verifyServerLog(
        session: RealServerSession, device: String
    ) throws -> DeviceEvidence {
        let log = session.serverLog()
        guard !log.contains("no backends are loaded") else {
            throw Failure(message: "the server log reports that no backends are loaded")
        }
        let segments = modelLoadSegments(in: log)
        let loads = segments.filter { segment in
            let text = segment.joined(separator: "\n")
            return text.contains("load_tensors:") || !offloadedLayerCounts(in: text).isEmpty
        }
        guard let load = loads.last else {
            throw Failure(
                message: "the server log has no model load segment with load_tensors: or "
                    + "offloaded layers; the device line cannot be attributed to the setConfig load")
        }
        let segmentText = load.joined(separator: "\n")
        guard let rawLine = load.first(where: { $0.contains("using device") }) else {
            throw Failure(message: "the last model load segment has no \"using device\" line")
        }
        guard let name = usingDeviceName(in: rawLine) else {
            throw Failure(
                message: "the \"using device\" line does not follow the device name with a space "
                    + "or \"(\": \(rawLine)")
        }
        guard name == device else {
            throw Failure(
                message: "the model was loaded on \(name) instead of the requested \(device); "
                    + "line: \(rawLine)")
        }
        let counts = offloadedLayerCounts(in: segmentText)
        let fullyOffloaded = counts.first(where: { $0.0 == $0.1 && $0.0 > 0 })
        if device != "CPU" {
            guard name.range(of: "^Vulkan[0-9]+$", options: .regularExpression) != nil else {
                throw Failure(
                    message: "the requested device \(device) is not a Vulkan device name "
                        + "(Vulkan followed by digits)")
            }
            guard fullyOffloaded != nil else {
                throw Failure(
                    message: "the last model load segment has no \"offloaded N/N layers to GPU\" "
                        + "line with N>0; found \(counts.map { "\($0.0)/\($0.1)" })")
            }
        }
        return DeviceEvidence(
            deviceLine: normalizedDeviceLine(rawLine),
            offloadedLayers: fullyOffloaded.map { "\($0.0)/\($0.1)" } ?? "none")
    }

    /// 全実行のデバイスの証跡が同一であることを確かめる
    ///
    /// - Parameter evidence: 実行順のラベルと証跡
    private func verifyDeviceEvidenceIsIdentical(
        _ evidence: [(run: String, value: DeviceEvidence)]
    ) {
        guard let baseline = evidence.first else {
            XCTFail("no run recorded the device used for the model load")
            return
        }
        for entry in evidence.dropFirst() where entry.value != baseline.value {
            XCTAssertEqual(
                entry.value, baseline.value,
                "\(entry.run) used a different device than \(baseline.run)")
        }
    }

    /// ログをモデルのロードごとの区間に切り分ける
    ///
    /// [llama_prepare_model_devices]の行から、次の同じ行または末尾までを1つの区間とする
    ///
    /// - Parameter log: サーバのログ
    /// - Returns: 区間ごとの行の配列
    private func modelLoadSegments(in log: String) -> [[String]] {
        var segments: [[String]] = []
        var current: [String]?
        for line in log.split(separator: "\n", omittingEmptySubsequences: false) {
            let text = String(line)
            if text.contains("llama_prepare_model_devices") {
                if let existing = current { segments.append(existing) }
                current = [text]
            } else if current != nil {
                current?.append(text)
            }
        }
        if let existing = current { segments.append(existing) }
        return segments
    }

    /// [using device]に続く名前と、その直後の空白または開き括弧からデバイス名を読む
    ///
    /// 名前の直後が空白または開き括弧であることを要求し、[Vulkan1]が[Vulkan10]に一致しないようにする
    ///
    /// - Parameter line: [using device]を含む行
    /// - Returns: デバイス名 (形が違う場合はnil)
    private func usingDeviceName(in line: String) -> String? {
        guard
            let regex = try? NSRegularExpression(pattern: "using device ([^\\s(]+)[ (]")
        else { return nil }
        let range = NSRange(line.startIndex..<line.endIndex, in: line)
        guard let match = regex.firstMatch(in: line, range: range),
            let nameRange = Range(match.range(at: 1), in: line)
        else { return nil }
        return String(line[nameRange])
    }

    /// [using device]の行から、ログの接頭辞と空きメモリの記述を除く
    ///
    /// 空きメモリの値は実行ごとに変わるため、デバイスの同一性の比較から外す
    ///
    /// - Parameter line: [using device]を含む行
    /// - Returns: [using device]から行末までの記述
    private func normalizedDeviceLine(_ line: String) -> String {
        guard let range = line.range(of: "using device ") else { return line }
        return String(line[range.lowerBound...]).replacingOccurrences(
            of: "\\s+-\\s+[0-9]+ MiB free\\s*$", with: "", options: .regularExpression)
    }

    /// ログから層のオフロードの記述を集める
    ///
    /// - Parameter log: サーバのログ
    /// - Returns: オフロードした層と全体の層の組の配列
    private func offloadedLayerCounts(in log: String) -> [(Int, Int)] {
        var counts: [(Int, Int)] = []
        var searchRange = log.startIndex..<log.endIndex
        while let range = log.range(
            of: "offloaded ([0-9]+)/([0-9]+) layers to GPU", options: .regularExpression,
            range: searchRange)
        {
            let numbers = log[range].split(whereSeparator: { !$0.isNumber }).compactMap { Int($0) }
            if numbers.count >= 2 {
                counts.append((numbers[0], numbers[1]))
            }
            searchRange = range.upperBound..<log.endIndex
        }
        return counts
    }

    /// 性能証跡から、リッチ評価と使い回しが実際に起きたことを確かめる
    ///
    /// 推論が走った getCandidates のイベントだけを対象にし、計数の欠落は0とみなさない
    ///
    /// - Parameters:
    ///   - session: 起動済みのサーバ
    ///   - reuse: ロジット行を使い回す設定だったかどうか
    ///   - result: 合算した計数を書き込む結果
    /// - Throws: 証跡の形式が違う、リッチ評価が起きていない、または使い回しの有無が設定と違う場合
    private func verifyPerfEvidence(
        session: RealServerSession, reuse: Bool, into result: inout RunResult
    ) throws {
        for event in try session.perfEvents() where event["type"] as? String == "getCandidates" {
            guard let counters = event["counters"] as? [String: Any] else {
                throw Failure(message: "a getCandidates perf event has no counters object")
            }
            guard counters["zenzai_rich_inference_count"] != nil else { continue }
            let sequence = event["seq"].map { "\($0)" } ?? "?"
            result.richInferenceCount += try integer(
                counters, key: "zenzai_rich_inference_count", sequence: sequence)
            result.reusedTokens += try integer(
                counters, key: "zenzai_rich_reused_tokens", sequence: sequence)
        }
        guard result.richInferenceCount > 0 else {
            throw Failure(message: "perf evidence has no zenzai_rich_inference_count; the rich path did not run")
        }
        if reuse {
            guard result.reusedTokens > 0 else {
                throw Failure(message: "perf evidence shows no reused tokens while reuse is enabled")
            }
        } else {
            guard result.reusedTokens == 0 else {
                throw Failure(
                    message: "perf evidence shows \(result.reusedTokens) reused tokens while reuse is disabled")
            }
        }
    }

    /// 計数のオブジェクトから整数の値を読む
    ///
    /// キーの欠落と真偽値は0とみなさず、性能証跡の形式の違反として扱う
    ///
    /// - Parameters:
    ///   - counters: 計数のオブジェクト
    ///   - key: 計数のキー
    ///   - sequence: 診断に添える要求の番号
    /// - Returns: 整数の値
    /// - Throws: キーが無い、または値が真偽値か整数でない場合
    private func integer(
        _ counters: [String: Any], key: String, sequence: String
    ) throws -> Int {
        guard let value = counters[key] else {
            throw Failure(
                message: "perf evidence for getCandidates #\(sequence) has no \(key)")
        }
        guard let number = value as? NSNumber,
            String(cString: number.objCType) != "c"
        else {
            throw Failure(
                message: "perf evidence for getCandidates #\(sequence) has a non-integer \(key): "
                    + "\(value)")
        }
        return number.intValue
    }

    /// 非サジェストの変換応答が候補を返していることを確かめる
    ///
    /// - Parameter result: 1回分の結果
    /// - Throws: 変換の応答が1件も無い、または候補が全て空の場合
    private func verifyNonSuggestCandidates(_ result: RunResult) throws {
        guard !result.nonSuggestCandidateCounts.isEmpty else {
            throw Failure(message: "no non-suggest conversion response was collected")
        }
        guard let emptyIndex = result.nonSuggestCandidateCounts.firstIndex(where: { $0 == 0 }) else {
            return
        }
        throw Failure(
            message: "non-suggest conversion #\(emptyIndex) returned no candidates; "
                + "the run produced nothing to compare")
    }

    // MARK: - 比較

    /// 基準の実行 (ON#1) と他の実行の応答をバイト列で比べる
    ///
    /// - Parameters:
    ///   - results: 実行順の結果
    ///   - tags: 実行順のラベル
    ///   - richSuggestion: リッチな提案を使ったかどうか
    private func compare(results: [RunResult], tags: [String], richSuggestion: Bool) {
        guard let baseline = results.first else {
            XCTFail("richSuggestion=\(richSuggestion): no run was collected")
            return
        }
        for index in results.indices.dropFirst() {
            let current = results[index]
            let comparison =
                index % 2 == 0
                ? "same setting repeat \(tags[0]) vs \(tags[index])"
                : "ON vs OFF \(tags[0]) vs \(tags[index])"
            guard baseline.responses.count == current.responses.count else {
                XCTFail(
                    "richSuggestion=\(richSuggestion) run=\(tags[index]) \(comparison): "
                        + "response count differs (\(baseline.responses.count) vs \(current.responses.count))")
                continue
            }
            let mismatches = baseline.responses.indices.filter {
                baseline.responses[$0] != current.responses[$0]
            }
            guard !mismatches.isEmpty else { continue }
            for responseIndex in mismatches.prefix(20) {
                let detail = diagnostics(
                    baseline: baseline.responses[responseIndex],
                    current: current.responses[responseIndex])
                let label = baseline.labels[responseIndex]
                XCTFail(
                    "richSuggestion=\(richSuggestion) run=\(tags[index]) "
                        + "response #\(responseIndex) (\(label)): \(comparison); \(detail)")
            }
            if mismatches.count > 20 {
                XCTFail(
                    "richSuggestion=\(richSuggestion) run=\(tags[index]) \(comparison): "
                        + "\(mismatches.count) responses differ; "
                        + "\(mismatches.count - 20) more were not listed")
            }
        }
    }

    /// 不一致した応答の候補の先頭を、比較用の文字列にする
    ///
    /// - Parameters:
    ///   - baseline: 基準の応答
    ///   - current: 比較する応答
    /// - Returns: 候補テキストの先頭5件の対比 (候補が無い応答では件数のみ)
    private func diagnostics(baseline: Data, current: Data) -> String {
        let baselineTexts = candidateTexts(baseline)
        let currentTexts = candidateTexts(current)
        guard !baselineTexts.isEmpty || !currentTexts.isEmpty else {
            return "no candidate text (counts \(baselineTexts.count) vs \(currentTexts.count))"
        }
        return "candidates: baseline=\(baselineTexts.prefix(5)) vs run=\(currentTexts.prefix(5))"
    }

    /// 応答から候補の表記を読む
    ///
    /// - Parameter data: 応答のバイト列
    /// - Returns: 候補の表記 (デコードできない場合は空)
    private func candidateTexts(_ data: Data) -> [String] {
        guard let response = try? Hazkey_ResponseEnvelope(serializedBytes: data) else { return [] }
        return response.candidates.candidates.map(\.text)
    }
}
