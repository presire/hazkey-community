/**
 * @file surrounding_text_snapshot_test.cpp
 * @brief 周辺テキストのスナップショット生成規則を単体検証する
 *
 * 選択範囲の除去とカーソル位置への追記文字挿入と符号点単位のアンカー算出を検証する
 * 両フロントエンドが同じ送信内容を組み立てるための純粋関数の検査である
 */

#include "surrounding_text_snapshot.h"
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

using hazkey::frontend::buildSurroundingSnapshot;
using hazkey::frontend::CompositionSurroundingFreeze;
using hazkey::frontend::fallbackUndoBase;
using hazkey::frontend::isStalePreCommitSurrounding;
using hazkey::frontend::makeLastCommitWindow;
using hazkey::frontend::matchesPostCommitSurrounding;
using hazkey::frontend::SurroundingSnapshot;

int checks = 0;    ///< 検証した条件の総数
int failures = 0;  ///< 失敗した条件の総数

/**
 * @brief 生成結果が期待する文字列とアンカーに一致することを検証する
 * @param label 検証名
 * @param got 実際の生成結果
 * @param wantText 期待する文字列
 * @param wantAnchor 期待するアンカー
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
 * @brief 真偽値が期待どおりかを検証する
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
 * @brief 検証一件を実行し、その間に失敗が無ければ合格を報告する
 * @param name 検証名
 * @param body 検証本体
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
 * @brief 補助基準の算出結果が期待どおりかを検証する
 * @param label 検証名
 * @param got 実際の算出結果
 * @param wantAvailable 基準が得られるべきか
 * @param wantText 期待する文字列
 * @param wantAnchor 期待するアンカー
 */
void expectOptionalSnapshot(const std::string& label,
                            const std::optional<SurroundingSnapshot>& got,
                            bool wantAvailable, const std::string& wantText,
                            int wantAnchor) {
    ++checks;
    if (got.has_value() != wantAvailable) {
        ++failures;
        std::cerr << "FAIL [" << label << "] availability mismatch: got "
                  << got.has_value() << " want " << wantAvailable << "\n";
        return;
    }
    if (got && (got->text != wantText || got->anchor != wantAnchor)) {
        ++failures;
        std::cerr << "FAIL [" << label << "] got {text=\"" << got->text
                  << "\", anchor=" << got->anchor << "} want {text=\""
                  << wantText << "\", anchor=" << wantAnchor << "}\n";
    }
}

/**
 * @brief 生成規則の基本ケースを表で検証する
 *
 * 末尾・文中のカーソルと追記・選択除去・クランプ・マルチバイト追記をまとめて確認する
 */
void testSnapshotBasics() {
    /// 生成規則の一件分の入力と期待値
    struct Case {
        const char* label;    ///< 検証名
        std::string text;     ///< 周辺テキスト
        int cursor;           ///< カーソル位置
        int anchor;           ///< アンカー位置
        std::string append;   ///< 追記文字
        std::string wantText; ///< 期待する文字列
        int wantAnchor;       ///< 期待するアンカー
    };
    const std::vector<Case> cases = {
        {"(a) kana tail identical", "あいうえお", 5, 5, "", "あいうえお", 5},
        {"(a) ascii tail identical", "abc", 3, 3, "", "abc", 3},
        {"(b) ascii append at tail", "abc", 3, 3, "X", "abcX", 4},
        {"(b) kana append at tail", "あい", 2, 2, "X", "あいX", 3},
        {"(c) mid cursor insert", "あいうえお", 3, 3, "X", "あいうXえお", 4},
        {"(h) multibyte append anchor", "ab", 2, 2, "あ", "abあ", 3},
        {"(h) multibyte append mid", "abcd", 2, 2, "あ", "abあcd", 3},
        {"(d) cursor < anchor", "あいうえお", 1, 3, "X", "あXえお", 2},
        {"(d) cursor > anchor", "あいうえお", 3, 1, "X", "あXえお", 2},
        {"(f) negative cursor, overflow anchor", "abc", -5, 100, "X", "X", 1},
        {"(f) overflow both", "abc", 100, 100, "", "abc", 3},
        {"(f) negative anchor", "あいう", -1, 1, "X", "Xいう", 1},
    };
    for (const auto& tc : cases) {
        expect(tc.label,
               buildSurroundingSnapshot(tc.text, tc.cursor, tc.anchor, tc.append),
               tc.wantText, tc.wantAnchor);
    }
    std::cout << "[PASS] snapshot basics table\n";
}

