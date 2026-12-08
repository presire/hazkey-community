/**
 * @file surrounding_text_snapshot.h
 * @brief 周辺テキストの送信スナップショットを組み立てる純関数を提供する
 *
 * 選択範囲の除去と確定文字のカーソル位置挿入と符号点単位のアンカー算出を両フロントエンドで共有して、送信内容のズレを防ぐ
 *
 * 位置の単位はUnicode符号点である
 * Fcitx 5とIBusの周辺テキストはこの単位でカーソルとアンカーを報告する
 *
 * 不正なUTF-8は周辺テキスト無しと同じ扱いにする
 * 文脈として使えない壊れた文字列をそのまま送らないためである
 *
 * @note Fcitx 5、IBus、GLibの型を使わない純粋関数のみを置く
 */

#ifndef HAZKEY_SURROUNDING_TEXT_SNAPSHOT_H
#define HAZKEY_SURROUNDING_TEXT_SNAPSHOT_H

#include <optional>
#include <string>

namespace hazkey::frontend {

/**
 * @brief サーバへ送る周辺テキストとアンカー位置の組
 */
struct SurroundingSnapshot {
    std::string text;  // 選択を除去し確定文字を挿入した周辺テキスト
    int anchor;        // カーソルまたは選択開始位置を表す符号点単位の位置
};

/**
 * @brief 周辺テキストとカーソルと選択範囲から送信用スナップショットを組み立てる
 *
 * cursorとanchorは符号点単位で[0, textの符号点数]へクランプする
 * lo = min(cursor, anchor)、hi = max(cursor, anchor)として、結果のtextはtextの[0, lo)とappendとtextの[hi, 末尾)を連結したものである
 * これにより、選択範囲[lo, hi)の文字は結果へ入らない
 * 結果のanchorは、loへappendの符号点数を加えた位置である
 *
 * カーソルが末尾で選択が無い場合は、今日の送信内容 (textへのappendの連結とanchorへのappend符号点数の加算) と一致する
 *
 * @param text 対象の周辺テキスト(符号点単位で解釈する)
 * @param cursor カーソル位置(符号点単位)
 * @param anchor 選択アンカー位置(符号点単位)
 * @param append カーソル位置へ挿入する確定文字列
 * @return 送信用スナップショット
 *
 * @note textまたはappendが不正なUTF-8なら空のスナップショット({"", 0})を返す
 * @note 空文字列は不正ではなく、空の周辺テキストとして扱う
 */
SurroundingSnapshot buildSurroundingSnapshot(const std::string& text, int cursor,
                                              int anchor,
                                              const std::string& append);

/**
 * @brief 組成中の周辺テキストを、組成開始時点の内容に固定する
 *
 * Kate等のテキストエディタでは、組成中のpreeditを文書へ実際に挿入して周辺テキストに含めて報告する
 * カーソルはpreeditの先頭にあるため、そのまま送ると右文脈へ直前のpreedit (読みのひらがな) が混入して、Zenzaiが右文脈に引きずられて変換しなくなる
 * 組成開始時にはpreeditが存在しないため、その時点の周辺テキストを組成が終わるまで使用し続ける
 *
 * 初回のresolve()でライブの周辺テキストを取り込んで固定して、以後のresolve()は固定済みの内容へappendを積み重ねる
 * 部分確定でappendした確定文字は、固定済みのカーソル位置へ挿入されて保持される
 *
 * 組成の終了時 (確定・取消) は、finish()を呼ぶ
 * 確定直後のアプリケーションの周辺テキストは確定を反映しておらず、Kateでは組成中のpreedit混入済みの値のままのことがある
 * そこで固定内容 (appendCommitted()で積んだ確定文字を含む) を次の組成へ持ち越し、終了時点のライブ値を併せて記録する
 *
 * 次の組成開始時のresolve()は、ライブ値が終了時点から変わっていなければ持ち越した内容を使用する
 * 変わっていても、確定より前に生成されて遅れて届いた値なら持ち越した内容を使用する
 *
 * 確定はカーソル位置へ挿入されるだけなので、カーソルより左が持ち越した内容の左側の真の先頭部分
 * (固定時のライブ値の左側以上の長さ) に留まる値は、まだ確定を反映していない
 * 持ち越した内容のカーソルより右が空でなければ、ライブ値のカーソルより右がそれと同じ文字列で終わることも条件にする
 * Qtのアプリケーションは現在の段落だけを送るため、別の行や字下げが同じ別の行の値を取り違えないようにする
 *
 * ただし、選択範囲がある値と、文字列全体が持ち越した内容と一致する値 (確定を反映した上でカーソルが動いた値) はライブ値を使用する
 * それ以外は新しいライブ値を使用する
 * 確定を反映した周辺テキストを受け取ったら、observeLive()で持ち越しを捨てる
 * フォーカス移動等で持ち越しを捨てる時は、release()を呼ぶ
 *
 * @note Fcitx 5、IBus、GLibの型を使用しない純粋なクラスである
 */
class CompositionSurroundingFreeze {
   public:
    /**
     * @brief 送信用スナップショットを求めて、組成が終わるまで固定する
     *
     * 固定済みならlive*引数は無視して固定済みの内容を使う
     * 未固定ならlive*引数から求めた結果を固定する
     * 固定内容は選択範囲を除去した後の文字列で、カーソルとアンカーは同じ位置になる
     *
     * @param liveText ライブの周辺テキスト (未固定の時のみ使用する)
     * @param liveCursor ライブのカーソル位置 (符号点単位)
     * @param liveAnchor ライブのアンカー位置 (符号点単位)
     * @param append カーソル位置へ挿入する確定文字列
     * @param undoBase 新しく固定するときの確定取消の基準 (無ければ取消基準を持たない)
     * @param liveArrived 新しく固定するときのライブの周辺テキストが届いていたか
     *
     * @note 取消基準はZenzaiへ送る固定内容とは別に持ち、固定済みのときもappendを積む
     * @note 取消基準のUTF-8が壊れているか、カーソルが範囲外なら取消基準を持たない
     * @note liveArrivedが偽のときは未着で固定したことを記録し、baseUnarrived()で確定時の補助基準の対象にできる
     *
     * @return 送信用スナップショット
     */
    SurroundingSnapshot resolve(
        const std::string& liveText, int liveCursor, int liveAnchor,
        const std::string& append,
        std::optional<SurroundingSnapshot> undoBase = std::nullopt,
        bool liveArrived = true);

