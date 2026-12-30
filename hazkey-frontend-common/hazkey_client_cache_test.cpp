/**
 * @file hazkey_client_cache_test.cpp
 * @brief 接続器の読取キャッシュと応答の取り込みの検証をまとめる
 *
 * 同一期間内の再読取が往復なしで返ることと状態変更で古い値が残らないことと
 * 失敗や再接続後に新鮮な値が返ることと設定改訂の一回通知を模擬サーバで確認する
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

    /// 次回以降の応答へ載せる設定改訂番号を指定する
    void setRevision(uint64_t revision) {
        std::lock_guard<std::mutex> lock(mutex_);
        revision_ = revision;
    }

    /// 種類別回数と修飾子記録を消去する
    void resetCounts() {
        std::lock_guard<std::mutex> lock(mutex_);
        counts_.clear();
        modifierEvents_.clear();
    }

    /// 指定種別の到達回数を返す
    int count(hazkey::RequestEnvelope::PayloadCase type) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = counts_.find(type);
        return it == counts_.end() ? 0 : it->second;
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
                const auto type = request.payload_case();
                ++counts_[type];  // 注入した応答状態にかかわらず到達回数を数える
                if (request.has_modifier_event()) {
                    modifierEvents_.push_back(request.modifier_event().event_type());
                }
                response.set_config_revision(revision_);
                if (type == hazkey::RequestEnvelope::kGetCandidates &&
                    failGetCandidates_ > 0) {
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
    std::map<hazkey::RequestEnvelope::PayloadCase, int> counts_;             ///< 種類別の到達回数集計
    std::vector<hazkey::commands::ModifierEvent_EventType> modifierEvents_;  ///< 受信した修飾子事象列
    long arrivalSeq_ = 0;                                                    ///< 応答へ付与する到達順番号
    int failGetCandidates_ = 0;                                              ///< 失敗応答の残り予約回数
    uint64_t revision_ = 0;                                                  ///< 応答へ載せる設定改訂番号
    hazkey::commands::CurrentInputModeInfo::InputMode inputMode_ =
        hazkey::commands::CurrentInputModeInfo::DIRECT;                      ///< 現在の入力モード
    std::atomic<bool> stop_{false};                                          ///< 受付停止フラグ
};

/**
 * @brief 読取キャッシュを捨てた組成を用意して、到達回数を消去する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void freshComposition(FakeServer& server, HazkeyServerConnector& connector) {
    connector.newComposingText();
    connector.inputChar("あ");
    server.resetCounts();
}

/**
 * @brief 同一期間内の再読取が保存値で返ることを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void readThroughHits(FakeServer& server, HazkeyServerConnector& connector) {
    freshComposition(server, connector);
    const auto h1 = connector.getComposingHiraganaWithCursor();
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(server.count(hazkey::RequestEnvelope::kGetHiraganaWithCursor) == 1);
    CHECK(!h1.toString().empty());
    CHECK(h1.toString() == h2.toString());
    const auto c1 = connector.getCandidates(true);
    const auto c2 = connector.getCandidates(true);
    CHECK(server.count(hazkey::RequestEnvelope::kGetCandidates) == 1);
    CHECK(!c1.live_text().empty());
    CHECK(c1.live_text() == c2.live_text());
    const auto s1 = connector.getComposingText(hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
    const auto s2 = connector.getComposingText(hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
    CHECK(server.count(hazkey::RequestEnvelope::kGetComposingString) == 1);
    CHECK(!s1.empty());
    CHECK(s1 == s2);
    CHECK(connector.currentInputModeIsDirect());
    CHECK(connector.currentInputModeIsDirect());
    CHECK(server.count(hazkey::RequestEnvelope::kGetCurrentInputMode) == 1);
    std::cout << "[PASS] read-through hits served from cache" << std::endl;
}

/**
 * @brief 全角直接入力切替で入力モードのキャッシュが更新されることを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void toggleFullwidthDirectInvalidatesInputModeCache(
    FakeServer& server, HazkeyServerConnector& connector) {
    freshComposition(server, connector);
    CHECK(connector.currentInputModeIsDirect());
    CHECK(server.count(hazkey::RequestEnvelope::kGetCurrentInputMode) == 1);

    connector.toggleFullwidthDirect();
    CHECK(server.count(hazkey::RequestEnvelope::kToggleFullwidthDirect) == 1);

    CHECK(connector.currentInputMode() ==
          hazkey::commands::CurrentInputModeInfo::FULLWIDTH_DIRECT);
    CHECK(server.count(hazkey::RequestEnvelope::kGetCurrentInputMode) == 2);
    CHECK(connector.currentInputModeIsDirect());
    CHECK(server.count(hazkey::RequestEnvelope::kGetCurrentInputMode) == 2);
}

/**
 * @brief 状態変更後に古い読取値が残らないことを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void mutationInvalidates(FakeServer& server, HazkeyServerConnector& connector) {
    /// 無効化検証の一件分の変更操作
    struct MutationCase {
        std::function<void(HazkeyServerConnector&)> apply;  ///< 接続器へ加える変更操作
        hazkey::RequestEnvelope::PayloadCase rpcType;       ///< 通過確認する要求種別
    };
    const std::vector<MutationCase> cases = {
        {[](HazkeyServerConnector& c) { c.inputChar("い"); },
         hazkey::RequestEnvelope::kInputChar},
        {[](HazkeyServerConnector& c) { c.deleteLeft(); },
         hazkey::RequestEnvelope::kDeleteLeft},
        {[](HazkeyServerConnector& c) { c.deleteRight(); },
         hazkey::RequestEnvelope::kDeleteRight},
        {[](HazkeyServerConnector& c) { c.moveCursor(1); },
         hazkey::RequestEnvelope::kMoveCursor},
        {[](HazkeyServerConnector& c) { c.adjustClauseBoundary(1); },
         hazkey::RequestEnvelope::kAdjustClauseBoundary},
        {[](HazkeyServerConnector& c) { c.newComposingText(); },
         hazkey::RequestEnvelope::kNewComposingText},
        {[](HazkeyServerConnector& c) { c.completePrefix(0); },
         hazkey::RequestEnvelope::kPrefixComplete},
        {[](HazkeyServerConnector& c) { c.setContext("ctx", 0); },
         hazkey::RequestEnvelope::kSetContext},
        {[](HazkeyServerConnector& c) { c.shiftKeyEvent(false); },
         hazkey::RequestEnvelope::kModifierEvent},
        {[](HazkeyServerConnector& c) {
             hazkey::config::CurrentConfig config;
             c.setServerConfig(config);
         },
         hazkey::RequestEnvelope::kSetConfig},
        {[](HazkeyServerConnector& c) { c.acceptPrediction(0); },
         hazkey::RequestEnvelope::kAcceptPrediction},
        {[](HazkeyServerConnector& c) { c.unpinCandidate(); },
         hazkey::RequestEnvelope::kUnpinCandidate},
        {[](HazkeyServerConnector& c) { c.toggleZenzai(); },
         hazkey::RequestEnvelope::kToggleZenzai},
    };
    // 3種の読取値を保存してから変更し、全て再取得されることを確かめる
    const auto readAllSlots = [&connector] {
        const auto composing = connector.getComposingHiraganaWithCursor();
        connector.getCandidates(true);
        connector.getComposingText(
            hazkey::commands::GetComposingString_CharType_HIRAGANA, "");
        return composing.toString();
    };
    for (const auto& mutationCase : cases) {
        freshComposition(server, connector);
        const auto before = readAllSlots();
        mutationCase.apply(connector);
        CHECK(server.count(mutationCase.rpcType) == 1);
        CHECK(readAllSlots() != before);
        CHECK(server.count(hazkey::RequestEnvelope::kGetHiraganaWithCursor) == 2);
        CHECK(server.count(hazkey::RequestEnvelope::kGetCandidates) == 2);
        CHECK(server.count(hazkey::RequestEnvelope::kGetComposingString) == 2);
    }
}

/**
 * @brief 通常候補の要求は保存値を使わず、他の読取値も捨てることを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void fullCandidatesAlwaysRefetch(FakeServer& server,
                                 HazkeyServerConnector& connector) {
    freshComposition(server, connector);
    const auto h1 = connector.getComposingHiraganaWithCursor();
    connector.getCandidates(true);
    const auto full1 = connector.getCandidates(false);
    const auto full2 = connector.getCandidates(false);
    CHECK(server.count(hazkey::RequestEnvelope::kGetCandidates) == 3);
    CHECK(full1.live_text() != full2.live_text());
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(server.count(hazkey::RequestEnvelope::kGetHiraganaWithCursor) == 2);
    CHECK(h2.toString() != h1.toString());
}

/**
 * @brief 失敗応答が保存されないことを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void failureNotCached(FakeServer& server, HazkeyServerConnector& connector) {
    freshComposition(server, connector);
    server.failNextGetCandidates();
    const auto failed = connector.getCandidates(true);
    CHECK(failed.candidates_size() == 0);
    CHECK(server.count(hazkey::RequestEnvelope::kGetCandidates) == 1);
    const auto retried = connector.getCandidates(true);
    CHECK(retried.candidates_size() == 1);
    CHECK(server.count(hazkey::RequestEnvelope::kGetCandidates) == 2);
}

/**
 * @brief 再接続後に古い保存値が使われないことを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void reconnectInvalidates(FakeServer& server, HazkeyServerConnector& connector) {
    freshComposition(server, connector);
    const auto h1 = connector.getComposingHiraganaWithCursor();
    server.dropClient();

    // キャッシュを捨てない要求で切断を検出させ、再接続させる
    CHECK(!connector.getServerConfig().has_value());
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(server.count(hazkey::RequestEnvelope::kGetHiraganaWithCursor) == 2);
    CHECK(!h2.toString().empty());
    CHECK(h2.toString() != h1.toString());
}

/**
 * @brief 同じ周辺文脈の再送信を省き、省いても読取キャッシュは無効化することを検証する
 * @param server 模擬サーバ
 * @param connector 接続器
 */