/// 結合絵文字の内部を分割しないことを検証する
void testZwjEmojiSplit() {
    // 👨 ZWJ 👩 ZWJ 👧 はUTF-8で5符号点
    const std::string family =
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7";
    expect("(e) zwj family stays whole",
           buildSurroundingSnapshot(family + "abc", 5, 5, ""), family + "abc", 5);
    expect("(e) append after zwj family",
           buildSurroundingSnapshot(family + "abc", 5, 5, "X"),
           family + "Xabc", 6);
    std::cout << "[PASS] zwj emoji split\n";
}

/// 空文字列と不正UTF-8が空スナップショットを返すことを検証する
void testEmptyAndInvalidUtf8() {
    expect("(g) empty text", buildSurroundingSnapshot("", 0, 0, ""), "", 0);
    expect("(g) invalid text byte", buildSurroundingSnapshot("\xff", 0, 0, "X"),
           "", 0);
    expect("(g) invalid append byte",
           buildSurroundingSnapshot("abc", 1, 1, "\xff"), "", 0);
    std::cout << "[PASS] empty and invalid utf8\n";
}

/**
 * @brief 組成開始時点の固定と単発の持ち越しを表で検証する
 *
 * 固定後のライブ値の無視・部分確定の積み上げ・右文脈・選択除去・未着時の空固定・
 * 解除後の再取得・固定状態の復元・確定後の持ち越し選択を一件ずつ確認する
 * 確定後に別の行へ移った値と、確定を反映した値を受け取った後の持ち越しの破棄も確認する
 */
