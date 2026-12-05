/**
 * @file surrounding_text_snapshot_test.cpp
 * @brief 周辺テキストのスナップショット生成規則を単体検証する
 *
 * 選択範囲の除去とカーソル位置への追記文字挿入と符号点単位のアンカー算出を検証する
 * 両フロントエンドが同じ送信内容を組み立てるための純粋関数の検査である
 */

// 共通の周辺テキストスナップショット生成規則を検証する
//
// 位置の単位は符号点であり、カーソルとアンカーの大小関係から選択範囲を除去して、追記文字をカーソル位置へ挿入し、アンカーを追記文字の符号点数だけ進める
//
// 不正なUTF-8や空文字列は周辺テキスト無しと同じ扱いになることを確認する
// hazkey-community-server、ソケット、フロントエンドのツールキットは使用しない
//
// hazkey-frontend-commonへ登録するため、IBus単独ビルドでも実行される

#include "surrounding_text_snapshot.h"
#include <iostream>
#include <string>

namespace {

using hazkey::frontend::buildSurroundingSnapshot;
using hazkey::frontend::CompositionSurroundingFreeze;
using hazkey::frontend::LastCommitWindow;
using hazkey::frontend::makeLastCommitWindow;
using hazkey::frontend::matchesPostCommitSurrounding;
using hazkey::frontend::SurroundingSnapshot;

int checks = 0;    ///< 検証した条件の総数
int failures = 0;  ///< 失敗した条件の総数

/**
 * @brief 生成結果が期待する文字列とアンカーに一致することを検証する
 *
 * 不一致の場合は、検証名と実際値と期待値を出力して失敗数を数える
 */
void expect(const std::string& label, const SurroundingSnapshot& got,
            const std::string& wantText, int wantAnchor) {
    ++checks;
    if (got.text != wantText || got.anchor != wantAnchor) {
        ++failures;
        std::cerr << "FAIL [" << label << "] got {text=\"" << got.text
                  << "\", anchor=" << got.anchor << "} want {text=\"" << wantText
                  << "\", anchor=" << wantAnchor << "}\n";
    }
}

/**
 * @brief 検証一件を実行し、その間に失敗が無ければ合格を報告する
 *
 * 検証名と条件の対応を出力へ残して、失敗時は不合格として報告する
 */
void runCase(const char* name, void (*body)()) {
    const int before = failures;
    body();
    if (failures == before) {
        std::cout << "[PASS] " << name << "\n";
    } else {
        std::cerr << "[FAIL] " << name << "\n";
    }
}

/**
 * @brief (a) 末尾カーソルかつ選択なしかつ追記なしでは、入力と同一であることを検証する
 *
 * 追記が空でカーソルとアンカーが末尾を指す時、生成結果が入力の全文とアンカーをそのまま返すことを確認する
 */
void testTailCursorNoSelectionNoAppend() {
    const auto kana = buildSurroundingSnapshot("あいうえお", 5, 5, "");
    expect("(a) kana tail identical", kana, "あいうえお", 5);

    const auto ascii = buildSurroundingSnapshot("abc", 3, 3, "");
    expect("(a) ascii tail identical", ascii, "abc", 3);
}

/**
 * @brief (b) 末尾カーソルへ追記すると末尾へ連結され、アンカーが1進むことを検証する
 *
 * 送信内容 (textとappendの連結、anchorとappend符号点数の加算) と一致することを確認する
 */
void testTailCursorAppend() {
    const auto ascii = buildSurroundingSnapshot("abc", 3, 3, "X");
    expect("(b) ascii append at tail", ascii, "abcX", 4);

    const auto kana = buildSurroundingSnapshot("あい", 2, 2, "X");
    expect("(b) kana append at tail", kana, "あいX", 3);
}

/**
 * @brief (c) 文中カーソルへ追記するとその位置へ挿入されることを検証する
 *
 * 選択の無いカーソル位置(左3符号点、右2符号点)へ追記文字が入り、アンカーが追記後の位置になることを確認する
 */
void testMidCursorAppend() {
    const auto got = buildSurroundingSnapshot("あいうえお", 3, 3, "X");
    expect("(c) mid cursor insert", got, "あいうXえお", 4);
}

/**
 * @brief (d) 選択範囲が除去されカーソルとアンカーの大小によらず同じ結果になることを検証する
 *
 * 選択[1,3)の文字が結果に残らず、アンカーが選択開始位置と追記符号点数の和になることを確認する
 */
void testSelectionRemoved() {
    const auto cursorBeforeAnchor = buildSurroundingSnapshot("あいうえお", 1, 3, "X");
    expect("(d) cursor < anchor", cursorBeforeAnchor, "あXえお", 2);

    const auto cursorAfterAnchor = buildSurroundingSnapshot("あいうえお", 3, 1, "X");
    expect("(d) cursor > anchor", cursorAfterAnchor, "あXえお", 2);

    const auto asciiSelection = buildSurroundingSnapshot("abcdef", 1, 3, "");
    expect("(d) ascii selection no append", asciiSelection, "adef", 1);
}

/**
 * @brief (e) 結合絵文字の内部を分割しないことを検証する
 *
 * ZWJで結合した家族絵文字 (5符号点) の直後をカーソルとする時、左に絵文字全体が残り右に後続が残ることを確認する
 */
void testZwjEmojiSplit() {
    // 👨 ZWJ 👩 ZWJ 👧 はUTF-8で5符号点
    const std::string family =
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7";
    const auto got = buildSurroundingSnapshot(family + "abc", 5, 5, "");
    expect("(e) zwj family stays whole", got, family + "abc", 5);

    const auto appended = buildSurroundingSnapshot(family + "abc", 5, 5, "X");
    expect("(e) append after zwj family", appended, family + "Xabc", 6);
}

/**
 * @brief (f) 範囲外のカーソルとアンカーがクランプされることを検証する
 *
 * 負数と符号点数超過の両方をクランプして、選択範囲が全文除去や末尾挿入として扱われることを確認する
 */
void testClampOutOfRange() {
    const auto negative = buildSurroundingSnapshot("abc", -5, 100, "X");
    expect("(f) negative cursor, overflow anchor", negative, "X", 1);

    const auto overflow = buildSurroundingSnapshot("abc", 100, 100, "");
    expect("(f) overflow both", overflow, "abc", 3);

    const auto mixed = buildSurroundingSnapshot("あいう", -1, 1, "X");
    expect("(f) negative anchor", mixed, "Xいう", 1);
}

/**
 * @brief (g) 空文字列と不正UTF-8が空スナップショットを返すことを検証する
 *
 * 空入力と不正バイトを含む入力の双方で、周辺テキスト無しと同じ結果になることを確認する
 */
void testEmptyAndInvalidUtf8() {
    const auto empty = buildSurroundingSnapshot("", 0, 0, "");
    expect("(g) empty text", empty, "", 0);

    const auto invalidText = buildSurroundingSnapshot("\xff", 0, 0, "X");
    expect("(g) invalid text byte", invalidText, "", 0);

    const auto invalidAppend = buildSurroundingSnapshot("abc", 1, 1, "\xff");
    expect("(g) invalid append byte", invalidAppend, "", 0);
}

/**
 * @brief (h) マルチバイトの追記でアンカーが符号点数だけ進むことを検証する
 *
 * 3バイト1符号点のかなを追記した時、バイト数ではなく符号点数でアンカーが進むことを確認する
 */
void testMultibyteAppendAnchor() {
    const auto got = buildSurroundingSnapshot("ab", 2, 2, "あ");
    expect("(h) multibyte append anchor", got, "abあ", 3);

    const auto mid = buildSurroundingSnapshot("abcd", 2, 2, "あ");
    expect("(h) multibyte append mid", mid, "abあcd", 3);
}

/**
 * @brief (i) 組成開始時の周辺テキストが固定され、後から届くpreedit混入のライブ値に影響されないことを検証する
 *
 * Kateは組成中のpreeditを文書へ挿入して周辺テキストに含める
 * カーソルはpreedit先頭にあるため、ライブ値の右側へ読みが混入する
 * 固定後の送信内容は、組成開始時点の右文脈 (ここでは空) のままであることを確認する
 */
void testFreezeIgnoresPreeditContamination() {
    CompositionSurroundingFreeze freeze;
    expect("(i) first resolve uses live", freeze.resolve("こんにちは", 5, 5, ""),
           "こんにちは", 5);
    expect("(i) contaminated live ignored",
           freeze.resolve("こんにちはあいそれはゆ", 5, 5, ""), "こんにちは", 5);
    expect("(i) still frozen after more updates",
           freeze.resolve("こんにちはあいそれはゆめ", 5, 5, ""), "こんにちは", 5);
}

/**
 * @brief (j) 部分確定の追記が固定内容へ積み重なることを検証する
 *
 * 文節確定でappendした文字が固定内容のカーソル位置へ入り、以後の送信でも保持されることを確認する
 */
void testFreezeAccumulatesAppend() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    expect("(j) append inserts at frozen cursor",
           freeze.resolve("無視される", 0, 0, "愛"), "今日は愛", 4);
    expect("(j) append persists", freeze.resolve("無視される", 0, 0, ""),
           "今日は愛", 4);
}

