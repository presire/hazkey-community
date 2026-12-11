/**
 * @file surrounding_text_snapshot.h
 * @brief サーバへ送る周辺テキストと、確定取消の照合に使う周辺テキストを扱う純関数群
 *
 * 選択範囲の除去・確定文字の挿入・アンカー位置の計算をFcitx 5とIBusで共有し、両者の送信内容を揃える
 * 位置は全てUnicode符号点単位で数える (Fcitx 5とIBusの周辺テキストと同じ単位)
 * 不正なUTF-8は、壊れた文脈を送らないように周辺テキスト無しとして扱う
 *
 * @note Fcitx 5、IBus、GLibの型は使用しない
 */

#ifndef HAZKEY_SURROUNDING_TEXT_SNAPSHOT_H
#define HAZKEY_SURROUNDING_TEXT_SNAPSHOT_H

#include <optional>
#include <string>

namespace hazkey::frontend {

/**
 * @brief サーバへ送る周辺テキストとカーソル位置の組
 */
struct SurroundingSnapshot {
    std::string text;  // 選択範囲を除き、確定文字を挿入した周辺テキスト
    int anchor;        // text内のカーソル位置 (符号点単位)
};

/**
 * @brief 周辺テキストの選択範囲を確定文字で置き換えたスナップショットを作る
 *
 * cursorとanchorは[0, textの符号点数]に収める
 * 小さい方をlo、大きい方をhiとし、textの[lo, hi)をappendで置き換えた文字列を返す
 * 返すカーソル位置は、loにappendの符号点数を足した位置になる
 * 選択が無ければ、カーソル位置へappendを挿入するのみになる
 *
 * @param text 周辺テキスト
 * @param cursor カーソル位置 (符号点単位)
 * @param anchor 選択範囲のアンカー位置 (符号点単位)
 * @param append カーソル位置へ挿入する確定文字列
 * @return 送信用のスナップショット
 *
 * @note textまたはappendが不正なUTF-8なら空のスナップショット ({"", 0}) を返す
 * @note 空文字列は不正ではなく、空の周辺テキストとして扱う
 */
SurroundingSnapshot buildSurroundingSnapshot(const std::string& text, int cursor,
                                              int anchor,
                                              const std::string& append);

/**
 * @brief 組成中にサーバへ送る周辺テキストを、組成開始時点の内容に固定する
 *
 * Kate等は、入力中の文字列 (preedit) を文書へ挿入した状態の周辺テキストを報告する
 * これをそのまま送ると、読みのひらがなが右文脈に混ざり、Zenzaiが変換しなくなる
 * そこで組成開始時点の周辺テキストを組成の終わりまで使い、部分確定した文字はそのカーソル位置へ追加する
 *
 * 確定の直後は、アプリケーションがまだ確定前の古い周辺テキストを報告することがある
 * そのため、組成の終了時 (finish()) に固定内容を次の組成へ持ち越す
 * 次の組成開始時 (resolve()) は、届いた値が次のどちらかなら持ち越した内容を使う
 * - 持ち越した時点から変わっていない
 * - 確定文字の一部または全部がまだ入っていない古い値である
 *   (カーソルの左が持ち越した内容の先頭部分と一致し、カーソルの右が持ち越した内容の右側で終わる)
 * カーソルの右も確かめるのは、段落単位で報告するQtアプリケーションで、字下げが同じ別の行と取り違えないためである
 * それ以外の値 (選択範囲がある値や、確定後にカーソルだけ動いた値など) は、届いた値をそのまま使う
 *
 * 持ち越した内容は、確定を反映した値が届いた時 (observeLive()) か、release()を呼んだ時に捨てる
 *
 * 確定取消の基準 (確定前の文脈) は、Zenzaiへ送る固定内容とは別に保持する
 */
class CompositionSurroundingFreeze {
   public:
    /**
     * @brief 送信用スナップショットを返し、未固定なら固定する
     *
     * 固定済みまたは持ち越した内容を使える場合は、live*引数を使わずに保存済みの内容へappendを積む
     * それ以外はライブ値から作った内容で固定する
     * 固定内容は選択範囲を除いた文字列で、カーソルとアンカーは同じ位置になる
     *
     * @param liveText ライブの周辺テキスト
     * @param liveCursor ライブのカーソル位置 (符号点単位)
     * @param liveAnchor ライブのアンカー位置 (符号点単位)
     * @param append カーソル位置へ挿入する確定文字列
     * @param undoBase 新しく固定するときの確定取消の基準 (無ければ取消基準を持たない)
     * @param liveArrived 新しく固定するときにライブの周辺テキストが届いていたか
     * @return 送信用スナップショット
     *
     * @note 取消基準にも同じappendを積む
     * @note undoBaseが不正なUTF-8か、カーソルが範囲外なら取消基準を持たない
     * @note liveArrivedが偽なら未着として記録し、baseUnarrived()で確定時に補助基準を作る対象にする
     */
    SurroundingSnapshot resolve(
        const std::string& liveText, int liveCursor, int liveAnchor,
        const std::string& append,
        std::optional<SurroundingSnapshot> undoBase = std::nullopt,
        bool liveArrived = true);

