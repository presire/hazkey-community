/**
 * @file hazkey_client_cache_test.cpp
 * @brief 接続器読取キャッシュの無効化検証をまとめる
 *
 * 同一期間内の再読取が往復なしで返ることと状態変更で古い値が残らないことと
 * 失敗や再接続後に新鮮な値が返ることを模擬サーバで確認する
 * 実接続器とプロセス内模擬ソケットだけを使い実サーバは起動しない
 */

#include <arpa/inet.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "base.pb.h"
#include "commands.pb.h"
#include "config.pb.h"
#include "hazkey_server_connector.h"

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "CHECK failed at line " << __LINE__ << ": " #cond   \
                      << std::endl;                                          \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

namespace {

/**
 * @brief 集計対象の要求種別を検査用の短い名前に変換する
 * @param request 要求封筒
 * @return 種別名、集計対象外はother
 */
const char* requestType(const hazkey::RequestEnvelope& request) {
    switch (request.payload_case()) {
        case hazkey::RequestEnvelope::kSetContext: return "set_context";
        case hazkey::RequestEnvelope::kNewComposingText: return "new_composing_text";
        case hazkey::RequestEnvelope::kInputChar: return "input_char";
        case hazkey::RequestEnvelope::kModifierEvent: return "modifier_event";
        case hazkey::RequestEnvelope::kDeleteLeft: return "delete_left";
        case hazkey::RequestEnvelope::kDeleteRight: return "delete_right";
        case hazkey::RequestEnvelope::kPrefixComplete: return "prefix_complete";
        case hazkey::RequestEnvelope::kMoveCursor: return "move_cursor";
        case hazkey::RequestEnvelope::kAdjustClauseBoundary: return "adjust_clause_boundary";
        case hazkey::RequestEnvelope::kGetHiraganaWithCursor: return "get_hiragana_with_cursor";
        case hazkey::RequestEnvelope::kGetComposingString: return "get_composing_string";
        case hazkey::RequestEnvelope::kGetCandidates: return "get_candidates";
        case hazkey::RequestEnvelope::kGetCurrentInputMode: return "get_current_input_mode";
        case hazkey::RequestEnvelope::kSetConfig: return "set_config";
        case hazkey::RequestEnvelope::kAcceptPrediction: return "accept_prediction";
        case hazkey::RequestEnvelope::kUnpinCandidate: return "unpin_candidate";
        case hazkey::RequestEnvelope::kToggleFullwidthDirect: return "toggle_fullwidth_direct";
        case hazkey::RequestEnvelope::kToggleZenzai: return "toggle_zenzai";
        default: return "other";
    }
}

/**
 * @brief 指定長を受信し切るまで読取を繰り返す
 * @param fd 対象の記述子
 * @param data 受信先
 * @param size 受信する長さ
 * @return 受信し切れたら真
 */
bool readAll(int fd, void* data, size_t size) {
    auto* bytes = static_cast<char*>(data);
    size_t offset = 0;
    while (offset < size) {
        const ssize_t count = read(fd, bytes + offset, size - offset);
        if (count <= 0) {
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    return true;
}

/**
 * @brief 指定長を送信し切るまで書込を繰り返す
 * @param fd 対象の記述子
 * @param data 送信元
 * @param size 送信する長さ
 * @return 送信し切れたら真
 */
bool writeAll(int fd, const void* data, size_t size) {
    const auto* bytes = static_cast<const char*>(data);
    size_t offset = 0;
    while (offset < size) {
        const ssize_t count = write(fd, bytes + offset, size - offset);
        if (count <= 0) {
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    return true;
}

/**
 * @brief 到達順番号を応答へ付与するプロセス内模擬サーバ
 *
 * 順次接続を受け付けて種類別回数を数え、応答値へ到達順番号を付与して古い値の混入を値で検出可能にする
 */
class FakeServer {
   public:
    /**
     * @brief 模擬ソケットを開設して受付スレッドを起動する
     * @param path ソケットの配置パス
     */
    explicit FakeServer(const std::string& path) : path_(path) {
        listenFd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(listenFd_ >= 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
        CHECK(bind(listenFd_, reinterpret_cast<sockaddr*>(&address),
                   sizeof(address)) == 0);
        CHECK(listen(listenFd_, 4) == 0);
        thread_ = std::thread([this] { serveLoop(); });
    }

    /// 受付を停止して待受けと接続中ソケットを閉じる
    ~FakeServer() {
        stop_ = true;
        shutdown(listenFd_, SHUT_RDWR);
        close(listenFd_);
        shutdown(clientFd_, SHUT_RDWR);
        if (thread_.joinable()) {
            thread_.join();
        }
        unlink(path_.c_str());
    }

    /// 種類別回数と修飾子記録を消去する
    void resetCounts() {
        std::lock_guard<std::mutex> lock(mutex_);
        counts_.clear();
        modifierEvents_.clear();
    }

    /// 種類別到達回数の写しを返す
    std::map<std::string, int> counts() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return counts_;
    }

    /// 受信した修飾子事象の写しを返す
    std::vector<hazkey::commands::ModifierEvent_EventType> modifierEvents() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return modifierEvents_;
    }

    /// 接続中相手を切断して再接続検証の起点を作る
    void dropClient() { shutdown(clientFd_, SHUT_RDWR); }

    /// 次回の候補取得へ失敗応答を仕込む
    void failNextGetCandidates() { failGetCandidates_++; }

   private:
    /// 待受け循環で順次接続を受け付ける
    void serveLoop() {
        while (!stop_) {
            const int clientFd = accept(listenFd_, nullptr, nullptr);
            if (clientFd < 0) {
                if (stop_) break;
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                clientFd_ = clientFd;
            }
            timeval timeout = {5, 0};
            setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                       sizeof(timeout));
            serveClient(clientFd);
            close(clientFd);
        }
    }

    /// 一接続分の要求応答循環を処理する
    void serveClient(int fd) {
        while (true) {
            uint32_t networkLength = 0;
            if (!readAll(fd, &networkLength, sizeof(networkLength))) {
                break;
            }
            const uint32_t length = ntohl(networkLength);
            std::string wire(length, '\0');
            if (!readAll(fd, wire.data(), wire.size())) {
                break;
            }
            hazkey::RequestEnvelope request;
            CHECK(request.ParseFromString(wire));
            hazkey::ResponseEnvelope response;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const std::string type = requestType(request);
                ++counts_[type];  // 注入した応答状態にかかわらず到達回数を数える
                if (request.has_modifier_event()) {
                    modifierEvents_.push_back(request.modifier_event().event_type());
                }
                if (type == "get_candidates" && failGetCandidates_ > 0) {
                    failGetCandidates_--;
                    response.set_status(hazkey::FAILED);
                    response.set_error_message("injected failure");
                } else {
                    ++arrivalSeq_;
                    buildResponse(request, std::to_string(arrivalSeq_), &response);
                }
            }
            std::string responseWire;
            CHECK(response.SerializeToString(&responseWire));
            const uint32_t responseLength = htonl(responseWire.size());
            if (!writeAll(fd, &responseLength, sizeof(responseLength)) ||
                !writeAll(fd, responseWire.data(), responseWire.size())) {
                break;
            }
        }
    }

    /**
     * @brief 要求種別に応じた模擬応答を組み立てる
     * @param request 要求封筒
     * @param stamp 到達順番号
     * @param response 応答の書き込み先
     */
    void buildResponse(const hazkey::RequestEnvelope& request,
                       const std::string& stamp,
                       hazkey::ResponseEnvelope* response) {
        response->set_status(hazkey::SUCCESS);
        switch (request.payload_case()) {
            case hazkey::RequestEnvelope::kGetHiraganaWithCursor: {
                auto* text = response->mutable_text_with_cursor();
                text->set_beforecursosr("B" + stamp);
                text->set_oncursor("|");
                text->set_aftercursor("A" + stamp);
                text->set_pinned_text("P" + stamp);
                break;
            }
            case hazkey::RequestEnvelope::kAcceptPrediction: {
                // 候補番号を結果の種類として返す (0は結果を付けない旧サーバの成功応答)
                const int index = request.accept_prediction().index();
                if (index == 0) {
                    break;
                }
                const auto outcome = static_cast<
                    hazkey::commands::AcceptPredictionResult::Outcome>(index);
                response->mutable_accept_prediction_result()->set_outcome(outcome);
                if (outcome != hazkey::commands::AcceptPredictionResult::PINNED) {
                    response->set_status(hazkey::FAILED);
                }
                break;
            }
            case hazkey::RequestEnvelope::kGetComposingString:
                response->set_text("S" + stamp);
                break;
            case hazkey::RequestEnvelope::kGetCandidates: {
                auto* candidates = response->mutable_candidates();
                candidates->add_candidates()->set_text("C" + stamp);
                candidates->set_live_text("L" + stamp);
                candidates->set_live_text_index(0);
                candidates->set_page_size(1);
                break;
            }
            case hazkey::RequestEnvelope::kAdjustClauseBoundary: {
                // 文節境界調整は候補ごとの残り読みと誤字訂正の印を失わずに届く
                auto* boundary = response->mutable_clause_boundary_result();
                boundary->set_hiragana("しっっっぱいねこ");
                auto* candidates = boundary->mutable_candidates();
                auto* unchanged = candidates->add_candidates();
                unchanged->set_text("しっっっぱい");
                unchanged->set_sub_hiragana("ねこ");
                unchanged->set_is_typo_correction(false);
                auto* corrected = candidates->add_candidates();
                corrected->set_text("失敗");
                corrected->set_sub_hiragana("ねこ");
                corrected->set_is_typo_correction(true);
                break;
            }
            case hazkey::RequestEnvelope::kGetCurrentInputMode:
                response->mutable_current_input_mode_info()->set_input_mode(
                    inputMode_);
                break;
            case hazkey::RequestEnvelope::kToggleFullwidthDirect:
                inputMode_ =
                    hazkey::commands::CurrentInputModeInfo::FULLWIDTH_DIRECT;
                response->mutable_current_input_mode_info()->set_input_mode(
                    inputMode_);
                break;
            default:
                break;  // 変更系とその他の読取には成功応答だけを返す
        }
    }

    int listenFd_ = -1;                                                      ///< 待受けソケット記述子
    int clientFd_ = -1;                                                      ///< 接続中相手記述子
    std::string path_;                                                       ///< 模擬ソケットの配置パス
    std::thread thread_;                                                     ///< 受付循環の実行スレッド
    mutable std::mutex mutex_;                                               ///< 集計と接続状態を保護するミューテックス
    std::map<std::string, int> counts_;                                      ///< 種類別の到達回数集計
    std::vector<hazkey::commands::ModifierEvent_EventType> modifierEvents_;  ///< 受信した修飾子事象列
    long arrivalSeq_ = 0;                                                    ///< 応答へ付与する到達順番号
    int failGetCandidates_ = 0;                                              ///< 失敗応答の残り予約回数
    hazkey::commands::CurrentInputModeInfo::InputMode inputMode_ =
        hazkey::commands::CurrentInputModeInfo::DIRECT;                      ///< 現在の入力モード
    std::atomic<bool> stop_{false};                                          ///< 受付停止フラグ
};

/**
 * @brief 種類別集計から指定種別の回数を取り出す
 * @param counts 種類別集計
 * @param type 要求種別名
 * @return 到達回数、存在しない種別は零
 */
int countOf(const std::map<std::string, int>& counts, const std::string& type) {
    auto it = counts.find(type);
    return it == counts.end() ? 0 : it->second;
}

/**
 * @brief 後続読取の前提となる合成を開始する
 * @param connector 接続器
 */
void primeComposition(HazkeyServerConnector& connector) {
    connector.newComposingText();
    connector.inputChar("あ");
}

/**
 * @brief 同一期間内の再読取が保存値で返ることを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void readThroughHits(FakeServer& server, HazkeyServerConnector& connector) {
    server.resetCounts();
    primeComposition(connector);
    const auto h1 = connector.getComposingHiraganaWithCursor();
    const auto h2 = connector.getComposingHiraganaWithCursor();
    auto counts = server.counts();
    CHECK(countOf(counts, "get_hiragana_with_cursor") == 1);
    CHECK(!h1.toString().empty());
    CHECK(h1.toString() == h2.toString());
    const auto c1 = connector.getCandidates(true);
    const auto c2 = connector.getCandidates(true);
    counts = server.counts();
    CHECK(countOf(counts, "get_candidates") == 1);
    CHECK(!c1.live_text().empty());
    CHECK(c1.live_text() == c2.live_text());
    const auto s1 = connector.getComposingText(hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
    const auto s2 = connector.getComposingText(hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
    counts = server.counts();
    CHECK(countOf(counts, "get_composing_string") == 1);
    CHECK(!s1.empty());
    CHECK(s1 == s2);
    CHECK(connector.currentInputModeIsDirect());
    CHECK(connector.currentInputModeIsDirect());
    counts = server.counts();
    CHECK(countOf(counts, "get_current_input_mode") == 1);
    std::cout << "[PASS] read-through hits served from cache" << std::endl;
}

/**
 * @brief 全角直接入力切替で入力モードのキャッシュが更新されることを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void toggleFullwidthDirectInvalidatesInputModeCache(
    FakeServer& server, HazkeyServerConnector& connector) {
    server.resetCounts();
    primeComposition(connector);
    server.resetCounts();
    CHECK(connector.currentInputModeIsDirect());
    CHECK(countOf(server.counts(), "get_current_input_mode") == 1);

    connector.toggleFullwidthDirect();
    CHECK(countOf(server.counts(), "toggle_fullwidth_direct") == 1);

    CHECK(connector.currentInputMode() ==
          hazkey::commands::CurrentInputModeInfo::FULLWIDTH_DIRECT);
    CHECK(countOf(server.counts(), "get_current_input_mode") == 2);
    CHECK(connector.currentInputModeIsDirect());
    CHECK(countOf(server.counts(), "get_current_input_mode") == 2);
}

/**
 * @brief 状態変更後に古い読取値が残らないことを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void mutationInvalidates(FakeServer& server, HazkeyServerConnector& connector) {
    /// 無効化検証の一件分の変更操作
    struct MutationCase {
        const char* name;                                   ///< 検証表示用の操作名
        std::function<void(HazkeyServerConnector&)> apply;  ///< 接続器へ加える変更操作
        const char* rpcType;                                ///< 通過確認する要求種別名
    };
    const std::vector<MutationCase> cases = {
        {"inputChar", [](HazkeyServerConnector& c) { c.inputChar("い"); }, "input_char"},
        {"deleteLeft", [](HazkeyServerConnector& c) { c.deleteLeft(); }, "delete_left"},
        {"deleteRight", [](HazkeyServerConnector& c) { c.deleteRight(); }, "delete_right"},
        {"moveCursor", [](HazkeyServerConnector& c) { c.moveCursor(1); }, "move_cursor"},
        {"adjustClauseBoundary",
         [](HazkeyServerConnector& c) { c.adjustClauseBoundary(1); }, "adjust_clause_boundary"},
        {"newComposingText",
         [](HazkeyServerConnector& c) { c.newComposingText(); }, "new_composing_text"},
        {"completePrefix", [](HazkeyServerConnector& c) { c.completePrefix(0); }, "prefix_complete"},
        {"setContext",
         [](HazkeyServerConnector& c) { c.setContext("ctx", 0); }, "set_context"},
        {"shiftKeyEvent",
         [](HazkeyServerConnector& c) { c.shiftKeyEvent(false); }, "modifier_event"},
        {"setServerConfig",
         [](HazkeyServerConnector& c) {
             hazkey::config::CurrentConfig config;
             c.setServerConfig(config);
         },
         "set_config"},
        {"acceptPrediction",
         [](HazkeyServerConnector& c) { c.acceptPrediction(0); }, "accept_prediction"},
        {"unpinCandidate",
         [](HazkeyServerConnector& c) { c.unpinCandidate(); }, "unpin_candidate"},
        {"toggleZenzai",
         [](HazkeyServerConnector& c) { c.toggleZenzai(); }, "toggle_zenzai"},
    };
    for (const auto& mutationCase : cases) {
        server.resetCounts();
        primeComposition(connector);
        server.resetCounts();
        const auto h1 = connector.getComposingHiraganaWithCursor();
        CHECK(connector.getComposingHiraganaWithCursor().toString() == h1.toString());
        auto counts = server.counts();
        CHECK(countOf(counts, "get_hiragana_with_cursor") == 1);
        mutationCase.apply(connector);
        counts = server.counts();
        CHECK(countOf(counts, mutationCase.rpcType) == 1);
        const auto h2 = connector.getComposingHiraganaWithCursor();
        counts = server.counts();
        CHECK(countOf(counts, "get_hiragana_with_cursor") == 2);
        CHECK(h2.toString() != h1.toString());  // 古い値ではなく再取得値である
        const auto candidates = connector.getCandidates(true);
        counts = server.counts();
        CHECK(countOf(counts, "get_candidates") == 1);
        CHECK(!candidates.live_text().empty());
        const auto composing = connector.getComposingText(
            hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
        counts = server.counts();
        CHECK(countOf(counts, "get_composing_string") == 1);
        CHECK(!composing.empty());
    }
}

/**
 * @brief 予測候補と通常候補の保存場所が別であることを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void suggestAndFullDistinctSlots(FakeServer& server,
                                 HazkeyServerConnector& connector) {
    server.resetCounts();
    primeComposition(connector);
    server.resetCounts();
    const auto h1 = connector.getComposingHiraganaWithCursor();
    CHECK(countOf(server.counts(), "get_hiragana_with_cursor") == 1);
    const auto suggest = connector.getCandidates(true);
    CHECK(countOf(server.counts(), "get_candidates") == 1);
    CHECK(connector.getCandidates(true).live_text() == suggest.live_text());
    CHECK(countOf(server.counts(), "get_candidates") == 1);
    const auto full1 = connector.getCandidates(false);
    CHECK(countOf(server.counts(), "get_candidates") == 2);
    const auto full2 = connector.getCandidates(false);
    CHECK(countOf(server.counts(), "get_candidates") == 3);  // 先に無効化して再取得する
    CHECK(full1.live_text() != full2.live_text());
    CHECK(full1.live_text() != suggest.live_text());
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(countOf(server.counts(), "get_hiragana_with_cursor") == 2);
    CHECK(h2.toString() != h1.toString());
}

/**
 * @brief 失敗応答が保存されないことを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void failureNotCached(FakeServer& server, HazkeyServerConnector& connector) {
    server.resetCounts();
    primeComposition(connector);
    server.resetCounts();
    server.failNextGetCandidates();
    const auto failed = connector.getCandidates(true);
    CHECK(failed.candidates_size() == 0);
    CHECK(countOf(server.counts(), "get_candidates") == 1);
    const auto retried = connector.getCandidates(true);
    CHECK(retried.candidates_size() == 1);
    CHECK(countOf(server.counts(), "get_candidates") == 2);
}

/**
 * @brief 再接続後に古い保存値が使われないことを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void reconnectInvalidates(FakeServer& server, HazkeyServerConnector& connector) {
    server.resetCounts();
    primeComposition(connector);
    server.resetCounts();
    const auto h1 = connector.getComposingHiraganaWithCursor();
    CHECK(countOf(server.counts(), "get_hiragana_with_cursor") == 1);
    server.dropClient();

    // 再接続したサーバへ届くまで変更操作を再試行する
    bool mutationDelivered = false;
    for (int attempt = 0; attempt < 10 && !mutationDelivered; ++attempt) {
        connector.inputChar("い");
        mutationDelivered = countOf(server.counts(), "input_char") >= 1;
    }
    CHECK(mutationDelivered);
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(!h2.toString().empty());
    CHECK(h2.toString() != h1.toString());
    CHECK(countOf(server.counts(), "get_hiragana_with_cursor") >= 2);
}

/**
 * @brief 同じ周辺文脈の再送信を省き、省いても読取キャッシュは無効化することを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void setContextSkipsDuplicates(FakeServer& server,
                               HazkeyServerConnector& connector) {
    server.resetCounts();
    connector.newComposingText();
    connector.setContext("ctx", 1);
    const auto h1 = connector.getComposingHiraganaWithCursor();
    connector.setContext("ctx", 1);
    CHECK(countOf(server.counts(), "set_context") == 1);  // 同じ内容は送らない
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(countOf(server.counts(), "get_hiragana_with_cursor") == 2);
    CHECK(h2.toString() != h1.toString());

    connector.newComposingText();
    connector.setContext("ctx", 1);
    CHECK(countOf(server.counts(), "set_context") == 2);  // 組成開始後は送り直す

    hazkey::config::CurrentConfig config;
    connector.setServerConfig(config);
    connector.setContext("ctx", 1);
    CHECK(countOf(server.counts(), "set_context") == 3);  // 設定保存後も送り直す

    // 切断直後の文脈送信は切断を検出し、続く入力が失われない
    server.dropClient();
    connector.setContext("ctx", 1);
    CHECK(countOf(server.counts(), "set_context") == 3);
    connector.inputChar("い");
    CHECK(countOf(server.counts(), "input_char") == 1);
    connector.setContext("ctx", 1);
    CHECK(countOf(server.counts(), "set_context") == 4);
}

/**
 * @brief [Shift]キー解放種別が単独状態を反映することを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void shiftReleaseTypeTracksLoneState(FakeServer& server,
                                     HazkeyServerConnector& connector) {
    server.resetCounts();
    connector.shiftKeyEvent(true, false);
    connector.shiftKeyEvent(true, true);
    const auto events = server.modifierEvents();
    CHECK(events.size() == 2);
    CHECK(events[0] == hazkey::commands::ModifierEvent_EventType_CANCEL);
    CHECK(events[1] == hazkey::commands::ModifierEvent_EventType_RELEASE);
}

/**
 * @brief 文節境界調整の結果が候補の注記を失わずに届くことを検証する
 * @param connector 接続器
 */
void testClauseBoundaryPreservesCandidateMetadata(HazkeyServerConnector& connector) {
    const auto result = connector.adjustClauseBoundary(-2);
    CHECK(result.has_value());
    CHECK(result->hiragana == "しっっっぱいねこ");
    CHECK(result->candidates.candidates_size() == 2);

    const auto& unchanged = result->candidates.candidates(0);
    CHECK(unchanged.text() == "しっっっぱい");
    CHECK(unchanged.sub_hiragana() == "ねこ");
    CHECK(!unchanged.is_typo_correction());

    const auto& corrected = result->candidates.candidates(1);
    CHECK(corrected.text() == "失敗");
    CHECK(corrected.sub_hiragana() == "ねこ");
    CHECK(corrected.is_typo_correction());
}

/**
 * @brief 候補の固定の結果と、固定中の表記が届くことを検証する
 * @param connector 接続器
 */
void testPinOutcomeAndPinnedText(HazkeyServerConnector& connector) {
    using Result = hazkey::commands::AcceptPredictionResult;
    CHECK(connector.acceptPrediction(0) == Result::PINNED);  // 結果を付けない旧サーバ
    CHECK(connector.acceptPrediction(Result::PINNED) == Result::PINNED);
    CHECK(connector.acceptPrediction(Result::NOT_PINNABLE) == Result::NOT_PINNABLE);
    CHECK(connector.acceptPrediction(Result::NEURAL_CONVERSION_DISABLED) ==
          Result::NEURAL_CONVERSION_DISABLED);

    const auto composing = connector.getComposingHiraganaWithCursor();
    CHECK(composing.pinnedText.rfind("P", 0) == 0);
    CHECK(composing.toString().find(composing.pinnedText) == std::string::npos);
}

}  // namespace

int main() {
    // 再接続シナリオでは切断済みソケットへ書き込むため、SIGPIPEを無視してEPIPEとして扱う
    signal(SIGPIPE, SIG_IGN);

    char directoryTemplate[] = "/tmp/hazkey-client-cache-test-XXXXXX";
    char* directory = mkdtemp(directoryTemplate);
    CHECK(directory != nullptr);
    const std::string root(directory);
    const std::string socketPath = root + "/hazkey-community-server." + std::to_string(getuid()) + ".sock";
    CHECK(setenv("XDG_RUNTIME_DIR", root.c_str(), 1) == 0);

    {
        // 接続器の構築前に模擬サーバを待受状態にする
        FakeServer server(socketPath);
        HazkeyServerConnector connector;
        readThroughHits(server, connector);
        toggleFullwidthDirectInvalidatesInputModeCache(server, connector);
        mutationInvalidates(server, connector);
        shiftReleaseTypeTracksLoneState(server, connector);
        suggestAndFullDistinctSlots(server, connector);
        failureNotCached(server, connector);
        reconnectInvalidates(server, connector);
        setContextSkipsDuplicates(server, connector);
        testClauseBoundaryPreservesCandidateMetadata(connector);
        testPinOutcomeAndPinnedText(connector);
    }

    std::cout << "[PASS] hazkey_client_cache_test: all scenarios green"
              << std::endl;
    std::filesystem::remove_all(root);
    return 0;
}