/**
 * @brief (k) 右文脈が固定内容に保たれ、カーソルより後ろだけが右文脈として残ることを検証する
 *
 * 文中カーソルでの組成開始時の右側テキストが固定され、追記はカーソル位置へ入ることを確認する
 */
void testFreezeKeepsRightSide() {
    CompositionSurroundingFreeze freeze;
    expect("(k) mid cursor frozen", freeze.resolve("前後", 1, 1, ""), "前後", 1);
    expect("(k) append keeps right side",
           freeze.resolve("前ひらがな後", 1, 1, "X"), "前X後", 2);
}

/**
 * @brief (l) 開始時の選択範囲が除去された状態で固定されることを検証する
 *
 * 選択範囲を除去した内容と、選択開始位置のカーソルで固定され、以後も選択が復活しないことを確認する
 */
void testFreezeRemovesSelection() {
    CompositionSurroundingFreeze freeze;
    expect("(l) selection removed at freeze",
           freeze.resolve("あいうえお", 1, 3, ""), "あえお", 1);
    expect("(l) selection does not return",
           freeze.resolve("あいうえお", 1, 3, ""), "あえお", 1);
}

/**
 * @brief (m) 解除後は次の組成開始時にライブ値を取り直すことを検証する
 *
 * release()後は未固定へ戻り、新しいライブ値で固定し直されることを確認する
 */
