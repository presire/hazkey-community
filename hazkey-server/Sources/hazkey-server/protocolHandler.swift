import Foundation
import SwiftProtobuf

/// 要求を対応する処理へ振り分ける薄いディスパッチャ
///
/// 接続単位のHazkeyServerStateを持ち、自身は要求ごとの状態を持たない
///
/// 要求1件ごとに生成して使い捨てる
class ProtocolHandler {
    /// 振り分け先の接続単位のサーバ状態
    ///
    /// 変換と設定の実処理はここに委譲する
    private let state: HazkeyServerState

    /// 処理対象のサーバ状態を保持する
    ///
    /// - Parameter state: この接続のサーバ状態
    init(state: HazkeyServerState) {
        self.state = state
    }

    /// 要求バイト列を解析して対応する処理を呼び出す
    ///
    /// [set_config]や[get_config]や[delete_learning_entries]を含む全要求を扱う
    ///
    /// 解析に失敗した場合は失敗応答を返す
    ///
    /// 応答には[config_revision]を付けて返す
    ///
    /// - Parameter data: 要求エンベロープのバイト列
    /// - Returns: 応答エンベロープのバイト列、応答の生成に失敗した場合は空である
    /// - Note: 計測はPerfProbeを通して行う
    /// - Warning: ペイロード未設定の要求は失敗応答になる
    func processProto(data: Data) -> Data {
        let query: Hazkey_RequestEnvelope
        let response: Hazkey_ResponseEnvelope

        do {
            query = try Hazkey_RequestEnvelope(serializedBytes: data)
        } catch {
            hazkeyLog("Failed to parse protobuf: \(error)")
            response = Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Failed to parse protobuf: \(error)"
            }
            return serializeResult(unserialized: response)
        }

        let measurement = PerfProbe.shared?.begin(type: PerfProbe.payloadType(query.payload))
        defer {
            if let measurement {
                PerfProbe.shared?.finish(measurement)
            }
        }