    /**
     * @brief 確定した文字列を、固定済みまたは持ち越し中の内容のカーソル位置へ積む
     *
     * サーバへ送らずに確定する経路 ([Enter]等) で、次の組成の左文脈へ確定文字を残すために呼ぶ
     * 確定取消の基準を持っていれば、基準にも同じ確定文字を積む
     * 固定も持ち越しもしていなければ何もしない
     *
     * @param committed 確定した文字列
     */
    void appendCommitted(const std::string& committed);

    /**
     * @brief 組成の終了時に固定を解除して、固定内容を次の組成へ持ち越す
     *
     * 固定済みでライブの周辺テキストが利用可能なら、固定内容とこの時点のライブ値を記録して持ち越す
     * 持ち越し中なら、持ち越した内容 (その後にappendCommitted()で積んだ確定文字を含む) を保ち、記録するライブ値だけをこの時点の値へ更新する
     *
     * ライブの周辺テキストが利用できなければ、持ち越しも捨てる
     * 固定も持ち越しもしていなければ何もしない
     *
     * @param liveAvailable ライブの周辺テキストが利用可能か
     * @param liveText ライブの周辺テキスト
     * @param liveCursor ライブのカーソル位置(符号点単位)
     * @param liveAnchor ライブのアンカー位置(符号点単位)
     */
    void finish(bool liveAvailable, const std::string& liveText, int liveCursor,
                int liveAnchor);

    /**
     * @brief アプリケーションから届いた周辺テキストが確定を反映していれば、持ち越しを捨てる
     *
     * 反映済みの値は、持ち越した内容と文字列が同じで、カーソルとアンカーが持ち越した内容のカーソル位置にある値とする
     * 以後に別の行へ移った値を、遅れて届いた値と取り違えないために呼ぶ
     * finish()の直後にも呼び、その時点で反映済みなら持ち越さない
     * 持ち越し中でなければ何もしない
     *
     * @param liveText ライブの周辺テキスト
     * @param liveCursor ライブのカーソル位置 (符号点単位)
     * @param liveAnchor ライブのアンカー位置 (符号点単位)
     *
     * @note Kateが組成中のpreeditを含めて送る値は、カーソルがpreeditの先頭にあれば反映済みとみなさない
     * @note preeditが確定文字列と同じでカーソルが末尾にある値は反映済みとみなす
     * @note 内容は確定後と同じため、preeditを消しただけの中間状態の報告が後に届く場合を除き支障はない
     */
    void observeLive(const std::string& liveText, int liveCursor, int liveAnchor);

    /** @brief 固定と持ち越しを捨てる。次の組成開始時はライブの周辺テキストを使用する */
    void release();

    /** @brief 固定済みか */
    bool frozen() const { return state_ == State::Frozen; }

