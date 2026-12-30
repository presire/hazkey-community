/**
 * @file fcitx5_hazkey_test.cpp
 * @brief fcitx5-hazkeyの候補選択・プレエディット・ライブ変換トグルの単体テスト
 *
 * Fcitx 5 の候補リストのページ写像と注記・確定失敗時の縮退・継続入力時の確定通知、
 * HazkeyPreeditのインライン表示とカーソル位置、ライブ変換トグルのモード遷移を検証する
 */

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <array>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcitx/inputcontextmanager.h>
#include <fcitx/text.h>

#include "base.pb.h"
#include "config.pb.h"
#include "hazkey_candidate.h"
#include "hazkey_preedit.h"
#include "hazkey_server_connector.h"
#include "hazkey_socket_path.h"
#include "live_convert_mode.h"

namespace {

/// 指定数の候補を連番テキストで生成する
google::protobuf::RepeatedPtrField<
    hazkey::commands::CandidatesResult_Candidate>
makeCandidates(int count) {
    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        candidates;
    for (int index = 0; index < count; ++index) {
        candidates.Add()->set_text(std::to_string(index));
    }
    return candidates;
}

/// 訂正候補と通常候補を生成する
google::protobuf::RepeatedPtrField<
    hazkey::commands::CandidatesResult_Candidate>
makeCandidatesWithTypoCorrection() {
    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        candidates;
    candidates.Add()->set_text("しっっぱいした");
    auto* corrected = candidates.Add();
    corrected->set_text("失敗した");
    corrected->set_is_typo_correction(true);
    return candidates;
}

/**
 * @brief 訂正候補のみが注記を持ち、表記は変化しないことを検証する
 *
 * 注記の間隔は通常書体、注記本体のみが斜体になる
 * 注記はFcitx 5.1.9以降のみで、それ以前は訂正フラグと表記のみを検証する
 */
void testTypoCorrectionComment() {
    fcitx::HazkeyCandidateList candidates(makeCandidatesWithTypoCorrection());

    const auto& ordinary = candidates.getCandidate(0);
    const auto& corrected = candidates.getCandidate(1);

    assert(!ordinary.isTypoCorrection());
    assert(corrected.isTypoCorrection());
#ifdef HAZKEY_HAS_CANDIDATE_COMMENT
    assert(ordinary.comment().empty());
    // 表記との間隔として、全角空白2個を注記の先頭に付ける
    const auto& comment = corrected.comment();
    assert(comment.toString() == "\u3000\u3000*[訂正]*");
    assert(comment.size() == 2);
    assert(comment.stringAt(0) == "\u3000\u3000");
    assert(!(comment.formatAt(0) & fcitx::TextFormatFlag::Italic));
    assert(comment.stringAt(1) == "*[訂正]*");
    assert(comment.formatAt(1) & fcitx::TextFormatFlag::Italic);
#endif
    assert(corrected.text().toString() == "失敗した");
    assert(corrected.getPreedit().front() == "失敗した");

#ifdef HAZKEY_HAS_CANDIDATE_COMMENT
    // 複数の訂正候補の注記は、最も長い訂正候補の表記の後ろへ14桁で揃う
    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        aligned;
    aligned.Add()->set_text("m違える");
    for (const char* text : {"みちがえる", "間違える", "違える"}) {
        auto* entry = aligned.Add();
        entry->set_text(text);
        entry->set_is_typo_correction(true);
    }
    aligned.Add()->set_text("mちがえる");
    fcitx::HazkeyCandidateList alignedList(aligned);
    const auto& ordinaryComment = alignedList.getCandidate(0).comment();
    assert(ordinaryComment.empty());
    for (int i = 1; i <= 3; ++i) {
        const auto& entry = alignedList.getCandidate(i);
        assert(hazkey::frontend::displayColumns(entry.text().toString() +
                                                entry.comment().stringAt(0)) ==
               14);
        assert(entry.comment().stringAt(1) == "*[訂正]*");
    }
    assert(alignedList.getCandidate(4).comment().empty());
    assert(alignedList.getCandidate(2).text().toString() == "間違える");
#endif
    std::cout << "[PASS] typo correction comment\n";
}

/**
 * @brief 固定中の表記を一覧の行から省き、表記全体は確定とプレエディットに残ることを検証する
 *
 * 固定の表記で始まらない訂正候補は全体を表示し、注記は表示用の文字列の桁数で揃える
 */
void testPinnedCandidateDisplay() {
    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        data;
    data.Add()->set_text("会議で資料");
    auto* prefixedCorrection = data.Add();
    prefixedCorrection->set_text("会議で失敗した");
    prefixedCorrection->set_is_typo_correction(true);
    auto* unprefixedCorrection = data.Add();
    unprefixedCorrection->set_text("失敗");
    unprefixedCorrection->set_is_typo_correction(true);

    fcitx::HazkeyCandidateList pinned(data, "会議で");
    const auto& stripped = pinned.getCandidate(0);
    assert(stripped.text().toString() == "資料");
    assert(stripped.getPreedit()[0] == "会議で資料");
    assert(stripped.fallbackCommitText() == "会議で資料");

    const auto& corrected = pinned.getCandidate(1);
    assert(corrected.text().toString() == "失敗した");
    assert(corrected.getPreedit()[0] == "会議で失敗した");
    assert(corrected.fallbackCommitText() == "会議で失敗した");
#ifdef HAZKEY_HAS_CANDIDATE_COMMENT
    const auto& unprefixed = pinned.getCandidate(2);
    assert(unprefixed.text().toString() == "失敗");
    // 注記は、固定の表記を省いた表示用の文字列の最大桁数に揃う
    const int alignedColumns = hazkey::frontend::displayColumns(
        corrected.text().toString() + corrected.comment().stringAt(0));
    assert(alignedColumns == 12);
    assert(hazkey::frontend::displayColumns(
               unprefixed.text().toString() +
               unprefixed.comment().stringAt(0)) == alignedColumns);
#endif
    std::cout << "[PASS] pinned candidate display\n";
}

/**
 * @brief ページ内位置の有効判定を表で検証する
 *
 * 複数ページ・末尾の不完全ページ・サーバ形状・不正寸法・極端なページ番号をまとめて確認する
 */
void testPageLocalIndexInRange() {
    using fcitx::HazkeyCandidateList;
    /// ページ内位置の有効判定の一件分
    struct Case {
        int pageSize;  ///< ページ寸法
        int total;     ///< 候補総数
        int page;      ///< ページ番号
        int local;     ///< ページ内位置
        bool want;     ///< 期待する有効判定
    };
    const std::vector<Case> cases = {
        {5, 13, 0, 0, true},   {5, 13, 0, 4, true},
        {5, 13, 0, 5, false},  {5, 13, 1, 0, true},
        {5, 13, 2, 0, true},   {5, 13, 2, 2, true},
        {5, 13, 2, 3, false},
        {5, 13, 3, 0, false},  // 範囲外ページは折り返さない
        {0, 5, 0, 0, false},   {5, 0, 0, 0, false},
        {5, 5, -1, 0, false},  {5, 5, 0, -1, false},
        {5, 13, std::numeric_limits<int>::max(), 0, false},
    };
    for (const auto& tc : cases) {
        assert(HazkeyCandidateList::pageLocalIndexInRange(tc.pageSize, tc.total,
                                                          tc.page, tc.local) ==
               tc.want);
    }
    std::cout << "[PASS] page local index in range\n";
}

/**
 * @brief 主キーとテンキーの数字をページ内位置へ対応付け、修飾付きとナビゲーションを除外する
 *
 * NumLock・CapsLock・キーリピート・XKBグループのビットは無視する
 */
void testCandidateDigitPageLocalIndexMapsMainAndKeypadDigits() {
    const std::array mainDigits{FcitxKey_1, FcitxKey_2, FcitxKey_3,
                                FcitxKey_4, FcitxKey_5, FcitxKey_6,
                                FcitxKey_7, FcitxKey_8, FcitxKey_9,
                                FcitxKey_0};
    const std::array keypadDigits{FcitxKey_KP_1, FcitxKey_KP_2,
                                  FcitxKey_KP_3, FcitxKey_KP_4,
                                  FcitxKey_KP_5, FcitxKey_KP_6,
                                  FcitxKey_KP_7, FcitxKey_KP_8,
                                  FcitxKey_KP_9, FcitxKey_KP_0};

    // XIM は X のキー状態 (XKB グループのビットを含む) をそのまま渡す
    const fcitx::KeyStates xkbGroup(1U << 13);
    const std::array nonModifierStates{
        fcitx::KeyStates(fcitx::KeyState::NumLock),
        fcitx::KeyStates(fcitx::KeyState::CapsLock),
        fcitx::KeyStates(fcitx::KeyState::Repeat),
        xkbGroup,
        xkbGroup | fcitx::KeyState::NumLock,
    };

    for (const auto& digits : {mainDigits, keypadDigits}) {
        int expectedIndex = 0;
        for (const auto keySym : digits) {
            assert(fcitx::candidateDigitPageLocalIndex(fcitx::Key{keySym}) ==
                   expectedIndex);
            for (const auto states : nonModifierStates) {
                assert(fcitx::candidateDigitPageLocalIndex(
                           fcitx::Key{keySym, states}) == expectedIndex);
            }
            ++expectedIndex;
        }
    }

    // 実修飾子付きとナビゲーションのkeysymは候補番号にしない
    using fcitx::Key;
    using fcitx::KeyState;
    const std::array modifiers{KeyState::Alt,   KeyState::Shift,
                               KeyState::Ctrl,  KeyState::Mod5,
                               KeyState::Super, KeyState::Meta};
    for (const auto modifier : modifiers) {
        assert(!fcitx::candidateDigitPageLocalIndex(Key{FcitxKey_1, modifier}));
        assert(
            !fcitx::candidateDigitPageLocalIndex(Key{FcitxKey_KP_1, modifier}));
    }
    assert(!fcitx::candidateDigitPageLocalIndex(
        Key{FcitxKey_1, fcitx::KeyStates(1U << 13) | KeyState::Alt}));
    assert(!fcitx::candidateDigitPageLocalIndex(
        Key{FcitxKey_exclam, KeyState::Shift}));
    assert(!fcitx::candidateDigitPageLocalIndex(Key{FcitxKey_KP_End}));
    assert(!fcitx::candidateDigitPageLocalIndex(Key{FcitxKey_KP_Insert}));
    std::cout << "[PASS] candidate digit page local index\n";
}

/// テンキーの文字キーは、修飾キー付きの場合のみ対象外とする
void testUnmodifiedKeypadCharKeyChecksModifiers() {
    using fcitx::KeyState;
    using fcitx::KeyStates;
    const std::array keypadChars{FcitxKey_KP_0, FcitxKey_KP_Decimal,
                                 FcitxKey_KP_Add, FcitxKey_KP_Separator};
    const std::array nonModifierStates{
        KeyStates{},
        KeyStates(KeyState::NumLock) | KeyState::CapsLock,
        KeyStates(1U << 13) | KeyState::NumLock,
    };
    const std::array modifierStates{
        KeyStates(KeyState::Shift),
        KeyStates(KeyState::Ctrl) | KeyState::Alt | KeyState::Shift,
        KeyStates(KeyState::Mod5),
        KeyStates(1U << 13) | KeyState::Alt,
    };
    for (const auto keySym : keypadChars) {
        for (const auto states : nonModifierStates) {
            assert(fcitx::isUnmodifiedKeypadCharKey(fcitx::Key{keySym, states}));
        }
        for (const auto states : modifierStates) {
            assert(!fcitx::isUnmodifiedKeypadCharKey(fcitx::Key{keySym, states}));
        }
    }
    assert(!fcitx::isUnmodifiedKeypadCharKey(fcitx::Key{FcitxKey_1}));
    assert(!fcitx::isUnmodifiedKeypadCharKey(fcitx::Key{FcitxKey_a}));
    std::cout << "[PASS] unmodified keypad char key checks modifiers\n";
}

/// 末尾ページの空き位置では選択せず、実在位置は選択する
void testFinalPageEmptySlotIsNoOp() {
    fcitx::HazkeyCandidateList candidates(makeCandidates(13));
    candidates.setPageSize(5);
    candidates.setPage(2);
    candidates.setCursorIndex(0);
    assert(candidates.globalCursorIndex() == 10);
    candidates.setCursorIndex(3);
    assert(candidates.globalCursorIndex() == 10);
    candidates.setCursorIndex(4);
    assert(candidates.globalCursorIndex() == 10);
    candidates.setCursorIndex(2);
    assert(candidates.globalCursorIndex() == 12);
    std::cout << "[PASS] final page empty slot is no-op\n";
}

/// ページ移動後もフォーカス中はカーソルを保ち、非フォーカスでは設定しない
void testCandidateListPagingSelection() {
    fcitx::HazkeyCandidateList focused(makeCandidates(13));
    focused.setPageSize(5);
    focused.focus();
    assert(focused.focused());
    assert(focused.cursorIndex() == 0);
    for (int page = 1; page <= 2; ++page) {
        focused.toPageable()->next();
        assert(focused.currentPage() == page);
        assert(focused.cursorIndex() == 0);
        assert(focused.globalCursorIndex() == page * 5);
        // ページ移動後にカーソル位置の候補を安全に取得できる
        (void)focused.getCandidate(focused.cursorIndex());
    }

    fcitx::HazkeyCandidateList unfocused(makeCandidates(13));
    unfocused.setPageSize(5);
    assert(unfocused.cursorIndex() == -1);
    assert(!unfocused.focused());
    unfocused.toPageable()->next();
    assert(unfocused.currentPage() == 1);
    assert(unfocused.cursorIndex() == -1);
    assert(!unfocused.focused());

    // 候補0件では例外にせず何もしない
    fcitx::HazkeyCandidateList empty(makeCandidates(0));
    empty.setPageSize(5);
    empty.focus();
    assert(!empty.focused());
    assert(empty.cursorIndex() == -1);

    // 2ページ目を表示中のfocus()はそのページの先頭へカーソルを置く
    fcitx::HazkeyCandidateList pageOne(makeCandidates(13));
    pageOne.setPageSize(5);
    pageOne.toPageable()->next();
    assert(pageOne.currentPage() == 1);
    pageOne.focus();
    assert(pageOne.currentPage() == 1);
    assert(pageOne.globalCursorIndex() == 5);
    assert(pageOne.cursorIndex() == 0);
    std::cout << "[PASS] candidate list paging selection\n";
}

/// 候補UIのページ移動は選択中の一覧でのみ通知し、キー操作のページ移動では通知しない
void testCandidateListPagingNotification() {
    fcitx::HazkeyCandidateList list(makeCandidates(13));
    list.setPageSize(5);
    std::vector<int> notified;  // 通知時点の全体位置
    list.setPagingHandler(
        [&] { notified.push_back(list.globalCursorIndex()); });

    // 未選択の一覧はページのみ移動する
    list.toPageable()->next();
    list.toPageable()->prev();
    assert(notified.empty());

    list.focus();
    list.toPageable()->prev();  // 先頭ページでは動かない
    assert(notified.empty());
    list.toPageable()->next();
    list.toPageable()->next();
    list.toPageable()->next();  // 末尾ページでは動かない
    list.toPageable()->prev();
    assert((notified == std::vector<int>{5, 10, 5}));

    list.nextPage();
    list.prevPage();
    assert(notified.size() == 3);
    std::cout << "[PASS] candidate list paging notification\n";
}

/// ポインタ選択時にページ内位置を全体位置へ変換し、範囲外は拒否する
void testPointerSelectionMapsPageLocalIndex() {
    fcitx::HazkeyCandidateList candidates(makeCandidates(13));
    candidates.setPageSize(5);
    candidates.candidate(0).select(nullptr);
    assert(candidates.globalCursorIndex() == 0);
    candidates.setPage(1);
    candidates.candidate(2).select(nullptr);
    assert(candidates.globalCursorIndex() == 7);
    candidates.setPage(2);
    candidates.candidate(2).select(nullptr);
    assert(candidates.globalCursorIndex() == 12);

    assert(!candidates.selectCandidate(13));
    assert(candidates.globalCursorIndex() == 12);
    std::cout << "[PASS] pointer selection maps page local index\n";
}

/// 確定文字列の送出のみを記録するテスト用入力コンテキスト
class RecordingInputContext final : public fcitx::InputContext {
   public:
    explicit RecordingInputContext(fcitx::InputContextManager& manager)
        : fcitx::InputContext(manager) {
        created();
        setCapabilityFlags(fcitx::CapabilityFlag::Preedit);
    }
    ~RecordingInputContext() override { destroy(); }
    const char* frontend() const override { return "test"; }
    const std::vector<std::string>& commits() const { return commits_; }