void setContextSkipsDuplicates(FakeServer& server,
                               HazkeyServerConnector& connector) {
    const auto sent = [&server] {
        return server.count(hazkey::RequestEnvelope::kSetContext);
    };
    server.resetCounts();
    connector.newComposingText();
    connector.setContext("ctx", 1);
    const auto h1 = connector.getComposingHiraganaWithCursor();
    connector.setContext("ctx", 1);
    CHECK(sent() == 1);  // 同じ内容は送らない
    const auto h2 = connector.getComposingHiraganaWithCursor();
    CHECK(server.count(hazkey::RequestEnvelope::kGetHiraganaWithCursor) == 2);
    CHECK(h2.toString() != h1.toString());

    connector.newComposingText();
    connector.setContext("ctx", 1);
    CHECK(sent() == 2);  // 組成開始後は送り直す

    hazkey::config::CurrentConfig config;
    connector.setServerConfig(config);
    connector.setContext("ctx", 1);
    CHECK(sent() == 3);  // 設定保存後も送り直す

    // 切断直後の文脈送信は切断を検出し、続く入力が失われない
    server.dropClient();
    connector.setContext("ctx", 1);
    CHECK(sent() == 3);
    connector.inputChar("い");
    CHECK(server.count(hazkey::RequestEnvelope::kInputChar) == 1);
    connector.setContext("ctx", 1);
    CHECK(sent() == 4);

    // 内容か位置が変化した場合は送る
    connector.setContext("other", 1);
    CHECK(sent() == 5);
    connector.setContext("other", 2);
    CHECK(sent() == 6);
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
    CHECK(result->candidates.candidates_size() == 1);

    const auto& corrected = result->candidates.candidates(0);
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
    CHECK(connector.acceptPrediction(Result::NOT_PINNABLE) == Result::NOT_PINNABLE);
    CHECK(connector.acceptPrediction(Result::NEURAL_CONVERSION_DISABLED) ==
          Result::NEURAL_CONVERSION_DISABLED);

    const auto composing = connector.getComposingHiraganaWithCursor();
    CHECK(composing.pinnedText.rfind("P", 0) == 0);
    CHECK(composing.toString().find(composing.pinnedText) == std::string::npos);
}