    /**
     * @brief 確定取消の基準 (組成開始時の文脈と部分確定) を返す
     *
     * 固定済みで取消基準を持つときだけ値を返す
     * 確定取消の窓を組み立てるときの確定前文脈として使う
     */
    std::optional<SurroundingSnapshot> undoBaseContext() const {
        return state_ == State::Frozen ? undoBase_ : std::nullopt;
    }

    /**
     * @brief 組成開始時にライブの周辺テキストが未着のまま固定したか
     *
     * 未着で固定した組成は取消基準を持たず、確定時の周辺テキストから補助基準を作る対象になる
     * 部分確定 (空でないappend)・appendCommitted()・finish()・release()・restoreContext()で記録を消す
     *
     * @return 固定済みで未着の記録がある場合はtrue
     */
    bool baseUnarrived() const {
        return state_ == State::Frozen && baseUnarrived_;
    }

    /**
     * @brief 確定取消の後に、確定前の文脈を固定状態へ復元する
     *
     * 取消後の入力が確定前と同じ左文脈で変換されるように、固定内容とカーソルを置き換えて取消基準を有効にする
     *
     * @param text 復元する周辺テキスト
     * @param cursor 復元するカーソル位置 (符号点単位)
     */
    void restoreContext(const std::string& text, int cursor);

   private:
    enum class State { Idle, Frozen, Carried };

    /** @brief 持ち越し中に届いたライブ値が、確定より前に生成された遅延値か */
    bool liveLagsBehindCarry(const std::string& liveText, int liveCursor,
                             int liveAnchor) const;

    /** @brief ライブ値が、固定内容または持ち越し内容の確定を反映した値か */
    bool reflectsCarry(const std::string& liveText, int liveCursor,
                       int liveAnchor) const;