   protected:
    void commitStringImpl(const std::string& text) override {
        commits_.push_back(text);
    }
    void deleteSurroundingTextImpl(int, unsigned int) override {}
    void forwardKeyImpl(const fcitx::ForwardKeyEvent&) override {}
    void updatePreeditImpl() override {}

   private:
    std::vector<std::string> commits_;
};

/// 確定RPCへの応答方法
enum class CommitResponse {
    Accept,  ///< 要求の確定文字列を返して全確定を受理する
    Reject,  ///< 失敗応答を返す
    Drop,    ///< 応答を返さず切断する
    Legacy,  ///< 旧レイアウトとして空の確定文字列を返す
};

/**
 * @brief 受け取った確定RPCを記録する模擬サーバ
 *
 * 一時ディレクトリのソケットで待ち受けて、XDG_RUNTIME_DIRをそのディレクトリへ向ける
 * 同じ接続で続けて送られた要求も数えるため、接続はクライアントが閉じるまで保つ (Dropを除く)
 * 利用側の接続 (HazkeyServerConnector) は、このオブジェクトより先に破棄すること
 */
class FakeCommitServer {
   public:
    explicit FakeCommitServer(CommitResponse response) : response_(response) {
        char dirTmpl[] = "/tmp/hazkey-fcitx-fallback-test-XXXXXX";
        char* dir = mkdtemp(dirTmpl);
        assert(dir != nullptr);
        root_ = dir;
        const std::string sockPath =
            hazkey::frontend::serverSocketPath(root_, getuid());
        assert(setenv("XDG_RUNTIME_DIR", root_.c_str(), 1) == 0);
        HazkeyServerConnector::setTestReadTimeoutSeconds(1);

        listenFd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        assert(listenFd_ >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sockPath.c_str(),
                     sizeof(addr.sun_path) - 1);
        assert(bind(listenFd_, reinterpret_cast<sockaddr*>(&addr),
                    sizeof(addr)) == 0);
        assert(listen(listenFd_, 4) == 0);
        thread_ = std::thread([this] { serve(); });
    }