void testFreezeReleaseRecapturesLive() {
    CompositionSurroundingFreeze freeze;
    ++checks;
    if (freeze.frozen()) {
        ++failures;
        std::cerr << "FAIL [(m) initially not frozen]\n";
    }
    freeze.resolve("古い", 2, 2, "");
    ++checks;
    if (!freeze.frozen()) {
        ++failures;
        std::cerr << "FAIL [(m) frozen after resolve]\n";
    }
    freeze.release();
    ++checks;
    if (freeze.frozen()) {
        ++failures;
        std::cerr << "FAIL [(m) not frozen after release]\n";
    }
    expect("(m) recaptures live after release",
           freeze.resolve("新しい文", 4, 4, ""), "新しい文", 4);
}

/**
 * @brief (n) コピーした固定状態を復元すると、リセットをまたいで引き継げることを検証する
 *
 * 確定直後に新しい組成を始める経路では、解除前の固定状態を戻して確定文字を追記する
 * 戻した状態が、解除前と同じ内容で動くことを確認する
 */
void testFreezeCopyCarriesAcrossRelease() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    const CompositionSurroundingFreeze carried = freeze;
    freeze.release();
    freeze = carried;
    expect("(n) carried freeze appends commit",
           freeze.resolve("preedit混入", 0, 0, "愛"), "今日は愛", 4);
}

/**
 * @brief (o) 組成開始時に周辺テキストが未着でも、空の内容で固定され後から届く混入値を採用しないことを検証する
 *
 * 初回の打鍵ではクライアントから周辺テキストが届いていないことがある
 * その後にpreedit混入済みの値が届いても、右文脈へ読みが入らないことを確認する
 */
void testFreezeEmptyWhenLiveNotYetArrived() {
    CompositionSurroundingFreeze freeze;
    expect("(o) first resolve without live text", freeze.resolve("", 0, 0, ""),
           "", 0);
    expect("(o) late contaminated live ignored",
           freeze.resolve("あ", 0, 0, ""), "", 0);
    expect("(o) append still accumulates", freeze.resolve("あい", 0, 0, "愛"),
           "愛", 1);
}