/**
 * @brief 設定改訂の変化を1回のみ通知することを検証する
 * @param server 模擬サーバ
 * @param connector 未通信の接続器 (初回の応答が基準値になる)
 */
void testConfigRevisionChange(FakeServer& server,
                              HazkeyServerConnector& connector) {
    const auto reload = [&connector] {
        CHECK(connector.getServerConfig().has_value());
    };

    // 初回に観測した改訂番号は基準値として記録するのみ
    server.setRevision(5);
    reload();
    CHECK(!connector.consumeConfigChanged());

    server.setRevision(6);
    reload();
    CHECK(connector.consumeConfigChanged());
    CHECK(!connector.consumeConfigChanged());

    reload();
    CHECK(!connector.consumeConfigChanged());

    // サーバ再起動による0への巻き戻りも変化として扱う
    server.setRevision(0);
    reload();
    CHECK(connector.consumeConfigChanged());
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
        {
            // 模擬サーバは順次接続を受け付けるため、先に切断する
            HazkeyServerConnector revisionConnector;
            testConfigRevisionChange(server, revisionConnector);
        }
        HazkeyServerConnector connector;
        readThroughHits(server, connector);
        toggleFullwidthDirectInvalidatesInputModeCache(server, connector);
        mutationInvalidates(server, connector);
        shiftReleaseTypeTracksLoneState(server, connector);
        fullCandidatesAlwaysRefetch(server, connector);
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