    ~FakeCommitServer() {
        shutdown(listenFd_, SHUT_RDWR);
        close(listenFd_);
        thread_.join();
        HazkeyServerConnector::clearTestHooks();
        std::filesystem::remove_all(root_);
    }

    FakeCommitServer(const FakeCommitServer&) = delete;
    FakeCommitServer& operator=(const FakeCommitServer&) = delete;

    /// 受信した確定RPCを受信順に返す (応答を受け取った後に呼ぶ)
    std::vector<hazkey::commands::CommitComposition> commits() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return commits_;
    }

   private:
    void serve() {
        while (true) {
            const int fd = accept(listenFd_, nullptr, nullptr);
            if (fd < 0) break;
            while (serveRequest(fd)) {
            }
            close(fd);  // Dropは応答を返さず切断して応答喪失を再現する
        }
    }

    /// 要求を1件処理して、接続を続ける場合はtrueを返す
    bool serveRequest(int fd) {
        uint32_t netLen = 0;
        if (recv(fd, &netLen, sizeof(netLen), MSG_WAITALL) !=
            static_cast<ssize_t>(sizeof(netLen))) {
            return false;
        }
        const uint32_t len = ntohl(netLen);
        std::string wire(len, '\0');
        if (recv(fd, wire.data(), len, MSG_WAITALL) !=
            static_cast<ssize_t>(len)) {
            return false;
        }
        hazkey::RequestEnvelope req;
        if (!req.ParseFromString(wire) ||
            req.payload_case() != hazkey::RequestEnvelope::kCommitComposition) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            commits_.push_back(req.commit_composition());
        }
        if (response_ == CommitResponse::Drop) {
            return false;
        }
        hazkey::ResponseEnvelope resp;
        if (response_ == CommitResponse::Reject) {
            resp.set_status(hazkey::FAILED);
        } else {
            resp.set_status(hazkey::SUCCESS);
            auto* result = resp.mutable_commit_composition_result();
            result->set_is_full_commit(true);
            result->set_committed_text(
                response_ == CommitResponse::Legacy
                    ? ""
                    : req.commit_composition().committed_text());
        }
        std::string out;
        resp.SerializeToString(&out);
        const uint32_t outLen = htonl(static_cast<uint32_t>(out.size()));
        send(fd, &outLen, sizeof(outLen), MSG_NOSIGNAL);
        send(fd, out.data(), out.size(), MSG_NOSIGNAL);
        return true;
    }

    const CommitResponse response_;
    std::string root_;
    int listenFd_ = -1;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::vector<hazkey::commands::CommitComposition> commits_;
};