    State state_ = State::Idle;
    std::string text_;             // 固定内容または持ち越し内容
    int cursor_ = 0;               // text_内のカーソル位置 (符号点単位)
    int baseCursor_ = 0;           // 固定内容をライブ値から取り込んだ時点のカーソル位置 (確定文字を含まない)
    std::string carriedLiveText_;  // 持ち越し開始時点のライブの周辺テキスト
    int carriedLiveCursor_ = 0;    // 持ち越し開始時点のライブのカーソル位置
    int carriedLiveAnchor_ = 0;    // 持ち越し開始時点のライブのアンカー位置
    std::optional<SurroundingSnapshot> undoBase_;  // 確定取消の基準 (Zenzaiへ送る固定内容とは別に持つ)
    bool baseUnarrived_ = false;  // ライブの周辺テキストが未着のまま固定したか
};

/**
 * @brief 組成開始時に周辺テキストが未着だった組成の、確定時の補助的な取消基準を求める
 *
 * fcitx5-qt等は入力欄へ接続した時点で周辺テキストを送らないため、組成開始時には基準を作れない
 * 確定時点の周辺テキストとクライアントpreeditから、確定前の文脈を推定する
 *
 * 次の順に決める
 * (1) ライブ値が無効でアプリケーションが周辺テキストに対応するなら、空の文脈 ("", 0)
 * (2) ライブ値が有効で選択が無く、カーソル周りの区間がpreeditの表示文字列と一致するなら、その区間を取り除いた文脈
 * (3) ライブ値が有効で選択が無ければ、ライブ値のまま
 * (4) それ以外は基準なし
 *
 * preeditの区間は [liveCursor - preeditCursorCp, liveCursor + (preeditLen - preeditCursorCp)) である
 * preeditTextが空なら(2)を飛ばして(3)へ進む
 *
 * @param liveAvailable 確定時のライブの周辺テキストが有効か
 * @param surroundingCapable アプリケーションが周辺テキストに対応するか
 * @param liveText 確定時のライブの周辺テキスト
 * @param liveCursor 確定時のカーソル位置 (符号点単位)
 * @param liveAnchor 確定時のアンカー位置 (符号点単位)
 * @param preeditText クライアントpreeditの表示文字列
 * @param preeditCursorCp preeditのカーソル位置 (符号点単位、負なら末尾)
 * @return 補助的な取消基準、推定できない場合はstd::nullopt
 *
 * @note ライブ値またはpreeditが不正なUTF-8なら基準なし
 * @note ライブ値のカーソルが範囲外なら基準なし
 * @note アプリケーションが周辺テキストに対応しなければ基準なし
 * @note preeditのカーソルが範囲外なら(2)を飛ばして(3)へ進む
 */
std::optional<SurroundingSnapshot> fallbackUndoBase(
    bool liveAvailable, bool surroundingCapable, const std::string& liveText,
    int liveCursor, int liveAnchor, const std::string& preeditText,
    int preeditCursorCp);

/**
 * @brief 直前の全確定に対応する期待周辺テキストと取消用メタデータ
 *
 * 取消可能な窓は同時に1件だけ保持する
 * 確定前のライブ値は、確定前通知と確定後通知を取り違えないための識別に使う
 * preCommitFrozenContextは呼び出し側が確定前の固定文脈を設定する復元用の領域である
 */
struct LastCommitWindow {
    std::string committedText;                             ///< 確定して取消対象になった文字列
    int deleteCodePoints = 0;                              ///< 取消時にアプリケーションから削除する符号点数
    std::string expectedPostCommitText;                    ///< 確定後にアプリケーションが報告すべき周辺テキスト
    int expectedPostCommitCursor = 0;                      ///< 確定後にアプリケーションが報告すべきカーソル位置
    SurroundingSnapshot preCommitFrozenContext;            ///< 確定前の固定文脈 (呼び出し側が設定する)
    std::string preCommitLiveText;                         ///< 確定直前のライブ周辺テキスト
    int preCommitLiveCursor = 0;                           ///< 確定直前のライブのカーソル位置
    int preCommitLiveAnchor = 0;                           ///< 確定直前のライブのアンカー位置
};

/**
 * @brief 確定前の周辺テキストと確定文字列から、確定後に期待される周辺テキスト窓を作る
 *
 * 空の確定・選択範囲あり・範囲外カーソル・不正UTF-8・rejectNonBmp時の非BMP符号点はstd::nulloptを返す
 *
 * @param preCommitText 確定前の周辺テキスト
 * @param preCommitCursor 確定前のカーソル位置 (符号点単位)
 * @param preCommitAnchor 確定前のアンカー位置 (符号点単位)
 * @param committedText 確定する文字列
 * @param rejectNonBmp 非BMP符号点を含む値を対象外にするか
 * @return 確定後の期待値を持つ窓、対象外ならstd::nullopt
 */
std::optional<LastCommitWindow> makeLastCommitWindow(
    const std::string& preCommitText, int preCommitCursor, int preCommitAnchor,
    const std::string& committedText, bool rejectNonBmp);

/**
 * @brief 確定前の基準文脈と確定直前ライブ値から周辺テキスト窓を作る
 *
 * 確定直前ライブ値は、確定後の通知が届く前の古い値を見分けるために窓へ記録する
 * 確定後の期待値が確定直前ライブ値と同じでも窓を作る (組成中のpreeditを周辺テキストに含めるアプリケーションのため)
 *
 * @param preCommitText 確定前の周辺テキスト
 * @param preCommitCursor 確定前のカーソル位置 (符号点単位)
 * @param preCommitAnchor 確定前のアンカー位置 (符号点単位)
 * @param committedText 確定する文字列
 * @param rejectNonBmp 非BMP符号点を含む値を対象外にするか
 * @param preCommitLiveText 確定直前のライブ周辺テキスト
 * @param preCommitLiveCursor 確定直前のライブのカーソル位置 (符号点単位)
 * @param preCommitLiveAnchor 確定直前のライブのアンカー位置 (符号点単位)
 * @return 確定後の期待値を持つ窓、対象外ならstd::nullopt
 */
std::optional<LastCommitWindow> makeLastCommitWindow(
    const std::string& preCommitText, int preCommitCursor, int preCommitAnchor,
    const std::string& committedText, bool rejectNonBmp,
    const std::string& preCommitLiveText, int preCommitLiveCursor,
    int preCommitLiveAnchor);

/**
 * @brief 現在のライブ周辺テキストが直前全確定の期待結果と完全一致するか検証する
 *
 * @param window 判定対象の確定窓
 * @param liveText 現在のライブ周辺テキスト
 * @param liveCursor 現在のカーソル位置 (符号点単位)
 * @param liveAnchor 現在のアンカー位置 (符号点単位)
 * @param rejectNonBmp 非BMP符号点を含む値を拒否するか
 * @return 表記とカーソルが期待結果に一致し、選択が無ければtrue
 */
bool matchesPostCommitSurrounding(const LastCommitWindow& window,
                                  const std::string& liveText, int liveCursor,
                                  int liveAnchor, bool rejectNonBmp);

/**
 * @brief 現在のライブ周辺テキストが確定前の値のまま (確定後通知が未着) か判定する
 *
 * @param window 判定対象の確定窓
 * @param liveText 現在のライブ周辺テキスト
 * @param liveCursor 現在のカーソル位置 (符号点単位)
 * @param liveAnchor 現在のアンカー位置 (符号点単位)
 * @return 確定前のライブ値と完全に一致すればtrue
 */
bool isStalePreCommitSurrounding(const LastCommitWindow& window,
                                 const std::string& liveText, int liveCursor,
                                 int liveAnchor);

}  // namespace hazkey::frontend

#endif  // HAZKEY_SURROUNDING_TEXT_SNAPSHOT_H