    /**
     * @brief サーバを経由せずに確定した文字列を、固定内容または持ち越し内容へ積む
     *
     * [Enter]等の確定で、確定文字を次の組成の左文脈へ残すために呼ぶ
     * 取消基準を持っていれば、基準にも積む
     * 固定も持ち越しもしていなければ何もしない
     *
     * @param committed 確定した文字列
     */
    void appendCommitted(const std::string& committed);

    /**
     * @brief 組成の終了時 (確定・取消) に固定を解き、内容を次の組成へ持ち越す
     *
     * この時点のライブ値を記録し、次の組成開始時に届いた値が古いままかの判定に使う
     * 持ち越し中に呼ばれた場合は、持ち越した内容を保ったまま記録するライブ値だけを更新する
     * ライブの周辺テキストが使えなければ、持ち越さずに捨てる
     * 固定も持ち越しもしていなければ何もしない
     *
     * @param liveAvailable ライブの周辺テキストが使えるか
     * @param liveText ライブの周辺テキスト
     * @param liveCursor ライブのカーソル位置 (符号点単位)
     * @param liveAnchor ライブのアンカー位置 (符号点単位)
     */
    void finish(bool liveAvailable, const std::string& liveText, int liveCursor,
                int liveAnchor);

    /**
     * @brief 確定を反映した周辺テキストが届いたら、持ち越した内容を捨てる
     *
     * 届いた値の文字列が持ち越した内容と同じで、カーソルとアンカーが持ち越した内容のカーソル位置にあれば、確定を反映済みとみなす
     * 反映を確認した後に別の行へ移った値を、確定前の古い値と取り違えないために呼ぶ
     * finish()の直後にも呼び、その時点で反映済みなら持ち越さない
     * 持ち越し中でなければ何もしない
     *
     * @param liveText ライブの周辺テキスト
     * @param liveCursor ライブのカーソル位置 (符号点単位)
     * @param liveAnchor ライブのアンカー位置 (符号点単位)
     *
     * @note Kateが報告するpreedit入りの値は、カーソルがpreeditの先頭にあるため反映済みとみなさない
     * @note preeditが確定文字列と同じで、カーソルがその末尾にある値は反映済みとみなすが、文字列は確定後と同じため問題ない
     */
    void observeLive(const std::string& liveText, int liveCursor, int liveAnchor);

    /** @brief 固定と持ち越しを捨て、次の組成ではライブの周辺テキストを使う */
    void release();

    /** @brief 固定中か */
    bool frozen() const { return state_ == State::Frozen; }

    /**
     * @brief 確定取消の基準 (組成開始時の文脈に部分確定を積んだもの) を返す
     *
     * 確定取消の窓を作るときの確定前の文脈に使う
     *
     * @return 固定中で取消基準を持つ場合だけ値を返す
     */
    std::optional<SurroundingSnapshot> undoBaseContext() const {
        return state_ == State::Frozen ? undoBase_ : std::nullopt;
    }

    /**
     * @brief 組成開始時にライブの周辺テキストが未着のまま固定したか
     *
     * 未着で固定した組成は取消基準を持たないため、確定時の周辺テキストから補助基準を作る
     * 部分確定しても記録は残す (補助基準はfallbackBaseCoversPartialCommits()で確かめてから使う)
     * finish()・release()・restoreContext()で記録を消す
     *
     * @return 固定中で未着の記録がある場合はtrue
     */
    bool baseUnarrived() const {
        return state_ == State::Frozen && baseUnarrived_;
    }

    /**
     * @brief 未着で固定した組成の補助基準が、部分確定を反映しているか
     *
     * 部分確定の報告が全確定までに届かないと、補助基準は部分確定より前の値になる
     * その基準で取り消すと部分確定した文字まで消し得るため、カーソルの左が部分確定の文字列で終わるかを確かめる
     *
     * @param base 全確定時の周辺テキストから作った補助基準
     * @return 部分確定が無いか、カーソルの左が部分確定の文字列で終わる場合はtrue
     */
    bool fallbackBaseCoversPartialCommits(const SurroundingSnapshot& base) const;