/**
 * @brief 応答喪失・失敗・旧レイアウトのいずれでも選択候補を失わないことを検証する
 *
 * 候補Aの表示中に数字キーで候補Bへ移した状態で確定RPCを送り、
 * 選択前のプレエディットではなく候補Bと残り読みを1回のみ送出し、確定RPCを再送しないことを確認する
 * @param response 模擬サーバの応答方法
 */
void runFallbackCommitCase(CommitResponse response) {
    FakeCommitServer server(response);

    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        data;
    auto* candA = data.Add();
    candA->set_text("候補A");
    candA->set_sub_hiragana("のこり");
    auto* candB = data.Add();
    candB->set_text("候補B");
    candB->set_sub_hiragana("のこり");

    fcitx::InputContextManager manager;
    RecordingInputContext ic(manager);
    fcitx::HazkeyPreedit preedit(&ic);
    fcitx::HazkeyCandidateList list(data);
    list.setPageSize(5);
    list.focus();
    // 画面上は候補A＋残り読みが表示されている
    preedit.setSimplePreedit(list.getCandidate(0).fallbackCommitText());
    assert(preedit.commitText() == "候補Aのこり");

    // 数字キー[2]でカーソルのみ候補Bへ移す (preedit_は候補Aのまま)
    const auto localIdx =
        fcitx::candidateDigitPageLocalIndex(fcitx::Key{FcitxKey_2});
    assert(localIdx.has_value() && *localIdx == 1);
    list.setCursorIndex(*localIdx);
    assert(preedit.commitText() == "候補Aのこり");

    HazkeyServerConnector connector;
    const auto dispatch =
        fcitx::executeCandidateCommit(&ic, connector, list, preedit);
    assert(dispatch.action == fcitx::CandidateCommitAction::FallbackCommitted);
    assert(dispatch.committedText == "候補Bのこり");
    assert(ic.commits().size() == 1);
    assert(ic.commits()[0] == "候補Bのこり");
    assert(server.commits().size() == 1);  // 確定RPCを再送しない
}

