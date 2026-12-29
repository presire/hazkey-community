#ifndef FCITX5_HAZKEY_HAZKEY_CANDIDATE_H_
#define FCITX5_HAZKEY_HAZKEY_CANDIDATE_H_

#include <fcitx/candidatelist.h>
#include <fcitx/inputcontext.h>
#include <fcitx/text.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/i18n.h>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "candidate_annotation.h"
#include "commands.pb.h"

class HazkeyServerConnector;

namespace fcitx {

class HazkeyCandidateList;
class HazkeyPreedit;
class HazkeyState;

/// 候補選択に使う数字キーを、候補表示順に並べた一覧
const KeyList defaultSelectionKeys = {
    Key{FcitxKey_1}, Key{FcitxKey_2}, Key{FcitxKey_3}, Key{FcitxKey_4},
    Key{FcitxKey_5}, Key{FcitxKey_6}, Key{FcitxKey_7}, Key{FcitxKey_8},
    Key{FcitxKey_9}, Key{FcitxKey_0},
};

/// 数字キーを現在ページ内の候補位置へ対応付ける (対象外のキーはnullopt)
std::optional<int> candidateDigitPageLocalIndex(const Key& key);

/**
 * @brief 実際の修飾キーが押されているかを返す
 * @param key 判定するキー (Key::normalize()は[KP_0]～[KP_9]の[Shift]を除くため、KeyEvent::rawKey()を渡す)
 * @return [Shift]・[Ctrl]・[Alt]・[Super]・[Hyper]・[Meta]・[AltGr] (Mod5) のいずれかが押されていればtrue
 * @note NumLock・CapsLock・キーリピート・XKBグループ等の状態ビットは修飾キーとして扱わない
 *       candidateDigitPageLocalIndex()と同じ判定を使う
 */
bool hasRealKeyModifiers(const Key& key);

/**
 * @brief 修飾キーなしで押されたテンキーの文字キー (0～9 . + - * / = ,) かを返す
 * @param key 判定するキー (KeyEvent::rawKey()を渡す)
 * @return テンキーの文字キーで、hasRealKeyModifiers()がfalseならtrue
 * @note [KP_Enter]やNumLockがOFFのときのナビゲーションキー ([KP_Home]等) は対象外
 *       修飾キー付きのテンキー ([Ctrl] + [KP_Add]等) はショートカットとしてアプリケーションへ渡すため対象外
 */
bool isUnmodifiedKeypadCharKey(const Key& key);

/// サーバ候補をFcitx 5の候補項目として保持する
class HazkeyCandidateWord : public CandidateWord {
   public:
    /// 候補データと選択時の通知先を保持する
    /// @param index 候補一覧内のグローバル位置
    /// @param data サーバから受け取った候補
    /// @param selectCandidate 選択位置を通知する関数
    /// @param annotationAlignColumns 注記の位置を揃える表記の表示桁数 (一覧内の訂正候補の表記の最大桁数)
    /// @param pinnedText 先頭に固定している表記 (一覧の行の表示から省く)
    HazkeyCandidateWord(const int index, const hazkey::commands::CandidatesResult_Candidate data, std::function<void(int)> selectCandidate,
                        int annotationAlignColumns = 0, std::string_view pinnedText = {})
        : CandidateWord(Text(hazkey::frontend::candidateDisplayText(data.text(), pinnedText))),
          index_(index),
          candidate_(std::move(data.text())),
          hiragana_(std::move(data.sub_hiragana())),
          hasLearningEntry_(data.has_learning_entry()),
          isTypoCorrection_(data.is_typo_correction()),
          selectCandidate_(std::move(selectCandidate)) {
        const std::string displayText =
            hazkey::frontend::candidateDisplayText(data.text(), pinnedText);
        setText(Text(displayText));
#ifdef HAZKEY_HAS_CANDIDATE_COMMENT
        // 誤字の訂正候補には注記を付ける (確定・preeditには表記だけを使う)
        // 表記との間隔は、一覧内の訂正候補で注記の位置が揃うように空白で埋めた後に全角空白2個で空け、翻訳文字列には含めない
        // 注記の色は入力メソッドから指定できず、Fcitx 5のテーマ (CandidateCommentColor) に従う
        // 注記「*[訂正]*」だけを斜体にする (ClassicUIは斜体を描画し、Kimpanel等は書式を捨てて文字列のみ表示する)
        if (isTypoCorrection_) {
            Text comment(hazkey::frontend::annotationGap(displayText, annotationAlignColumns));
            comment.append(_("*[訂正]*"), TextFormatFlag::Italic);
            setComment(std::move(comment));
        }
#endif
    }

    /// ポインティングデバイスで候補が選択された時に呼び出される
    void select(InputContext* ic) const override;

    /// 候補の表記と、存在する場合は対応するひらがなを返す
    std::vector<std::string> getPreedit() const;
    /**
     * @brief 確定RPCの失敗時のフォールバック送出に使う確定文字列を返す
     * @return 候補の表記と、存在すれば対応する残りの読みを連結した文字列
     * @note 確定RPCが失敗した場合 (通信断・拒否・互換性のない応答) に、選択した候補をそのまま1回だけ送出するために使用する
     */
    std::string fallbackCommitText() const;
    /// 学習データを持つ候補かを返す
    bool hasLearningEntry() const { return hasLearningEntry_; }
    /// 誤字の訂正候補かを返す
    bool isTypoCorrection() const { return isTypoCorrection_; }

    // int correspondingCount() const { return corresponding_count_; }

