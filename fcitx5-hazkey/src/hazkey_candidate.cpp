#include "hazkey_candidate.h"
#include <fcitx-utils/i18n.h>
#include <algorithm>
#include <cstdint>
#include <vector>
#include "commands.pb.h"
#include "hazkey_preedit.h"
#include "hazkey_server_connector.h"
#include "keypad_input.h"

namespace fcitx {

/// 候補の表示・選択処理

bool hasRealKeyModifiers(const Key& key) {
    // NumLock・CapsLock・キーリピート・XKBグループ等の状態ビットは数字や記号の意味を変えない
    // 拒否するビットはFcitx 5.0.4に存在するものに限る
    const KeyStates modifierStates{KeyState::Shift, KeyState::Ctrl,   KeyState::Alt,
                                   KeyState::Hyper, KeyState::Super,  KeyState::Mod5,
                                   KeyState::Super2, KeyState::Hyper2, KeyState::Meta};
    return static_cast<bool>(key.states() & modifierStates);
}

bool isUnmodifiedKeypadCharKey(const Key& key) {
    // Fcitx 5のkeysymはX11のkeysymと同じ値のため、共通の分類関数へそのまま渡す
    return !hasRealKeyModifiers(key) &&
           hazkey::frontend::isKeypadCharKeySym(static_cast<uint32_t>(key.sym()));
}

std::optional<int> candidateDigitPageLocalIndex(const Key& key) {
    // 実際の修飾キーだけを拒否する (Shift・AltGr付きの数字は呼び出し側で従来どおり扱う)
    if (hasRealKeyModifiers(key)) {
        return std::nullopt;
    }

    // Key::digit() はFcitx 5.0.20以降のAPIのため、keysymの範囲で判定する
    const KeySym sym = key.sym();
    int digit = -1;
    if (sym >= FcitxKey_0 && sym <= FcitxKey_9) {
        digit = static_cast<int>(sym - FcitxKey_0);
    } else if (sym >= FcitxKey_KP_0 && sym <= FcitxKey_KP_9) {
        digit = static_cast<int>(sym - FcitxKey_KP_0);
    } else {
        return std::nullopt;
    }
    return (digit + 9) % 10;
}

std::vector<std::string> HazkeyCandidateWord::getPreedit() const {
    if (hiragana_.empty()) return {candidate_};
    return {candidate_, hiragana_};
}

/**
 * @brief 確定RPCの失敗時フォールバック送出に使う確定文字列を返す
 * @return 候補の表記と残りの読みを連結した文字列
 */
std::string HazkeyCandidateWord::fallbackCommitText() const {
    return candidate_ + hiragana_;
}

/**
 * @brief 選択候補の確定RPCを実行し、失敗時は選択候補と残り読みを1回だけ送出する
 * @param ic 確定文字列を送出する入力コンテキスト
 * @param server 確定RPCを送るサーバ接続
 * @param candidateList 選択中の候補一覧
 * @param preedit 現在のpreedit (本処理では未使用)
 * @return 実行した確定処理の区分とアプリへ送出した確定文字列
 * @note 確定RPCの失敗時 (通信断・拒否・互換性のない応答) は確定RPCを再送しない
 */
CandidateCommitDispatchResult executeCandidateCommit(
    InputContext* ic, HazkeyServerConnector& server,
    const HazkeyCandidateList& candidateList,
    [[maybe_unused]] const HazkeyPreedit& preedit) {
    const auto& selected =
        candidateList.getCandidate(candidateList.cursorIndex());
    const std::string committed = selected.getPreedit()[0];
    const auto result = server.commitComposition(
        hazkey::commands::COMMIT_CANDIDATE, candidateList.globalCursorIndex(),
        committed);
    if (result && !result->is_full_commit()) {
        return {CandidateCommitAction::PartialCommitted, committed};
    }
    if (result) {
        return {CandidateCommitAction::FullCommitted, committed};
    }
    // 確定RPCが失敗した場合は再送せず、選択した候補の表記と残りの読みを1回だけ送出する
    // 数字キー選択直後はpreedit_が選択前の候補を保持しているため、選択候補から組み立てる
    const std::string fallback = selected.fallbackCommitText();
    ic->commitString(fallback);
    return {CandidateCommitAction::FallbackCommitted, fallback};
}

void notifySelectedCandidateCommit(HazkeyServerConnector& server,
                                   const HazkeyCandidateList* candidateList,
                                   const std::string& shownText,
                                   bool isSuggestList) {
    if (isSuggestList || candidateList == nullptr ||
        candidateList->cursorIndex() < 0) {
        return;
    }
    const auto& selected =
        candidateList->getCandidate(candidateList->cursorIndex());
    // [F6]～[F10]等で表示と選択中の候補が異なる場合は、確定する内容と一致しないため通知しない
    if (shownText != selected.fallbackCommitText()) {
        return;
    }
    // 部分確定で残った読みは、続くnewComposingTextで破棄する (文字列は呼び出し側が全体を送出する)
    server.commitComposition(hazkey::commands::COMMIT_CANDIDATE,
                             candidateList->globalCursorIndex(),
                             selected.getPreedit()[0]);
}

void HazkeyCandidateWord::select(InputContext* ic) const {
    FCITX_UNUSED(ic);
    selectCandidate_(index_);
}

/// 候補一覧のページ・カーソル処理

/// 候補項目を生成して、ページ移動後のカーソル位置を初期化する
HazkeyCandidateList::HazkeyCandidateList(
    const google::protobuf::RepeatedPtrField<
        ::hazkey::commands::CandidatesResult_Candidate>
        candidates,
    std::string_view pinnedText)
    : CommonCandidateList() {
    // 訂正候補の注記を、固定の表記を省いた表示用文字列で最も長い訂正候補の後ろに揃える
    int annotationAlignColumns = 0;
    for (const auto& candidate : candidates) {
        if (candidate.is_typo_correction()) {
            annotationAlignColumns = std::max(
                annotationAlignColumns,
                hazkey::frontend::displayColumns(
                    hazkey::frontend::candidateDisplayText(candidate.text(),
                                                           pinnedText)));
        }
    }

    // 候補項目が自身の位置を参照できるようにする
    int i = 0;
    for (const auto& candidate : candidates) {
        append(std::make_unique<HazkeyCandidateWord>(
            i, candidate,
            [this](int globalIndex) { selectCandidate(globalIndex); },
            annotationAlignColumns, pinnedText));
        i++;
    }

    // 候補UIは、マウスホイールやページボタンで next() / prev()を直接呼び出し、nextPage() / prevPage()を経由しない
    // ページ移動後もカーソルを表示中ページに置く
    //
    // DonotChangeではカーソルが前ページに残り、focused()がtrueのまま、cursorIndex()が-1となるため、次のキー処理でgetCandidate()が失敗する
    // ResetToFirstは、nextPage() / prevPage()と同様に新しいページの先頭へ移動する
    setCursorPositionAfterPaging(CursorPositionAfterPaging::ResetToFirst);
}
/// 候補一覧を縦方向に表示する
CandidateLayoutHint HazkeyCandidateList::layoutHint() const {
    return CandidateLayoutHint::Vertical;
}

/// 表示中のページの先頭候補にカーソルを合わせる (候補が無い場合は何もしない)
void HazkeyCandidateList::focus() {
    // 候補0件では基底クラスが例外を投げるため何もしない
    if (totalSize() == 0) {
        return;
    }
    // ページ0以外を表示中に全体位置0を指定するとcursorIndex()が-1になるため、表示中ページの先頭へ置く
    setGlobalCursorIndex(pageSize() * currentPage());
}

/// ページ内位置の候補を型付きで返す
const HazkeyCandidateWord& HazkeyCandidateList::getCandidate(
    int localIndex) const {
    return static_cast<const HazkeyCandidateWord&>(candidate(localIndex));
}

/// 指定されたページ内位置が実在候補の範囲か判定する
bool HazkeyCandidateList::pageLocalIndexInRange(int pageSize, int totalSize, int currentPage, int localIndex) {
    if (pageSize <= 0 || totalSize <= 0 || currentPage < 0 || localIndex < 0) {
        return false;
    }
    // 乗算前に末尾を越えるページを拒否する
    // 有効なカーソル位置からページ番号を求めるIBus側の処理と整合して、極端なページ番号によるpageSize * currentPageのオーバーフローも防ぐ
    if (currentPage > (totalSize - 1) / pageSize) {
        return false;
    }
    const int pageStart = pageSize * currentPage;
    const int pageCount = std::min(pageSize, totalSize - pageStart);
    return localIndex < pageCount;
}

/// 有効なページ内位置だけカーソルへ反映する
void HazkeyCandidateList::setCursorIndex(int localIndex) {
    // pageSize()や一覧全体の数ではなく、現在のページに実在する候補数で検証する
    // 最終ページの空きスロットは選択対象にしない
    // 基底クラスに不正な位置を渡して例外にせず、古い要求や範囲外の要求を無視する
    if (!pageLocalIndexInRange(pageSize(), totalSize(), currentPage(), localIndex)) {
        return;
    }

    int globalIndex = pageSize() * currentPage() + localIndex;
    setGlobalCursorIndex(globalIndex);
}

/// 候補位置を検証して選択通知を行う
bool HazkeyCandidateList::selectCandidate(int globalIndex) {
    const int localIndex = globalIndex - pageSize() * currentPage();
    if (!pageLocalIndexInRange(pageSize(), totalSize(), currentPage(), localIndex)) {
        return false;
    }

    setCursorIndex(localIndex);

    if (selectionHandler_) {
        selectionHandler_(globalIndex);
    }
    return true;
}

/// 選択通知関数を保持する
void HazkeyCandidateList::setSelectionHandler(
    SelectionHandler selectionHandler) {
    selectionHandler_ = std::move(selectionHandler);
}

/// ページ移動の通知関数を保持する
void HazkeyCandidateList::setPagingHandler(PagingHandler pagingHandler) {
    pagingHandler_ = std::move(pagingHandler);
}

/// 候補UIの操作で次ページへ進む
void HazkeyCandidateList::next() {
    const int previousPage = currentPage();
    CommonCandidateList::next();
    notifyPaging(previousPage);
}

/// 候補UIの操作で前ページへ戻る
void HazkeyCandidateList::prev() {
    const int previousPage = currentPage();
    CommonCandidateList::prev();
    notifyPaging(previousPage);
}

/// 未選択の一覧はページのみ送り、通知しない
void HazkeyCandidateList::notifyPaging(int previousPage) const {
    if (currentPage() != previousPage && focused() && pagingHandler_) {
        pagingHandler_();
    }
}

/// 次ページへ進み、先頭候補を選択する
void HazkeyCandidateList::nextPage() {
    CommonCandidateList::next();
    setCursorIndex(0);
}

/// 前ページへ戻り、先頭候補を選択する
void HazkeyCandidateList::prevPage() {
    CommonCandidateList::prev();
    setCursorIndex(0);
}

/// カーソルが一覧内にあるかを返す
bool HazkeyCandidateList::focused() const { return (globalCursorIndex() >= 0); }

}  // namespace fcitx