/// 候補を選んだまま入力を続ける場面の候補 (残りの読みがある候補を7件)
google::protobuf::RepeatedPtrField<
    hazkey::commands::CandidatesResult_Candidate>
makeCandidatesWithRest() {
    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        candidates;
    for (int index = 0; index < 7; ++index) {
        auto* candidate = candidates.Add();
        candidate->set_text("候補" + std::to_string(index));
        candidate->set_sub_hiragana("のこり");
    }
    return candidates;
}

/**
 * @brief 表示が選択中の候補のままの場合に、COMMIT_CANDIDATEを全体の位置と表記で1回のみ送る
 *
 * 通知はアプリへ文字列を送出せず、失敗しても再送せず、呼び出し側の送出を妨げない
 * @param response 模擬サーバの応答方法
 */
void runSelectedCandidateCommitCase(CommitResponse response) {
    FakeCommitServer server(response);

    fcitx::InputContextManager manager;
    RecordingInputContext ic(manager);
    fcitx::HazkeyPreedit preedit(&ic);
    fcitx::HazkeyCandidateList list(makeCandidatesWithRest());
    list.setPageSize(5);
    // 2ページ目の2件目 (全体の位置は6) を選択して、実際の表示と同じ形でプレエディットへ反映する
    list.setPage(1);
    list.setCursorIndex(1);
    preedit.setMultiSegmentPreedit(
        list.getCandidate(list.cursorIndex()).getPreedit(), 0);

    HazkeyServerConnector connector;
    fcitx::notifySelectedCandidateCommit(connector, &list, preedit.text(),
                                         /*isSuggestList=*/false);
    assert(ic.commits().empty());

    const auto commits = server.commits();
    assert(commits.size() == 1);
    assert(commits[0].kind() == hazkey::commands::COMMIT_CANDIDATE);
    assert(commits[0].candidate_index() == 6);
    assert(commits[0].committed_text() == "候補6");

    preedit.commitPreedit();
    assert(ic.commits().size() == 1);
    assert(ic.commits()[0] == "候補6のこり");
}