void testFreezeSingleShotTable() {
    /// 固定状態の一件分の手順と最終解決の入力・期待値
    struct Case {
        const char* label;                                  ///< 検証名
        std::function<void(CompositionSurroundingFreeze&)> setup;  ///< 固定までの手順
        std::string liveText;                               ///< 最終解決のライブ文字列
        int liveCursor;                                     ///< 最終解決のカーソル
        int liveAnchor;                                     ///< 最終解決のアンカー
        std::string append;                                 ///< 最終解決の追記
        std::string wantText;                               ///< 期待する文字列
        int wantAnchor;                                     ///< 期待するアンカー
    };
    const std::vector<Case> cases = {
        {"(i) contaminated live ignored",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("こんにちは", 5, 5, "");
             f.resolve("こんにちはあいそれはゆ", 5, 5, "");
         },
         "こんにちはあいそれはゆめ", 5, 5, "", "こんにちは", 5},
        {"(j) append inserts at frozen cursor",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             f.resolve("無視される", 0, 0, "愛");
         },
         "無視される", 0, 0, "", "今日は愛", 4},
        {"(k) append keeps right side",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("前後", 1, 1, "");
             f.resolve("前ひらがな後", 1, 1, "X");
         },
         "前ひらがな後", 1, 1, "", "前X後", 2},
        {"(l) selection removed at freeze",
         [](CompositionSurroundingFreeze& f) { f.resolve("あいうえお", 1, 3, ""); },
         "あいうえお", 1, 3, "", "あえお", 1},
        {"(o) late contaminated live ignored",
         [](CompositionSurroundingFreeze& f) { f.resolve("", 0, 0, ""); },
         "あ", 0, 0, "", "", 0},
        {"(m) recaptures live after release",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("古い", 2, 2, "");
             f.release();
         },
         "新しい文", 4, 4, "", "新しい文", 4},
        {"(n) carried freeze appends commit",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             const CompositionSurroundingFreeze carried = f;
             f.release();
             f = carried;
         },
         "preedit混入", 0, 0, "愛", "今日は愛", 4},
        {"(p) stale live uses carried commit",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             f.appendCommitted("愛");
             f.finish(true, "今日はあい", 3, 3);
         },
         "今日はあい", 3, 3, "", "今日は愛", 4},
        {"(q) fresh live text wins",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "愛");
             f.finish(true, "今日はあい", 3, 3);
         },
         "今日は愛。", 5, 5, "", "今日は愛。", 5},
        {"(q) moved cursor wins",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "愛");
             f.finish(true, "今日は愛", 4, 4);
         },
         "今日は愛", 1, 1, "", "今日は愛", 1},
        {"(r) no carry without live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("", 0, 0, "愛");
             f.finish(false, "", 0, 0);
         },
         "", 0, 0, "", "", 0},
        {"(s) release drops carry",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             f.appendCommitted("愛");
             f.finish(true, "今日はあい", 3, 3);
             f.release();
         },
         "今日はあい", 3, 3, "", "今日はあい", 3},
        {"(v) cursor moved inside reflected commit",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             f.appendCommitted("愛");
             f.finish(true, "今日はあい", 3, 3);
         },
         "今日は愛", 3, 3, "", "今日は愛", 3},
        {"(v) selection uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             f.appendCommitted("愛");
             f.finish(true, "今日はあい", 3, 3);
         },
         "今日はです", 3, 5, "", "今日は", 3},
        {"(v) left shorter than freeze base uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日は", 3, 3, "");
             f.appendCommitted("愛");
             f.finish(true, "今日はあい", 3, 3);
         },
         "今日", 2, 2, "", "今日", 2},
        {"(w) delayed live inside a sentence uses carry",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("今日はです", 3, 3, "");
             f.appendCommitted("愛");
             f.finish(true, "今日はあです", 3, 3);
         },
         "今日はあいです", 3, 3, "", "今日は愛です", 4},
        {"(w) other line after commit uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("を遮る。", 0, 0, "");
             f.appendCommitted("視界");
             f.finish(true, "を遮る。", 0, 0);
         },
         "に行く。", 0, 0, "", "に行く。", 0},
        {"(x) same indent on other line uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("　を遮る。", 1, 1, "");
             f.appendCommitted("視界");
             f.finish(true, "　を遮る。", 1, 1);
         },
         "　に行く。", 1, 1, "", "　に行く。", 1},
        {"(x) shorter other line uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("を遮る。", 0, 0, "");
             f.appendCommitted("視界");
             f.finish(true, "を遮る。", 0, 0);
         },
         "る。", 0, 0, "", "る。", 0},
        {"(y) reflected at finish then other line uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("", 0, 0, "");
             f.appendCommitted("視界");
             f.finish(true, "視界", 2, 2);
             f.observeLive("視界", 2, 2);
         },
         "に行く。", 0, 0, "", "に行く。", 0},
        {"(z) reflected report then other line uses live",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("", 0, 0, "");
             f.appendCommitted("視界");
             f.finish(true, "", 0, 0);
             f.observeLive("視界", 2, 2);
         },
         "に行く。", 0, 0, "", "に行く。", 0},
        {"(z) stale report keeps carry",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("", 0, 0, "");
             f.appendCommitted("視界");
             f.finish(true, "", 0, 0);
             f.observeLive("", 0, 0);
         },
         "", 0, 0, "", "視界", 2},
        {"(z) report with cursor at preedit start keeps carry",
         [](CompositionSurroundingFreeze& f) {
             f.resolve("", 0, 0, "");
             f.appendCommitted("視界");
             f.finish(true, "", 0, 0);
             f.observeLive("視界", 0, 0);
         },
         "", 0, 0, "", "視界", 2},
    };
    for (const auto& tc : cases) {
        CompositionSurroundingFreeze freeze;
        tc.setup(freeze);
        expect(tc.label,
               freeze.resolve(tc.liveText, tc.liveCursor, tc.liveAnchor,
                              tc.append),
               tc.wantText, tc.wantAnchor);
    }

    // 未固定・固定済み・解除後の状態フラグも確認する
    CompositionSurroundingFreeze freeze;
    expectBool("(m) initially not frozen", freeze.frozen(), false);
    freeze.resolve("古い", 2, 2, "");
    expectBool("(m) frozen after resolve", freeze.frozen(), true);
    freeze.release();
    expectBool("(m) not frozen after release", freeze.frozen(), false);

    // 未固定のappendCommittedとfinishは何もしない
    CompositionSurroundingFreeze idle;
    idle.appendCommitted("愛");
    idle.finish(true, "今日は", 3, 3);
    expect("(s) idle append and finish are no-ops",
           idle.resolve("今日は", 3, 3, ""), "今日は", 3);

    // 未着でも空で固定した後は追記を積める
    CompositionSurroundingFreeze empty;
    empty.resolve("", 0, 0, "");
    expect("(o) append still accumulates",
           empty.resolve("あい", 0, 0, "愛"), "愛", 1);

    std::cout << "[PASS] freeze single-shot table\n";
}