/**
 * @brief (p) 確定後にアプリが周辺テキストを報告し直す前は、確定文字を含む固定内容を次の組成へ持ち越すことを検証する
 *
 * Kateは組成中のpreeditを周辺テキストへ含めて報告し、確定直後のライブ値はその混入済みの値のまま残る
 * 次の組成がその値で固定されると、右文脈へ直前の読みが入り、確定した語が左文脈から抜ける
 */
void testFinishCarriesCommittedTextWhileLiveIsStale() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    freeze.appendCommitted("愛");
    freeze.finish(true, "今日はあい", 3, 3);
    ++checks;
    if (freeze.frozen()) {
        ++failures;
        std::cerr << "FAIL [(p) carried state is not frozen]\n";
    }
    expect("(p) stale live uses carried commit",
           freeze.resolve("今日はあい", 3, 3, ""), "今日は愛", 4);
    expect("(p) next resolve stays frozen",
           freeze.resolve("今日はあいう", 3, 3, ""), "今日は愛", 4);
}

/**
 * @brief (q) 確定後にアプリが周辺テキストを報告し直していれば、持ち越しより新しいライブ値を使うことを検証する
 */
void testFinishPrefersFreshLive() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "愛");
    freeze.finish(true, "今日はあい", 3, 3);
    expect("(q) fresh live text wins",
           freeze.resolve("今日は愛。", 5, 5, ""), "今日は愛。", 5);

    CompositionSurroundingFreeze moved;
    moved.resolve("今日は", 3, 3, "愛");
    moved.finish(true, "今日は愛", 4, 4);
    expect("(q) moved cursor wins", moved.resolve("今日は愛", 1, 1, ""), "今日は愛",
           1);
}

/**
 * @brief (r) ライブの周辺テキストが利用できない時は持ち越さないことを検証する
 *
 * 周辺テキストに非対応のアプリで確定文字を積み続けないため
 */
void testFinishWithoutLiveDropsCarry() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("", 0, 0, "愛");
    freeze.finish(false, "", 0, 0);
    expect("(r) no carry without live", freeze.resolve("", 0, 0, ""), "", 0);
}

/**
 * @brief (s) release()は持ち越しも捨て、未固定のappendCommitted()は何もしないことを検証する
 */
void testReleaseDropsCarryAndIdleAppendIsNoop() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    freeze.appendCommitted("愛");
    freeze.finish(true, "今日はあい", 3, 3);
    freeze.release();
    expect("(s) release drops carry", freeze.resolve("今日はあい", 3, 3, ""),
           "今日はあい", 3);

    CompositionSurroundingFreeze idle;
    idle.appendCommitted("愛");
    idle.finish(true, "今日は", 3, 3);
    expect("(s) idle append and finish are no-ops",
           idle.resolve("今日は", 3, 3, ""), "今日は", 3);
}

/**
 * @brief (t) 確定より前に生成されて遅れて届いたpreedit混入済みの値は、終了時点のライブ値と違っても持ち越しを使うことを検証する
 *
 * Kateのpreedit混入済みの値はカーソルがpreeditの先頭にあり、カーソルより左に確定した語を含まない
 */
void testDelayedContaminatedLiveUsesCarry() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    freeze.appendCommitted("愛");
    freeze.finish(true, "今日はあ", 3, 3);
    expect("(t) delayed contaminated live uses carry",
           freeze.resolve("今日はあい", 3, 3, ""), "今日は愛", 4);

    CompositionSurroundingFreeze chained;
    chained.resolve("今日は", 3, 3, "");
    chained.appendCommitted("愛");
    chained.finish(true, "今日はあ", 3, 3);
    chained.resolve("今日はあ", 3, 3, "");
    chained.appendCommitted("上");
    chained.finish(true, "今日は愛う", 4, 4);
    expect("(t) delayed live after a chain of commits uses carry",
           chained.resolve("今日は愛うえ", 4, 4, ""), "今日は愛上", 5);
}

/**
 * @brief (u) 持ち越し中に[Shift] + [Space]で積んだ空白を、記録したライブ値の更新後も保つことを検証する
 */
void testCarriedAppendSurvivesFinish() {
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    freeze.appendCommitted("愛");
    freeze.finish(true, "今日はあ", 3, 3);
    freeze.appendCommitted(" ");
    freeze.finish(true, "今日は愛", 4, 4);
    expect("(u) carried space survives refreshed stamp",
           freeze.resolve("今日は愛", 4, 4, ""), "今日は愛 ", 5);
}