   private:
    const int index_;                                           ///< 候補一覧内のグローバル位置
    const std::string candidate_;                               ///< 候補の表記
    const std::string hiragana_;                                ///< 候補に対応するひらがな
    const bool hasLearningEntry_;                               ///< 学習データの有無
    const bool isTypoCorrection_;                               ///< 誤字の訂正候補か
    const std::function<void(int)> selectCandidate_;            ///< 選択位置の通知先
    // const int corresponding_count_;
    // const std::vector<std::string> parts_;
    // const std::vector<int> part_lens_;
};

/// 候補ページ、カーソル、選択通知を管理するFcitx 5候補一覧
class HazkeyCandidateList : public CommonCandidateList {
   public:
    using SelectionHandler = std::function<void(int)>;
    using PagingHandler = std::function<void()>;

    /// サーバ候補から一覧を構築する
    /// @param candidates サーバから受け取った候補
    /// @param pinnedText 先頭に固定している表記 (一覧の行の表示から省く)
    HazkeyCandidateList(google::protobuf::RepeatedPtrField<
                        hazkey::commands::CandidatesResult_Candidate>
                            candidates,
                        std::string_view pinnedText = {});

    /// 候補UIのレイアウト方向を返す
    CandidateLayoutHint layoutHint() const override;

    /// ページ内位置にある候補を返す
    const HazkeyCandidateWord& getCandidate(int localIndex) const;

    /// 現在ページの有効な位置にカーソルを設定する
    void setCursorIndex(int localIndex);

    /// ページ内位置が実在する候補を指すかを返す
    /// @param pageSize 1ページの候補数
    /// @param totalSize 一覧全体の候補数
    /// @param currentPage 0始まりのページ番号
    /// @param localIndex ページ内の0始まり位置
    /// @return 指定位置が現在ページ内にあればtrue
    static bool pageLocalIndexInRange(int pageSize, int totalSize,
                                      int currentPage, int localIndex);

    /// グローバル位置の候補を選択して、通知先があれば通知する
    bool selectCandidate(int globalIndex);
    /// 候補選択時の通知先を設定する
    void setSelectionHandler(SelectionHandler selectionHandler);
    /// 候補UIのページ移動 (next() / prev()) で選択中の候補が変わった時の通知先を設定する
    void setPagingHandler(PagingHandler pagingHandler);

    /// 候補UIから次ページ・前ページへ移動する (候補を選択中でページが変わった場合は通知する)
    void next() override;
    void prev() override;

    /// 次ページへ移動して、先頭候補にカーソルを置く (通知はしないため、表示は呼び出し元が更新する)
    void nextPage();
    /// 前ページへ移動して、先頭候補にカーソルを置く (通知はしないため、表示は呼び出し元が更新する)
    void prevPage();

    /// 表示中のページの先頭候補にカーソルを置く (候補が無い場合は何もしない)
    void focus();

    /// 一覧にカーソルがあるかを返す
    bool focused() const;

   private:
    /// 候補を選択中で、表示ページがpreviousPageから変わった場合に通知する
    void notifyPaging(int previousPage) const;

    SelectionHandler selectionHandler_; ///< 候補選択時の通知先
    PagingHandler pagingHandler_;       ///< 候補UIのページ移動時の通知先
};

/**
 * @brief 候補確定RPCと失敗時フォールバックの処理結果区分
 */
enum class CandidateCommitAction {
    PartialCommitted,   ///< 部分確定が受理された
    FullCommitted,      ///< 全確定が受理された
    FallbackCommitted,  ///< 確定RPCが失敗したため選択候補と残り読みを1回送出した
};

/**
 * @brief 候補確定のディスパッチ結果
 *
 * actionで呼び出し側の後処理を選び、committedTextはアプリケーションへ送出した確定文字列を表す
 */
struct CandidateCommitDispatchResult {
    CandidateCommitAction action = CandidateCommitAction::FallbackCommitted;  ///< 実行した確定処理の区分
    std::string committedText;  ///< アプリケーションへ送出した確定文字列
};

/**
 * @brief 選択候補の確定RPCを実行し、失敗時は選択候補と残り読みを1回だけ送出する
 * @param ic 確定文字列を送出する入力コンテキスト
 * @param server 確定RPCを送るサーバ接続
 * @param candidateList 選択中の候補一覧
 * @param preedit 現在のpreedit (本処理では未使用)
 * @return 実行した確定処理の区分とアプリケーションへ送出した確定文字列
 * @note 確定RPCの失敗時 (通信断・拒否・互換性のない応答) は確定RPCを再送しない
 */
CandidateCommitDispatchResult executeCandidateCommit(
    InputContext* ic, HazkeyServerConnector& server,
    const HazkeyCandidateList& candidateList, const HazkeyPreedit& preedit);

/**
 * @brief 候補を選んだまま入力を続ける時に、選択中の候補の確定をサーバへ1回通知する
 * @param server 確定RPCを送るサーバ接続
 * @param candidateList 表示中の候補一覧 (nullptrも可)
 * @param shownText アプリケーションへ確定する表示中の文字列
 * @param isSuggestList candidateListが予測候補の一覧ならtrue
 * @note アプリケーションへの送出は行わない (呼び出し側が表示中の文字列全体を送出する)
 *       予測候補の一覧、候補が未選択、表示が「候補の表記 + 残りの読み」と異なる場合は通知しない
 *       確定RPCが失敗しても再送しない
 */
void notifySelectedCandidateCommit(HazkeyServerConnector& server,
                                   const HazkeyCandidateList* candidateList,
                                   const std::string& shownText,
                                   bool isSuggestList);

}  // namespace fcitx

#endif  // FCITX5_HAZKEY_HAZKEY_CANDIDATE_H_