/**
 * @brief 連続確定と持ち越し中の追記を検証する
 *
 * 確定より前に生成されて遅れて届いたpreedit混入値は、終了時点のライブ値と違っても持ち越しを使用する
 * 持ち越し中に積んだ空白は、記録したライブ値の更新後も保たれる
 */
void testFreezeSequentialCommits() {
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

    CompositionSurroundingFreeze spaced;
    spaced.resolve("今日は", 3, 3, "");
    spaced.appendCommitted("愛");
    spaced.finish(true, "今日はあ", 3, 3);
    spaced.appendCommitted(" ");
    spaced.finish(true, "今日は愛", 4, 4);
    expect("(u) carried space survives refreshed stamp",
           spaced.resolve("今日は愛", 4, 4, ""), "今日は愛 ", 5);

    // 反映済みの報告で持ち越しを捨てた後も、空白の確定前に固定すれば空白を次の組成へ持ち越せる
    CompositionSurroundingFreeze reflectedSpace;
    reflectedSpace.resolve("今日は", 3, 3, "");
    reflectedSpace.appendCommitted("愛");
    reflectedSpace.finish(true, "今日はあ", 3, 3);
    reflectedSpace.observeLive("今日は愛", 4, 4);
    reflectedSpace.resolve("今日は愛", 4, 4, "");
    reflectedSpace.appendCommitted(" ");
    reflectedSpace.finish(true, "今日は愛", 4, 4);
    expect("(u) space after reflected report survives",
           reflectedSpace.resolve("今日は愛", 4, 4, ""), "今日は愛 ", 5);
    std::cout << "[PASS] freeze sequential commits\n";
}

/**
 * @brief 確定取消の窓生成と確定後一致判定と文脈復元を検証する
 *
 * 正常一致・古い通知・カーソル移動・選択あり・不正UTF-8・非BMP拒否・取消基準の有効性を網羅する
 * Kate等のpreedit混入と部分確定直後の連続確定で、確定後の正常通知と一致する窓を作れることも確認する
 */
void testLastCommitWindowMatchingAndRejections() {
    /// 確定前後の一致判定の一件分の入力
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
        // 同じ語が確定前から直前にある古い通知は末尾だけ一致しても全文が一致しない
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
                                                    tc.liveCursor, tc.liveAnchor,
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
               makeLastCommitWindow("abc", 3, 3, "\xff", false).has_value(),
               false);
    expectBool(
        "non-BMP in preText rejected when rejectNonBmp=true",
        makeLastCommitWindow("\xF0\x9F\x98\x80", 1, 1, "あ", true).has_value(),
        false);
    expectBool(
        "non-BMP in commit rejected when rejectNonBmp=true",
        makeLastCommitWindow("あ", 1, 1, "\xF0\x9F\x98\x80", true).has_value(),
        false);

    // 判定するライブ周辺テキストに非BMP符号点が現れた場合も拒否する
    auto bmpWin = makeLastCommitWindow("あ", 1, 1, "い", true);
    expectBool("bmp window created", bmpWin.has_value(), true);
    if (bmpWin) {
        expectBool("non-BMP in live rejected when rejectNonBmp=true",
                   matchesPostCommitSurrounding(*bmpWin, "あい\xF0\x9F\x98\x80",
                                                3, 3, true),
                   false);
    }

    // restoreContextで確定前の固定文脈と取消の基準へ戻せる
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
                       isStalePreCommitSurrounding(*kateWindow, "前の文今日てんき",
                                                   5, 5),
                       true);
            expectBool("cursor moved away is not stale",
                       isStalePreCommitSurrounding(*kateWindow, "前の文今日天気", 0,
                                                   0),
                       false);
        }
    }

    // 確定前のライブ値が確定後の期待値と同一でも窓を作る
    auto sameAsPreWindow = makeLastCommitWindow("前の文", 3, 3, "てんき", false,
                                               "前の文てんき", 6, 6);
    expectBool("window is created when pre-commit live equals expected",
               sameAsPreWindow.has_value(), true);

    // ライブ値が未着のときは呼び出し側が渡した写しを取消の基準にする
    CompositionSurroundingFreeze mirrorFreeze;
    expect("mirror does not leak into context",
           mirrorFreeze.resolve("", 0, 0, "", SurroundingSnapshot{"前", 1}), "", 0);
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
    std::cout << "[PASS] last commit window matching, rejections, and restoreContext\n";
}