/**
 * @brief (v) 確定を反映した値・選択範囲のある値・固定時より左が短い値は、ライブ値を使うことを検証する
 */
void testLiveThatIsNotLaggingWins() {
    CompositionSurroundingFreeze moved;
    moved.resolve("今日は", 3, 3, "");
    moved.appendCommitted("愛");
    moved.finish(true, "今日はあい", 3, 3);
    expect("(v) cursor moved inside reflected commit",
           moved.resolve("今日は愛", 3, 3, ""), "今日は愛", 3);

    CompositionSurroundingFreeze selected;
    selected.resolve("今日は", 3, 3, "");
    selected.appendCommitted("愛");
    selected.finish(true, "今日はあい", 3, 3);
    expect("(v) selection uses live",
           selected.resolve("今日はです", 3, 5, ""), "今日は", 3);

    CompositionSurroundingFreeze shorter;
    shorter.resolve("今日は", 3, 3, "");
    shorter.appendCommitted("愛");
    shorter.finish(true, "今日はあい", 3, 3);
    expect("(v) left shorter than freeze base uses live",
           shorter.resolve("今日", 2, 2, ""), "今日", 2);
}

/**
 * @brief 真偽値が期待どおりかを検証する
 *
 * 不一致の場合は、検証名と実際値と期待値を出力して失敗数を数える
 *
 * @param label 検証名
 * @param got 実際の値
 * @param want 期待する値
 */
void expectBool(const std::string& label, bool got, bool want) {
    ++checks;
    if (got != want) {
        ++failures;
        std::cerr << "FAIL [" << label << "] got " << got << " want " << want
                  << "\n";
    }
}

/**
 * @brief 確定取消の窓生成と確定後一致判定と文脈復元を検証する
 *
 * 正常一致・古い通知・カーソル移動・選択あり・不正UTF-8・非BMP拒否・取消基準の有効性を網羅する
 * Kate等のpreedit混入と部分確定直後の連続確定で、確定後の正常通知と一致する窓を作れることも確認する
 */