/// 受理・応答喪失・失敗・旧レイアウト応答のいずれでも、通知は1回のみで送出を妨げない
void testSelectedCandidateCommitIsSentOnce() {
    runSelectedCandidateCommitCase(CommitResponse::Accept);
    runSelectedCandidateCommitCase(CommitResponse::Drop);
    runSelectedCandidateCommitCase(CommitResponse::Reject);
    runSelectedCandidateCommitCase(CommitResponse::Legacy);
    std::cout << "[PASS] selected candidate commit is sent once\n";
}

/// 表示が候補と異なる、候補が未選択、予測候補の一覧、一覧が無い場合は通知しない
void testSelectedCandidateCommitIsSkipped() {
    FakeCommitServer server(CommitResponse::Accept);

    fcitx::HazkeyCandidateList list(makeCandidatesWithRest());
    list.setPageSize(5);

    HazkeyServerConnector connector;
    const auto notify = [&](const fcitx::HazkeyCandidateList* candidates,
                            const std::string& shownText, bool isSuggestList) {
        fcitx::notifySelectedCandidateCommit(connector, candidates, shownText,
                                             isSuggestList);
    };

    // 候補が未選択
    notify(&list, "候補0のこり", false);
    notify(nullptr, "候補0のこり", false);

    list.focus();
    // [F7]等で表示を変えた後
    notify(&list, "コウホゼロノコリ", false);
    // 残りの読みを含まない表示
    notify(&list, "候補0", false);
    // ページ移動でカーソルのみ移り、表示は前の候補のまま
    list.nextPage();
    notify(&list, "候補0のこり", false);
    // 予測候補の一覧
    notify(&list, "候補5のこり", true);
    assert(server.commits().empty());

    // 同じ一覧でも条件が揃えば通知する (上の確認が素通りでないことを示す)
    notify(&list, "候補5のこり", false);
    assert(server.commits().size() == 1);
    assert(server.commits()[0].candidate_index() == 5);
    std::cout << "[PASS] selected candidate commit is skipped\n";
}

/// 確定RPCの応答喪失・失敗・旧レイアウト応答の3通りで縮退確定が成立することを確認する
void testFallbackCommitOnTransportFailureOrLegacyResponse() {
    runFallbackCommitCase(CommitResponse::Drop);
    runFallbackCommitCase(CommitResponse::Reject);
    runFallbackCommitCase(CommitResponse::Legacy);
    std::cout << "[PASS] fallback commit on transport failure or legacy response\n";
}

/**
 * @brief 検証に使用する表示モードの一件分
 */
struct DisplayMode {
    bool inlinePreedit;  ///< インライン表示を検証する場合はtrue
    const char* name;    ///< 表示用のモード名
};

/// 両方の表示モードを常に同じ表で検証する
const std::vector<DisplayMode> kModes = {{false, "non-inline"},
                                        {true, "inline"}};

/**
 * @class FakeInputContext
 * @brief InputPanelとcommitStringの結果を検証するためのテスト用InputContext
 */
class FakeInputContext final : public fcitx::InputContext {
   public:
    /**
     * @brief 指定した能力フラグを持つテスト用InputContextを生成する
     * @param manager 所属させるInputContextManager
     * @param flags テスト対象へ与える能力フラグ
     */
    FakeInputContext(fcitx::InputContextManager& manager,
                     fcitx::CapabilityFlags flags)
        : fcitx::InputContext(manager) {
        created();
        setCapabilityFlags(flags);
    }

    /// Fcitx 5のInputContext規約に従い破棄前にdestroy()を呼ぶ
    ~FakeInputContext() override { destroy(); }

    /// テスト用フロントエンド名を返す
    const char* frontend() const override { return "test"; }

    /// 最後に確定された文字列を返す
    const std::string& lastCommitted() const { return lastCommitted_; }

   protected:
    /// 確定文字列を検証用に記録する
    void commitStringImpl(const std::string& text) override {
        lastCommitted_ = text;
    }
    void deleteSurroundingTextImpl([[maybe_unused]] int offset,
                                   [[maybe_unused]] unsigned int size) override {}
    void forwardKeyImpl(
        [[maybe_unused]] const fcitx::ForwardKeyEvent& key) override {}
    void updatePreeditImpl() override {}

   private:
    std::string lastCommitted_;  ///< 最後にcommitStringImplで受け取った確定文字列
};

/// 表示モードに応じて使用される側のプレエディットを返す
const fcitx::Text& activePreedit(const fcitx::InputContext& ic,
                                 bool inlinePreedit) {
    return inlinePreedit ? ic.inputPanel().clientPreedit()
                         : ic.inputPanel().preedit();
}

/// 表示モードに応じて未使用となる側のプレエディットを返す
const fcitx::Text& inactivePreedit(const fcitx::InputContext& ic,
                                   bool inlinePreedit) {
    return inlinePreedit ? ic.inputPanel().preedit()
                         : ic.inputPanel().clientPreedit();
}