/**
 * @brief 組成開始時に周辺テキストが未着だった記録の付与と消去を検証する
 *
 * 選び直しの判断に使うため、選択範囲で基準が無い場合と未着の記録が区別されることを確認する
 */
void testBaseUnarrived() {
    CompositionSurroundingFreeze unarrived;
    unarrived.resolve("", 0, 0, "", std::nullopt, false);
    expectBool("unarrived record is set when live text did not arrive",
               unarrived.baseUnarrived(), true);
    expectBool("unarrived record keeps frozen state", unarrived.frozen(), true);

    unarrived.resolve("あ", 1, 1, "", std::nullopt, true);
    expectBool("unarrived record survives later arrival without append",
               unarrived.baseUnarrived(), true);

    // 部分確定を経ても、全確定時の周辺テキストから補助基準を作るため記録を残す
    unarrived.appendCommitted("あ");
    expectBool("unarrived record survives partial commit",
               unarrived.baseUnarrived(), true);
    unarrived.resolve("あ", 1, 1, "い", std::nullopt, true);
    expectBool("unarrived record survives partial commit append",
               unarrived.baseUnarrived(), true);
    // 補助基準は、カーソルの左が部分確定の文字列 (あい) で終わるときだけ使う
    expectBool("fallback base covering partial commits is accepted",
               unarrived.fallbackBaseCoversPartialCommits({"前あい", 3}), true);
    expectBool("fallback base before partial commits arrived is rejected",
               unarrived.fallbackBaseCoversPartialCommits({"", 0}), false);
    expectBool("fallback base with only part of partial commits is rejected",
               unarrived.fallbackBaseCoversPartialCommits({"あ", 1}), false);

    CompositionSurroundingFreeze finished;
    finished.resolve("", 0, 0, "", std::nullopt, false);
    finished.finish(true, "あ", 1, 1);
    expectBool("unarrived record is cleared by finish",
               finished.baseUnarrived(), false);
    expectBool("fallback base without partial commits is accepted",
               finished.fallbackBaseCoversPartialCommits({"", 0}), true);

    CompositionSurroundingFreeze released;
    released.resolve("", 0, 0, "", std::nullopt, false);
    released.release();
    expectBool("unarrived record is cleared by release",
               released.baseUnarrived(), false);

    CompositionSurroundingFreeze restored;
    restored.resolve("", 0, 0, "", std::nullopt, false);
    restored.restoreContext("前", 1);
    expectBool("unarrived record is cleared by restoreContext",
               restored.baseUnarrived(), false);

    CompositionSurroundingFreeze arrived;
    arrived.resolve("前", 1, 1, "", std::nullopt, true);
    expectBool("unarrived record is not set when live text arrived",
               arrived.baseUnarrived(), false);

    CompositionSurroundingFreeze selected;
    selected.resolve("abcdef", 1, 4, "", std::nullopt, true);
    expectBool("selection without undo base is not treated as unarrived",
               selected.baseUnarrived(), false);
    expectBool("selection without undo base keeps no undo base",
               selected.undoBaseContext().has_value(), false);

    CompositionSurroundingFreeze appendedOnFirstResolve;
    appendedOnFirstResolve.resolve("", 0, 0, "今日", std::nullopt, false);
    expectBool("unarrived record survives append on first resolve",
               appendedOnFirstResolve.baseUnarrived(), true);

    std::cout << "[PASS] base unarrived record\n";
}

/**
 * @brief 未着だった組成の補助基準の判定順を検証する
 *
 * ライブ値の有無・preeditの区間一致・選択範囲・範囲外・不正なUTF-8を個別に確認する
 */