void testLastCommitWindowMatchingAndRejections() {
    // 正常に一致する入力 (ASCII・日本語・文中カーソル)
    struct MatchCase {
        const char* label;      ///< 検証名
        std::string preText;    ///< 確定前の周辺テキスト
        int preCursor;          ///< 確定前のカーソル位置
        std::string committed;  ///< 確定する文字列
        std::string liveText;   ///< 判定するライブ周辺テキスト
        int liveCursor;         ///< 判定するカーソル位置
        int liveAnchor;         ///< 判定するアンカー位置
        bool rejectNonBmp;      ///< 非BMP符号点を拒否するか
        bool wantMatch;         ///< 期待する一致判定
    };
    const MatchCase cases[] = {
        {"ascii tail", "abc", 3, "def", "abcdef", 6, 6, false, true},
        {"japanese tail", "今日は", 3, "天気", "今日は天気", 5, 5, false, true},
        {"mid cursor", "前後", 1, "中", "前中後", 2, 2, false, true},
        // 同じ語が確定前から直前にある古い通知は末尾だけ一致しても全文が一致しないため拒否する
        {"stale repeated suffix", "天気", 2, "天気", "天気", 2, 2, false, false},
        {"cursor moved", "今日は", 3, "天気", "今日は天気", 4, 4, false, false},
        {"selection active", "今日は", 3, "天気", "今日は天気", 5, 3, false, false},
        {"invalid utf8 live", "今日は", 3, "天気", "\xff", 1, 1, false, false},
        {"emoji allowed when rejectNonBmp=false", "あ", 1, "\xF0\x9F\x98\x80",
         "あ\xF0\x9F\x98\x80", 2, 2, false, true},
    };
    for (const auto& tc : cases) {
        auto win = makeLastCommitWindow(tc.preText, tc.preCursor, tc.preCursor,
                                        tc.committed, tc.rejectNonBmp);
        expectBool(std::string(tc.label) + " window created", win.has_value(),
                   true);
        if (win) {
            expectBool(tc.label,
                       matchesPostCommitSurrounding(*win, tc.liveText,
                                                    tc.liveCursor,
                                                    tc.liveAnchor,
                                                    tc.rejectNonBmp),
                       tc.wantMatch);
        }
    }

    // 空の確定・選択あり・範囲外カーソル・不正UTF-8・rejectNonBmp時の非BMP符号点では窓を作らない
    expectBool("empty commit rejected",
               makeLastCommitWindow("abc", 3, 3, "", false).has_value(), false);
    expectBool("selection pre-commit rejected",
               makeLastCommitWindow("abc", 1, 2, "x", false).has_value(), false);
    expectBool("negative cursor rejected",
               makeLastCommitWindow("abc", -1, -1, "x", false).has_value(), false);
    expectBool("overflow cursor rejected",
               makeLastCommitWindow("abc", 4, 4, "x", false).has_value(), false);
    expectBool("invalid utf8 preText rejected",
               makeLastCommitWindow("\xff", 0, 0, "x", false).has_value(), false);
    expectBool("invalid utf8 commit rejected",
               makeLastCommitWindow("abc", 3, 3, "\xff", false).has_value(), false);
    expectBool("non-BMP in preText rejected when rejectNonBmp=true",
               makeLastCommitWindow("\xF0\x9F\x98\x80", 1, 1, "あ", true).has_value(),
               false);
    expectBool("non-BMP in commit rejected when rejectNonBmp=true",
               makeLastCommitWindow("あ", 1, 1, "\xF0\x9F\x98\x80", true).has_value(),
               false);

    // 判定するライブ周辺テキストに非BMP符号点が現れた場合も、rejectNonBmpがtrueなら拒否する
    auto bmpWin = makeLastCommitWindow("あ", 1, 1, "い", true);
    expectBool("bmp window created", bmpWin.has_value(), true);
    if (bmpWin) {
        expectBool("non-BMP in live rejected when rejectNonBmp=true",
                   matchesPostCommitSurrounding(*bmpWin, "あい\xF0\x9F\x98\x80",
                                                3, 3, true),
                   false);
    }

    // restoreContextで確定前の固定文脈と取消の基準へ戻せることを確認する
    CompositionSurroundingFreeze freeze;
    freeze.resolve("今日は", 3, 3, "");
    freeze.appendCommitted("誤変換");
    freeze.finish(true, "今日は誤変換", 6, 6);
    freeze.restoreContext("今日は", 3);
    expectBool("restoreContext sets frozen", freeze.frozen(), true);
    expectBool("restoreContext sets undo base",
               freeze.undoBaseContext().has_value(), true);
    expect("restoreContext preserves pre-commit context",
           freeze.resolve("無視されるライブ値", 0, 0, ""), "今日は", 3);

    // Kate等のpreedit混入と部分確定直後の連続確定では、
    // 組成開始時の基準に部分確定を積んだ値が確定後の正常通知と完全一致する
    CompositionSurroundingFreeze kateFreeze;
    kateFreeze.resolve("前の文", 3, 3, "", SurroundingSnapshot{"前の文", 3});
    // 部分確定「今日」を積む
    kateFreeze.resolve("前の文きょうてんき", 3, 3, "今日");
    const auto kateBase = kateFreeze.undoBaseContext();
    expectBool("partial commit keeps undo base", kateBase.has_value(), true);
    if (kateBase) {
        expect("partial commit is appended to undo base", *kateBase,
               "前の文今日", 5);
        auto kateWindow = makeLastCommitWindow(kateBase->text, kateBase->anchor,
                                               kateBase->anchor, "天気", false,
                                               "前の文今日てんき", 5, 5);
        expectBool("kate frozen window valid", kateWindow.has_value(), true);
        if (kateWindow) {
            expectBool("kate post-commit notification matches",
                       matchesPostCommitSurrounding(*kateWindow, "前の文今日天気",
                                                    7, 7, false),
                       true);
            expectBool("kate stale pre-commit live is identified as stale",
                       isStalePreCommitSurrounding(*kateWindow,
                                                   "前の文今日てんき", 5, 5),
                       true);
            expectBool("cursor moved away is not stale",
                       isStalePreCommitSurrounding(*kateWindow, "前の文今日天気",
                                                   0, 0),
                       false);
        }
    }

    // 確定前のライブ値が確定後の期待値と同一 (Kateのpreedit混入) でも窓を作る
    // 取消は確定後の期待値との完全一致を条件とし、確定前通知の再送とは区別して扱う
    auto sameAsPreWindow = makeLastCommitWindow(
        "前の文", 3, 3, "てんき", false, "前の文てんき", 6, 6);
    expectBool("window is created when pre-commit live equals expected",
               sameAsPreWindow.has_value(), true);

    // ライブ値が未着のときは呼び出し側が渡した写しを取消の基準にする
    // ライブ値 (Zenzaiへ送る文脈) は空のままにする
    CompositionSurroundingFreeze mirrorFreeze;
    expect("mirror does not leak into context",
           mirrorFreeze.resolve("", 0, 0, "", SurroundingSnapshot{"前", 1}), "",
           0);
    const auto mirrorBase = mirrorFreeze.undoBaseContext();
    expectBool("mirror becomes undo base", mirrorBase.has_value(), true);
    if (mirrorBase) {
        expect("mirror undo base", *mirrorBase, "前", 1);
    }

    // 取消の基準を渡さない、または範囲外の基準は取消の基準にしない
    CompositionSurroundingFreeze noBaseFreeze;
    noBaseFreeze.resolve("abcdef", 1, 4, "");
    expectBool("no undo base without candidate",
               noBaseFreeze.undoBaseContext().has_value(), false);
    CompositionSurroundingFreeze invalidBaseFreeze;
    invalidBaseFreeze.resolve("", 0, 0, "", SurroundingSnapshot{"ab", 5});
    expectBool("out-of-range undo base rejected",
               invalidBaseFreeze.undoBaseContext().has_value(), false);
}

}  // namespace