    /**
     * @brief 確定取消の後に、確定前の文脈で固定し直す
     *
     * 取消後の入力を確定前と同じ左文脈で変換するため、固定内容とカーソルを置き換え、取消基準にも同じ値を設定する
     *
     * @param text 復元する周辺テキスト
     * @param cursor 復元するカーソル位置 (符号点単位)
     */
    void restoreContext(const std::string& text, int cursor);

   private:
    /**
     * @brief 固定の状態
     */
    enum class State {
        Idle,     // 固定も持ち越しもしていない
        Frozen,   // 組成中で固定している
        Carried,  // 組成が終わり、次の組成へ持ち越している
    };

    /** @brief 持ち越し中に届いたライブ値が、確定より前の遅れて届いた値か */
    bool liveLagsBehindCarry(const std::string& liveText, int liveCursor,
                             int liveAnchor) const;

    /** @brief ライブ値が、持ち越した内容の確定を反映した値か */
    bool reflectsCarry(const std::string& liveText, int liveCursor,
                       int liveAnchor) const;

    State state_ = State::Idle;  // 固定の状態

    std::string text_;    // 固定内容または持ち越し内容
    int cursor_ = 0;      // text_内のカーソル位置 (符号点単位)
    int baseCursor_ = 0;  // ライブ値から固定した時点のカーソル位置 (確定文字を含まない)

    std::string carriedLiveText_;  // 持ち越し開始時点のライブの周辺テキスト
    int carriedLiveCursor_ = 0;    // 持ち越し開始時点のライブのカーソル位置
    int carriedLiveAnchor_ = 0;    // 持ち越し開始時点のライブのアンカー位置