void testFallbackUndoBase() {
    // (1) ライブ値が無い場合は、周辺テキスト対応アプリだけ空の文脈を基準にする
    expectOptionalSnapshot("fallback without live text uses empty context",
                           fallbackUndoBase(false, true, "", 0, 0, "", -1),
                           true, "", 0);
    expectBool("fallback without surrounding support is unavailable",
               fallbackUndoBase(false, false, "", 0, 0, "", -1).has_value(),
               false);
    expectBool("fallback with live text but without support is unavailable",
               fallbackUndoBase(true, false, "あい", 2, 2, "", -1).has_value(),
               false);

    // (2) カーソル周りの区間がpreeditと一致すれば、その区間を取り除く
    expectOptionalSnapshot(
        "fallback removes inline preedit at end",
        fallbackUndoBase(true, true, "前の文きょう", 6, 6, "きょう", -1), true,
        "前の文", 3);
    expectOptionalSnapshot(
        "fallback removes inline preedit when preedit caret is at start",
        fallbackUndoBase(true, true, "きょうです", 0, 0, "きょう", 0), true,
        "です", 0);
    expectOptionalSnapshot(
        "fallback removes inline preedit around middle caret",
        fallbackUndoBase(true, true, "あきょうい", 3, 3, "きょう", 2), true,
        "あい", 1);

    // (3) preeditが一致しない・空・カーソルがpreeditの範囲外ならライブ値のまま
    expectOptionalSnapshot("fallback keeps live text when preedit mismatches",
                           fallbackUndoBase(true, true, "あい", 2, 2, "きょう",
                                            -1),
                           true, "あい", 2);
    expectOptionalSnapshot("fallback keeps live text without preedit",
                           fallbackUndoBase(true, true, "あい", 1, 1, "", -1),
                           true, "あい", 1);
    expectOptionalSnapshot(
        "fallback keeps live text when preedit caret is past preedit end",
        fallbackUndoBase(true, true, "あい", 2, 2, "き", 5), true, "あい", 2);
    expectOptionalSnapshot(
        "fallback keeps live text when preedit does not fit before caret",
        fallbackUndoBase(true, true, "きょうです", 3, 3, "きょう", 0), true,
        "きょうです", 3);

    // (4) 選択あり・範囲外・不正なUTF-8は基準なし
    expectBool("fallback rejects selection",
               fallbackUndoBase(true, true, "あい", 1, 2, "", -1).has_value(),
               false);
    expectBool("fallback rejects cursor past end",
               fallbackUndoBase(true, true, "あい", 3, 3, "", -1).has_value(),
               false);
    expectBool("fallback rejects negative cursor",
               fallbackUndoBase(true, true, "あい", -1, -1, "", -1).has_value(),
               false);
    expectBool("fallback rejects invalid live utf8",
               fallbackUndoBase(true, true, "\xE3\x81", 1, 1, "", -1)
                   .has_value(),
               false);
    expectBool("fallback rejects invalid preedit utf8",
               fallbackUndoBase(true, true, "あい", 2, 2, "\xE3\x81", -1)
                   .has_value(),
               false);

    std::cout << "[PASS] fallback undo base\n";
}

}  // namespace

/**
 * @brief 全ての周辺テキストスナップショット検証を順に実行する
 *
 * 基本表と固定表と連続確定と確定取消の窓と未着記録と補助基準を実行し、失敗が無ければ成功を報告して終了する
 */
int main() {
    runCase("snapshot basics", testSnapshotBasics);
    runCase("zwj emoji split", testZwjEmojiSplit);
    runCase("empty and invalid utf8", testEmptyAndInvalidUtf8);
    runCase("freeze single-shot table", testFreezeSingleShotTable);
    runCase("freeze sequential commits", testFreezeSequentialCommits);
    runCase("last commit window matching, rejections, and restoreContext",
            testLastCommitWindowMatchingAndRejections);
    runCase("base unarrived record", testBaseUnarrived);
    runCase("fallback undo base", testFallbackUndoBase);

    std::cout << "surrounding_text_snapshot_test: " << checks << " checks, "
              << failures << " failures\n";
    if (failures == 0) {
        std::cout << "surrounding_text_snapshot_test: all checks passed\n";
        return 0;
    }
    std::cerr << "surrounding_text_snapshot_test: FAILED\n";
    return 1;
}