/**
 * @brief 全ての周辺テキストスナップショット検証を順に実行する
 *
 * (a)から(w)までの各条件を実行し、失敗が無ければ成功を報告して終了する
 */
int main() {
    runCase("(a) tail cursor, no selection, no append", testTailCursorNoSelectionNoAppend);
    runCase("(b) tail cursor with append", testTailCursorAppend);
    runCase("(c) mid cursor with append", testMidCursorAppend);
    runCase("(d) selection removal", testSelectionRemoved);
    runCase("(e) zwj emoji split", testZwjEmojiSplit);
    runCase("(f) clamp out of range", testClampOutOfRange);
    runCase("(g) empty and invalid utf8", testEmptyAndInvalidUtf8);
    runCase("(h) multibyte append anchor", testMultibyteAppendAnchor);
    runCase("(i) freeze ignores preedit contamination", testFreezeIgnoresPreeditContamination);
    runCase("(j) freeze accumulates append", testFreezeAccumulatesAppend);
    runCase("(k) freeze keeps right side", testFreezeKeepsRightSide);
    runCase("(l) freeze removes selection", testFreezeRemovesSelection);
    runCase("(m) freeze release recaptures live", testFreezeReleaseRecapturesLive);
    runCase("(n) freeze copy carries across release", testFreezeCopyCarriesAcrossRelease);
    runCase("(o) freeze empty when live not yet arrived", testFreezeEmptyWhenLiveNotYetArrived);
    runCase("(p) finish carries committed text while live is stale", testFinishCarriesCommittedTextWhileLiveIsStale);
    runCase("(q) finish prefers fresh live", testFinishPrefersFreshLive);
    runCase("(r) finish without live drops carry", testFinishWithoutLiveDropsCarry);
    runCase("(s) release drops carry and idle append is noop", testReleaseDropsCarryAndIdleAppendIsNoop);
    runCase("(t) delayed contaminated live uses carry", testDelayedContaminatedLiveUsesCarry);
    runCase("(u) carried append survives finish", testCarriedAppendSurvivesFinish);
    runCase("(v) live that is not lagging wins", testLiveThatIsNotLaggingWins);
    runCase("(w) last commit window matching, rejections, and restoreContext",
            testLastCommitWindowMatchingAndRejections);

    std::cout << "surrounding_text_snapshot_test: " << checks << " checks, "
              << failures << " failures\n";
    if (failures == 0) {
        std::cout << "surrounding_text_snapshot_test: all checks passed\n";
        return 0;
    }
    std::cerr << "surrounding_text_snapshot_test: FAILED\n";
    return 1;
}