    std::optional<SurroundingSnapshot> undoBase_;  // 確定取消の基準 (Zenzaiへ送る固定内容とは別)
    bool baseUnarrived_ = false;                   // ライブの周辺テキストが未着のまま固定したか
    std::string unarrivedCommitted_;               // 未着で固定した後に部分確定した文字列
};

/**
 * @brief 組成開始時に周辺テキストが未着だった組成の、補助的な取消基準を作る
 *
 * fcitx5-qt等は入力欄へ接続した時点で周辺テキストを送らないため、組成開始時に基準を作れない
 * 代わりに、確定時の周辺テキストとクライアントpreeditから確定前の文脈を推定する
 *
 * 次の順に決める
 * (1) アプリケーションが周辺テキストに対応しなければ、基準なし
 * (2) ライブ値が無効なら、空の文脈 ("", 0)
 * (3) カーソル周りの区間がpreeditと一致すれば、その区間を除いた文脈
 * (4) 一致しなければ、ライブ値そのまま
 *
 * preeditの区間は[liveCursor - preeditCursorCp, liveCursor + (preeditの符号点数 - preeditCursorCp))とする
 * preeditTextが空か、preeditのカーソルが範囲外なら(3)を飛ばす
 *
 * @param liveAvailable 確定時のライブの周辺テキストが有効か
 * @param surroundingCapable アプリケーションが周辺テキストに対応するか
 * @param liveText 確定時のライブの周辺テキスト
 * @param liveCursor 確定時のカーソル位置 (符号点単位)
 * @param liveAnchor 確定時のアンカー位置 (符号点単位)
 * @param preeditText クライアントpreeditの表示文字列
 * @param preeditCursorCp preedit内のカーソル位置 (符号点単位、負なら末尾)
 * @return 補助的な取消基準、推定できない場合はstd::nullopt
 *
 * @note ライブ値に選択範囲があるか、カーソルが範囲外か、ライブ値またはpreeditが不正なUTF-8なら基準なし
 */
std::optional<SurroundingSnapshot> fallbackUndoBase(
    bool liveAvailable, bool surroundingCapable, const std::string& liveText,
    int liveCursor, int liveAnchor, const std::string& preeditText,
    int preeditCursorCp);

/**
 * @brief 直前の全確定を取り消すための情報 (確定取消の窓)
 *
 * 保持するのは直前の1件だけ
 * 確定後の期待値と現在の周辺テキストを照合し、一致したときだけ取り消す
 * 確定直前のライブ値は、確定後の報告がまだ届いていない古い値を見分けるために使う
 */
struct LastCommitWindow {
    std::string committedText;                   ///< 取消対象の確定文字列
    int deleteCodePoints = 0;                    ///< 取消時にアプリケーションから削除する符号点数
    std::string expectedPostCommitText;          ///< 確定後に期待する周辺テキスト
    int expectedPostCommitCursor = 0;            ///< 確定後に期待するカーソル位置
    SurroundingSnapshot preCommitFrozenContext;  ///< 取消後に固定し直す確定前の文脈 (呼び出し側が設定する)
    std::string preCommitLiveText;               ///< 確定直前のライブの周辺テキスト
    int preCommitLiveCursor = 0;                 ///< 確定直前のライブのカーソル位置
    int preCommitLiveAnchor = 0;                 ///< 確定直前のライブのアンカー位置
};

/**
 * @brief 確定前の周辺テキストと確定文字列から、確定取消の窓を作る
 *
 * 確定直前のライブ値には、確定前の周辺テキストをそのまま記録する
 *
 * @param preCommitText 確定前の周辺テキスト
 * @param preCommitCursor 確定前のカーソル位置 (符号点単位)
 * @param preCommitAnchor 確定前のアンカー位置 (符号点単位)
 * @param committedText 確定する文字列
 * @param rejectNonBmp 非BMPの文字を含む値を対象外にするか
 * @return 確定取消の窓、対象外ならstd::nullopt
 *
 * @note 空の確定・選択範囲あり・範囲外のカーソル・不正なUTF-8・rejectNonBmpが真で非BMPの文字を含む場合は対象外
 */
std::optional<LastCommitWindow> makeLastCommitWindow(
    const std::string& preCommitText, int preCommitCursor, int preCommitAnchor,
    const std::string& committedText, bool rejectNonBmp);

/**
 * @brief 確定前の基準文脈と確定直前のライブ値から、確定取消の窓を作る
 *
 * 基準文脈から確定後の期待値を作り、確定直前のライブ値は古い報告の判定用に記録する
 * 確定後の期待値が確定直前のライブ値と同じでも窓を作る (preeditを周辺テキストに含めるアプリケーションでは同じになり得る)
 *
 * @param preCommitText 確定前の周辺テキスト
 * @param preCommitCursor 確定前のカーソル位置 (符号点単位)
 * @param preCommitAnchor 確定前のアンカー位置 (符号点単位)
 * @param committedText 確定する文字列
 * @param rejectNonBmp 非BMPの文字を含む値を対象外にするか
 * @param preCommitLiveText 確定直前のライブの周辺テキスト
 * @param preCommitLiveCursor 確定直前のライブのカーソル位置 (符号点単位)
 * @param preCommitLiveAnchor 確定直前のライブのアンカー位置 (符号点単位)
 * @return 確定取消の窓、対象外ならstd::nullopt
 */
std::optional<LastCommitWindow> makeLastCommitWindow(
    const std::string& preCommitText, int preCommitCursor, int preCommitAnchor,
    const std::string& committedText, bool rejectNonBmp,
    const std::string& preCommitLiveText, int preCommitLiveCursor,
    int preCommitLiveAnchor);

/**
 * @brief 現在の周辺テキストが、確定後の期待値と完全に一致するか
 *
 * @param window 確定取消の窓
 * @param liveText 現在のライブの周辺テキスト
 * @param liveCursor 現在のカーソル位置 (符号点単位)
 * @param liveAnchor 現在のアンカー位置 (符号点単位)
 * @param rejectNonBmp 非BMPの文字を含む値を不一致とするか
 * @return 文字列とカーソルが期待値と一致し、選択範囲が無ければtrue
 */
bool matchesPostCommitSurrounding(const LastCommitWindow& window,
                                  const std::string& liveText, int liveCursor,
                                  int liveAnchor, bool rejectNonBmp);

/**
 * @brief 現在の周辺テキストが確定直前の値のまま (確定後の報告が未着) か
 *
 * @param window 確定取消の窓
 * @param liveText 現在のライブの周辺テキスト
 * @param liveCursor 現在のカーソル位置 (符号点単位)
 * @param liveAnchor 現在のアンカー位置 (符号点単位)
 * @return 確定直前のライブ値と完全に一致すればtrue
 */
bool isStalePreCommitSurrounding(const LastCommitWindow& window,
                                 const std::string& liveText, int liveCursor,
                                 int liveAnchor);

}  // namespace hazkey::frontend

#endif  // HAZKEY_SURROUNDING_TEXT_SNAPSHOT_H
