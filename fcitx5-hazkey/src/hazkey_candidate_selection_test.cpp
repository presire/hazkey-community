/**
 * @file hazkey_candidate_selection_test.cpp
 * @brief 候補リストのページ写像・数字キー選択・注記・確定失敗時の縮退を検証する
 *
 * Fcitx 5 の候補リストがページ内位置と全体位置を正しく対応付けることと
 * 候補確定RPCが失敗しても表示中の候補を失わないことを確認する
 */

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#include <fcitx/inputcontextmanager.h>
#include <iostream>
#include "base.pb.h"
#include "hazkey_candidate.h"
#include "hazkey_preedit.h"
#include "hazkey_server_connector.h"
#include "hazkey_socket_path.h"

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

/// 学習情報の有無が異なる候補を生成する
google::protobuf::RepeatedPtrField<
    hazkey::commands::CandidatesResult_Candidate>
makeCandidatesWithLearningMetadata() {
    google::protobuf::RepeatedPtrField<
        hazkey::commands::CandidatesResult_Candidate>
        candidates;
    auto* learnedCandidate = candidates.Add();
    learnedCandidate->set_text("learned");
    learnedCandidate->set_has_learning_entry(true);
    candidates.Add()->set_text("ordinary");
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
 * @brief 訂正候補だけが注記を持ち、表記は変わらないことを検証する
 *
 * 注記の間隔は通常書体、注記本体だけが斜体になる
 * 注記はFcitx 5.1.9以降のみで、それ以前は訂正フラグと表記だけを検証する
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
        {5, 13, 1, 4, true},   {5, 13, 1, 5, false},
        {5, 13, 2, 0, true},   {5, 13, 2, 2, true},
        {5, 13, 2, 3, false},  {5, 13, 2, 4, false},
        {5, 13, 3, 0, false},  // 範囲外ページは折り返さない
        {9, 10, 0, 8, true},   {9, 10, 0, 9, false},
        {9, 10, 1, 0, true},   {9, 10, 1, 1, false},
        {3, 3, 0, 2, true},    {3, 3, 0, 3, false},
        {0, 5, 0, 0, false},   {-1, 5, 0, 0, false},
        {5, 0, 0, 0, false},   {5, -1, 0, 0, false},
        {5, 5, -1, 0, false},  {5, 5, 0, -1, false},
        {5, 13, std::numeric_limits<int>::max(), 0, false},
        {10, 13, std::numeric_limits<int>::max(), 0, false},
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

/// 修飾キー付きのテンキーはアプリケーションへ渡すため受け付けない
void testUnmodifiedKeypadCharKeyRejectsRealModifiers() {
    using fcitx::KeyState;
    using fcitx::KeyStates;
    const std::array keypadChars{FcitxKey_KP_0, FcitxKey_KP_9,
                                 FcitxKey_KP_Decimal, FcitxKey_KP_Add,
                                 FcitxKey_KP_Subtract, FcitxKey_KP_Multiply,
                                 FcitxKey_KP_Divide, FcitxKey_KP_Equal,
                                 FcitxKey_KP_Separator};
    const std::array modifierStates{
        KeyStates(KeyState::Shift),
        KeyStates(KeyState::Ctrl),
        KeyStates(KeyState::Alt),
        KeyStates(KeyState::Super),
        KeyStates(KeyState::Meta),
        KeyStates(KeyState::Mod5),
        KeyStates(KeyState::Ctrl) | KeyState::Alt | KeyState::Shift,
        KeyStates(1U << 13) | KeyState::Alt,
    };
    for (const auto keySym : keypadChars) {
        for (const auto states : modifierStates) {
            assert(!fcitx::isUnmodifiedKeypadCharKey(fcitx::Key{keySym, states}));
        }
    }
    std::cout << "[PASS] unmodified keypad char key rejects real modifiers\n";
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
    std::cout << "[PASS] candidate list paging selection\n";
}

/// 学習情報の読み取り専用アクセスが候補メタデータを反映する
void testLearningMetadataAccessors() {
    fcitx::HazkeyCandidateList candidates(makeCandidatesWithLearningMetadata());
    assert(candidates.getCandidate(0).hasLearningEntry());
    assert(!candidates.getCandidate(1).hasLearningEntry());
    std::cout << "[PASS] learning metadata accessors\n";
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

/// 確定文字列の送出だけを記録するテスト用入力コンテキスト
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
    Reject,  ///< 失敗応答を返す
    Drop,    ///< 応答を返さず切断する
    Legacy,  ///< 旧レイアウトとして空の確定文字列を返す
};

/**
 * @brief 応答喪失・失敗・旧レイアウトのいずれでも選択候補を失わないことを検証する
 *
 * 候補Aの表示中に数字キーで候補Bへ移した状態で確定RPCを送り、
 * 選択前のpreeditではなく候補Bと残り読みを1回だけ送出し、確定RPCを再送しないことを確認する
 * @param response 模擬サーバの応答方法
 */
void runFallbackCommitCase(CommitResponse response) {
    char dirTmpl[] = "/tmp/hazkey-fcitx-fallback-test-XXXXXX";
    char* dir = mkdtemp(dirTmpl);
    assert(dir != nullptr);
    const std::string root(dir);
    const std::string sockPath = hazkey::frontend::serverSocketPath(root, getuid());
    assert(setenv("XDG_RUNTIME_DIR", root.c_str(), 1) == 0);
    HazkeyServerConnector::setTestReadTimeoutSeconds(1);

    int listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listenFd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
    assert(bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    assert(listen(listenFd, 4) == 0);

    std::atomic<int> commitRequests{0};
    std::atomic<bool> stop{false};
    std::thread serverThread([&] {
        while (!stop.load()) {
            int fd = accept(listenFd, nullptr, nullptr);
            if (fd < 0) break;
            uint32_t netLen = 0;
            if (recv(fd, &netLen, sizeof(netLen), MSG_WAITALL) ==
                static_cast<ssize_t>(sizeof(netLen))) {
                const uint32_t len = ntohl(netLen);
                std::string wire(len, '\0');
                if (recv(fd, wire.data(), len, MSG_WAITALL) ==
                    static_cast<ssize_t>(len)) {
                    hazkey::RequestEnvelope req;
                    if (req.ParseFromString(wire) &&
                        req.payload_case() ==
                            hazkey::RequestEnvelope::kCommitComposition) {
                        ++commitRequests;
                        if (response != CommitResponse::Drop) {
                            hazkey::ResponseEnvelope resp;
                            if (response == CommitResponse::Reject) {
                                resp.set_status(hazkey::FAILED);
                            } else {
                                resp.set_status(hazkey::SUCCESS);
                                auto* result =
                                    resp.mutable_commit_composition_result();
                                result->set_is_full_commit(true);
                                result->set_committed_text("");
                            }
                            std::string out;
                            resp.SerializeToString(&out);
                            const uint32_t outLen =
                                htonl(static_cast<uint32_t>(out.size()));
                            send(fd, &outLen, sizeof(outLen), MSG_NOSIGNAL);
                            send(fd, out.data(), out.size(), MSG_NOSIGNAL);
                        }
                    }
                }
            }
            close(fd);  // Dropは応答を返さず切断して応答喪失を再現する
        }
    });

    {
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

        // 数字キー[2]でカーソルだけ候補Bへ移す (preedit_は候補Aのまま)
        const auto localIdx =
            fcitx::candidateDigitPageLocalIndex(fcitx::Key{FcitxKey_2});
        assert(localIdx.has_value() && *localIdx == 1);
        list.setCursorIndex(*localIdx);
        assert(preedit.commitText() == "候補Aのこり");

        HazkeyServerConnector connector;
        const auto dispatch =
            fcitx::executeCandidateCommit(&ic, connector, list, preedit);
        assert(dispatch.action ==
               fcitx::CandidateCommitAction::FallbackCommitted);
        assert(dispatch.committedText == "候補Bのこり");
        assert(ic.commits().size() == 1);
        assert(ic.commits()[0] == "候補Bのこり");
        assert(commitRequests.load() == 1);  // 確定RPCを再送しない
    }

    stop.store(true);
    shutdown(listenFd, SHUT_RDWR);
    close(listenFd);
    serverThread.join();
    HazkeyServerConnector::clearTestHooks();
    std::filesystem::remove_all(root);
}

/// 確定RPCの応答喪失・失敗・旧レイアウト応答の3通りで縮退確定が成立することを確認する
void testFallbackCommitOnTransportFailureOrLegacyResponse() {
    runFallbackCommitCase(CommitResponse::Drop);
    runFallbackCommitCase(CommitResponse::Reject);
    runFallbackCommitCase(CommitResponse::Legacy);
    std::cout << "[PASS] fallback commit on transport failure or legacy response\n";
}

}  // namespace

/**
 * @brief 候補ページ位置、カーソル状態、注記、選択操作の振る舞いを確認する
 * @return 常に零
 */
int main() {
    testFallbackCommitOnTransportFailureOrLegacyResponse();
    testPageLocalIndexInRange();
    testCandidateDigitPageLocalIndexMapsMainAndKeypadDigits();
    testUnmodifiedKeypadCharKeyRejectsRealModifiers();
    testFinalPageEmptySlotIsNoOp();
    testCandidateListPagingSelection();
    testTypoCorrectionComment();
    testLearningMetadataAccessors();
    testPointerSelectionMapsPageLocalIndex();
    return 0;
}