        switch query.payload {
        case .setContext(let req):
            response = state.setContext(
                surroundingText: req.context, anchorIndex: Int(req.anchor))
        case .newComposingText:
            response = state.createComposingTextInstanse()
        case .inputChar(let req):
            response = state.inputChar(
                inputString: req.text, bypassKeymap: req.bypassKeymap, jisKanaKey: req.jisKanaKey)
        case .modifierEvent(let req):
            response = state.processModifierEvent(modifier: req.modType, event: req.eventType)
        case .deleteLeft:
            response = state.deleteLeft()
        case .deleteRight:
            response = state.deleteRight()
        case .prefixComplete(let req):
            response = state.completePrefix(candidateIndex: Int(req.index))
        case .acceptPrediction(let req):
            response = state.acceptPrediction(candidateIndex: Int(req.index))
        case .moveCursor(let req):
            response = state.moveCursor(offset: Int(req.offset))
        case .adjustClauseBoundary(let req):
            response = state.adjustClauseBoundary(offset: Int(req.offset))
        case .getHiraganaWithCursor:
            response = state.getHiraganaWithCursor()
        case .getComposingString(let req):
            response = state.getComposingString(
                charType: req.charType, currentPreedit: req.currentPreedit)
        case .getCandidates(let req):
            response = state.getCandidates(is_suggest: req.isSuggest)
        case .getCurrentInputMode:
            response = state.getCurrentInputMode()
        case .toggleFullwidthDirect:
            response = state.toggleFullwidthDirect()
        case .saveLearningData:
            response = state.saveLearningData()
        case .getConfig:
            response = state.serverConfig.getCurrentConfig()
        case .setConfig(let req):
            response = state.serverConfig.setCurrentConfig(
                req.fileHashes, req.profiles, state: state)
        case .clearAllHistory_p:
            response = state.clearProfileLearningData()
        case .reloadZenzaiModel:
            // モデルのファイルを置き換えた後に呼ばれるため、同じパスでも読み直させる
            state.shared.releaseZenzaiModel()
            response = state.reloadZenzaiModel()
        case .getDefaultProfile:
            response = HazkeyServerConfig.getDefaultProfile()
        case .getLearningHistory(let req):
            do {
                let result = try state.listLearningEntries(
                    query: req.query, offset: req.offset, limit: req.limit)
                response = Hazkey_ResponseEnvelope.with {
                    $0.status = .success
                    $0.getLearningHistoryResult.entries = result.entries
                    $0.getLearningHistoryResult.totalCount = UInt32(result.totalCount)
                }
            } catch {
                response = Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Failed to list learning history: \(error)"
                }
            }
        case .deleteLearningEntries(let req):
            do {
                // エントリは(reading, word)をキーにまとめた行であり、各表記の全CID変種を削除する
                let deletedCount = try state.forgetLearningSurfaces(
                    req.entries.map { ($0.reading, $0.word) })
                response = Hazkey_ResponseEnvelope.with {
                    $0.status = .success
                    $0.deleteLearningEntriesResult.deletedCount = deletedCount
                }
            } catch {
                response = Hazkey_ResponseEnvelope.with {
                    $0.status = .failed
                    $0.errorMessage = "Failed to forget learning history: \(error)"
                }
            }
        case .deleteCandidateLearningData(let req):
            response = state.deleteCandidateLearningData(candidateIndex: Int(req.index))
        case .toggleZenzai:
            response = state.serverConfig.toggleZenzai()
            // 無効から有効へ戻した時に、以前の固定を復活させない
            state.releaseStalePin(for: state.composingText.value)
        case .commitComposition(let req):
            response = state.commitComposition(
                kind: req.kind, candidateIndex: Int(req.candidateIndex),
                committedText: req.committedText)
        case .undoLastCommit(let req):
            response = state.undoLastCommit(
                expectedCommittedText: req.expectedCommittedText,
                restoreLiveConversion: req.restoreLiveConversion)
        case .unpinCandidate:
            response = state.unpinCandidate()
        case .none:
            NSLog("Payload not specified")
            response = Hazkey_ResponseEnvelope.with {
                $0.status = .failed
                $0.errorMessage = "Payload not specified"
            }
        }
        return serializeResult(unserialized: response)
    }

    /// 応答に[config_revision]を付けてバイト列に変換する
    ///
    /// 版数は接続のserverConfigから取得する
    ///
    /// 変換に失敗した場合は空のバイト列を返す
    ///
    /// - Parameter unserialized: 変換前の応答エンベロープ
    /// - Returns: 応答エンベロープのバイト列、失敗時は空である
    private func serializeResult(unserialized: Hazkey_ResponseEnvelope) -> Data {
        var response = unserialized
        response.configRevision = state.serverConfig.configRevision
        return Self.serializeBounded(response, limit: SocketManager.maxResponseSize)
    }

    /// 応答をバイト列に変換し、上限を超える場合は失敗応答に置き換える
    ///
    /// クライアントは上限を超える応答を受け取らずに接続を切るため、本文の代わりに理由付きの失敗応答を返す
    ///
    /// 失敗応答は[config_revision]を引き継ぐ
    ///
    /// - Parameters:
    ///   - response: 変換する応答エンベロープ
    ///   - limit: 応答本体の最大バイト数
    /// - Returns: 応答エンベロープのバイト列、変換に失敗した場合は空である
    static func serializeBounded(_ response: Hazkey_ResponseEnvelope, limit: Int) -> Data {
        let payloadType = responsePayloadType(response.payload)
        let serialized: Data
        do {
            serialized = try response.serializedData()
        } catch {
            hazkeyLog("Failed to serialize response payload: \(payloadType)")
            return Data()
        }
        guard serialized.count > limit else {
            return serialized
        }
        hazkeyLog("Response payload too large: \(payloadType), \(serialized.count) bytes (limit \(limit))")
        let replacement = Hazkey_ResponseEnvelope.with {
            $0.status = .failed
            $0.errorMessage = "Response too large: \(payloadType)"
            $0.configRevision = response.configRevision
        }
        return (try? replacement.serializedData()) ?? Data()
    }

    /// 応答の本文 (入力文字・候補・設定) をログへ出さずに種類だけを返す
    static func responsePayloadType(_ payload: Hazkey_ResponseEnvelope.OneOf_Payload?) -> String {
        switch payload {
        case .text: return "text"
        case .candidates: return "candidates"
        case .textWithCursor: return "textWithCursor"
        case .currentConfig: return "currentConfig"
        case .currentInputModeInfo: return "currentInputModeInfo"
        case .clauseBoundaryResult: return "clauseBoundaryResult"
        case .getLearningHistoryResult: return "getLearningHistoryResult"
        case .deleteLearningEntriesResult: return "deleteLearningEntriesResult"
        case .deleteCandidateLearningDataResult: return "deleteCandidateLearningDataResult"
        case .toggleZenzaiResult: return "toggleZenzaiResult"
        case .commitCompositionResult: return "commitCompositionResult"
        case .undoLastCommitResult: return "undoLastCommitResult"
        case .acceptPredictionResult: return "acceptPredictionResult"
        case .none: return "none"
        }
    }
}