/// セグメントを連結した文字列を返す
std::string joinedText(const fcitx::Text& text) {
    std::string joined;
    for (size_t i = 0; i < text.size(); ++i) {
        joined += text.stringAt(i);
    }
    return joined;
}

/// 全セグメントが同じ書式かを返す
bool allSegmentsHave(const fcitx::Text& text, fcitx::TextFormatFlag flag) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.formatAt(i) != flag) {
            return false;
        }
    }
    return true;
}

/**
 * @brief setSimplePreeditが非インラインではカーソル未設定、インラインではUTF-8バイト末尾へ置くことを検証する
 */
void testSimplePreedit() {
    /// 単一セグメント表示の一件分
    struct Case {
        const char* text;  ///< 表示する文字列
    };
    const std::vector<Case> cases = {
        {"hello"}, {"こんにちは"}, {"あ😀い"}, {"あ👩‍💻"}, {""}};
    for (const auto& mode : kModes) {
        for (const auto& tc : cases) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setSimplePreedit(tc.text);

            const std::string text(tc.text);
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(shown.toString() == text);
            assert(shown.cursor() ==
                   (mode.inlinePreedit ? static_cast<int>(text.size()) : -1));
            assert(inactivePreedit(ic, mode.inlinePreedit).empty());
            if (text.empty()) {
                assert(shown.empty());
            } else {
                assert(joinedText(shown) == text);
                assert(allSegmentsHave(shown, fcitx::TextFormatFlag::Underline));
            }
        }
    }
    std::cout << "[PASS] simple preedit\n";
}

/**
 * @brief 固定中の表記と一致する先頭のみが太字になり、表示とカーソルは変わらないことを検証する
 */
void testSimplePreeditPinned() {
    /// 固定中の表示の一件分
    struct Case {
        const char* text;    ///< 表示する文字列
        const char* pinned;  ///< 先頭に固定している表記
        const char* bold;    ///< 太字になる範囲
    };
    const std::vector<Case> cases = {{"会議を使う", "会議", "会議"},
                                     {"会議", "会議", "会議"},
                                     {"かいぎ", "会議", ""},
                                     {"会", "会議", ""},
                                     {"会議を使う", "", ""}};
    for (const auto& mode : kModes) {
        for (const auto& tc : cases) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setSimplePreedit(tc.text, tc.pinned);

            const std::string text(tc.text);
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(joinedText(shown) == text);
            assert(shown.cursor() ==
                   (mode.inlinePreedit ? static_cast<int>(text.size()) : -1));
            std::string bold;
            for (size_t i = 0; i < shown.size(); ++i) {
                assert(shown.formatAt(static_cast<int>(i)).test(fcitx::TextFormatFlag::Underline));
                if (shown.formatAt(static_cast<int>(i)).test(fcitx::TextFormatFlag::Bold)) {
                    bold += shown.stringAt(static_cast<int>(i));
                }
            }
            assert(bold == tc.bold);
        }
    }
    std::cout << "[PASS] simple preedit pinned\n";
}

/**
 * @brief setRawPreeditWithCaretがインライン有無に依らず指定UTF-8バイト位置へカーソルを置くことを検証する
 */
void testRawPreeditWithCaret() {
    for (const auto& mode : kModes) {
        for (const int cursor : {7, 0}) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setRawPreeditWithCaret("あ😀い", cursor);
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(shown.toString() == "あ😀い");
            assert(shown.cursor() == cursor);
            assert(joinedText(shown) == "あ😀い");
            assert(allSegmentsHave(shown, fcitx::TextFormatFlag::Underline));
            assert(inactivePreedit(ic, mode.inlinePreedit).empty());
        }
    }
    std::cout << "[PASS] raw preedit with caret\n";
}

/**
 * @brief setSimplePreeditHighlightedが先頭カーソル (0) で単一セグメントを強調表示することを検証する
 */
void testSimplePreeditHighlighted() {
    for (const auto& mode : kModes) {
        fcitx::InputContextManager manager;
        FakeInputContext ic(
            manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                        : fcitx::CapabilityFlags{});
        fcitx::HazkeyPreedit preedit(&ic);
        preedit.setSimplePreeditHighlighted("漢字");
        const auto& shown = activePreedit(ic, mode.inlinePreedit);
        assert(shown.toString() == "漢字");
        assert(shown.cursor() == 0);
        assert(shown.size() == 1);
        assert(shown.formatAt(0) == fcitx::TextFormatFlag::HighLight);
        assert(inactivePreedit(ic, mode.inlinePreedit).empty());
    }
    std::cout << "[PASS] simple preedit highlighted\n";
}

/**
 * @brief setMultiSegmentPreeditが文節位置に応じて装飾とUTF-8バイトカーソルを設定することを検証する
 *
 * 負のcursorSegmentは未設定へ、インラインではUTF-8バイト末尾 (空は0) へ解決する
 */
void testMultiSegmentPreedit() {
    /// 複数セグメント表示の一件分
    struct Case {
        std::vector<std::string> segments;  ///< 文節列
        int cursorSegment;                  ///< カーソルを置く文節番号
    };
    const std::vector<Case> cases = {
        {{"変換", "ちゅう"}, 0},
        {{"確定", "変換", "残り"}, 1},
        {{"あ", "😀い"}, -1},
        {{}, -1},
    };
    for (const auto& mode : kModes) {
        for (const auto& tc : cases) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setMultiSegmentPreedit(tc.segments, tc.cursorSegment);

            std::string expectedText;
            for (const auto& segment : tc.segments) {
                expectedText += segment;
            }
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(shown.toString() == expectedText);
            assert(joinedText(shown) == expectedText);
            assert(inactivePreedit(ic, mode.inlinePreedit).empty());
            if (tc.segments.empty()) {
                assert(shown.empty());
                assert(shown.cursor() == (mode.inlinePreedit ? 0 : -1));
                continue;
            }
            if (tc.cursorSegment < 0) {
                assert(shown.cursor() ==
                       (mode.inlinePreedit
                            ? static_cast<int>(expectedText.size())
                            : -1));
                assert(allSegmentsHave(shown,
                                       fcitx::TextFormatFlag::Underline));
                continue;
            }
            assert(shown.cursor() ==
                   static_cast<int>([&] {
                       std::string prefix;
                       for (int i = 0; i < tc.cursorSegment; ++i) {
                           prefix += tc.segments[i];
                       }
                       return prefix.size();
                   }()));
            assert(shown.size() == tc.segments.size());
            for (size_t i = 0; i < tc.segments.size(); ++i) {
                assert(shown.stringAt(i) == tc.segments[i]);
                const auto expectedFormat =
                    static_cast<int>(i) == tc.cursorSegment
                        ? fcitx::TextFormatFlag::HighLight
                        : (static_cast<int>(i) < tc.cursorSegment
                               ? fcitx::TextFormatFlag::NoFlag
                               : fcitx::TextFormatFlag::Underline);
                assert(shown.formatAt(i) == expectedFormat);
            }
        }
    }
    std::cout << "[PASS] multi segment preedit\n";
}

/**
 * @brief text()とcommitPreedit()がインライン・非インライン双方で設定文字列を扱うことを検証する
 */
void testTextAndCommitPreedit() {
    for (const auto& mode : kModes) {
        fcitx::InputContextManager manager;
        FakeInputContext ic(
            manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                        : fcitx::CapabilityFlags{});
        fcitx::HazkeyPreedit preedit(&ic);
        preedit.setSimplePreedit("変換結果");
        assert(preedit.text() == "変換結果");
        preedit.commitPreedit();
        assert(ic.lastCommitted() == "変換結果");
    }
    std::cout << "[PASS] text and commit preedit\n";
}

using M = hazkey::config::Profile_AutoConvertMode;

/// 現在モードと記憶モードから、次モードと更新後の記憶モードを表で確認する
void testLiveConvertModeTransition() {
    /// 遷移の一件分
    struct Case {
        M current;           ///< 現在モード
        M rememberedBefore;  ///< 切替前の記憶モード
        M expectedNext;      ///< 期待する次モード
        M expectedRemembered;///< 期待する更新後の記憶モード
        const char* name;    ///< 検証表示用の名前
    };
    const Case cases[] = {
        // 無効時は記憶済みの有効モードへ戻る
        {M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         "DISABLED + remembered=ALWAYS -> ALWAYS"},
        // 有効化中の無効化は現在モードを記憶する
        {M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         "ALWAYS -> DISABLED, remembered=ALWAYS"},
        {M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         "FOR_MULTIPLE_CHARS -> DISABLED, remembered=FOR_MULTIPLE_CHARS"},
        // ALWAYSとFOR_MULTIPLE_CHARSは互いに直接遷移せず、無効を挟んで復帰する
        {M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         "DISABLED + remembered=FOR_MULTIPLE_CHARS -> FOR_MULTIPLE_CHARS"},
    };
    for (const auto& tc : cases) {
        M remembered = tc.rememberedBefore;
        const M next = fcitx::computeNextAutoConvertMode(tc.current, remembered);
        assert(next == tc.expectedNext);
        assert(remembered == tc.expectedRemembered);
        std::cout << "[PASS] " << tc.name << "\n";
    }
    std::cout << "[PASS] live convert mode transition\n";
}

}  // namespace

/**
 * @brief fcitx5-hazkeyの単体テストを実行する
 * @return 常に零
 */
int main() {
    testFallbackCommitOnTransportFailureOrLegacyResponse();
    testSelectedCandidateCommitIsSentOnce();
    testSelectedCandidateCommitIsSkipped();
    testPageLocalIndexInRange();
    testCandidateDigitPageLocalIndexMapsMainAndKeypadDigits();
    testUnmodifiedKeypadCharKeyChecksModifiers();
    testFinalPageEmptySlotIsNoOp();
    testCandidateListPagingSelection();
    testCandidateListPagingNotification();
    testTypoCorrectionComment();
    testPinnedCandidateDisplay();
    testPointerSelectionMapsPageLocalIndex();
    testSimplePreedit();
    testSimplePreeditPinned();
    testRawPreeditWithCaret();
    testSimplePreeditHighlighted();
    testMultiSegmentPreedit();
    testTextAndCommitPreedit();
    testLiveConvertModeTransition();
    return 0;
}
