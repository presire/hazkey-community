/**
 * @file candidate_annotation_test.cpp
 * @brief 候補の注記の桁揃えで使う表示桁数と、固定中の候補一覧の表示の検証をまとめる
 *
 * 結合文字を幅0と数え、結合文字を含む表記でも注記の位置がずれないことを確認する
 * サーバやソケットやtoolkitを使用しない純粋関数の検査である
 */

#include <cassert>
#include <iostream>
#include <string>

#include "candidate_annotation.h"

namespace {

using hazkey::frontend::annotationGap;
using hazkey::frontend::candidateDisplayText;
using hazkey::frontend::displayColumns;

/// 半角1桁・全角2桁・結合文字0桁の境界を含む表示桁数の表
struct WidthCase {
    const char* text;  ///< 対象の表記
    int columns;       ///< 期待する表示桁数
};

/**
 * @brief 半角・全角・結合文字ブロックの表示桁数をまとめて確かめる
 */
void testDisplayColumns() {
    const WidthCase cases[] = {
        {"abc", 3},
        {"あい", 4},
        {"e\u0301", 1},
        {"か\u3099", 2},
        {"a\uFE0F", 1},
        // 結合文字ブロックに隣接する文字は幅を保つ
        {"a\u1AAF", 2},
        {"a\uFE30", 3},
    };
    for (const auto& c : cases) {
        assert(displayColumns(c.text) == c.columns);
    }
    std::cout << "[PASS] display columns\n";
}

/**
 * @brief 結合文字を含む表記も同じ桁数の表記と同じ位置へ注記を揃えることを確かめる
 */
void testGapIgnoresCombiningMarks() {
    assert(annotationGap("a\u20D7b\u1DC4", 3) == annotationGap("ab", 3));
    assert(annotationGap("ab", 3) == std::string("\u2002\u3000\u3000"));
    std::cout << "[PASS] gap ignores combining marks\n";
}

/**
 * @brief 固定中の表記を先頭から省き、省けない候補は表記のまま返すことを確かめる
 */
void testCandidateDisplayText() {
    assert(candidateDisplayText("会議で資料", "会議で") == "資料");
    assert(candidateDisplayText("会議で資料", "") == "会議で資料");
    assert(candidateDisplayText("かいぎでしりょう", "会議で") == "かいぎでしりょう");
    assert(candidateDisplayText("会議で", "会議で") == "会議で");
    assert(candidateDisplayText("会議", "会議で") == "会議");
    // 空白のみの行は空の候補に見えるため、固定中の表記を省かない
    assert(candidateDisplayText("会議で\u3000", "会議で") == "会議で\u3000");
    assert(candidateDisplayText("会議で \u3000", "会議で") == "会議で \u3000");
    assert(candidateDisplayText("会議で\u3000資料", "会議で") == "\u3000資料");
    std::cout << "[PASS] candidate display text\n";
}

}  // namespace

/**
 * @brief 候補の注記の桁揃えの単体テストを実行する
 * @return 常に零
 */
int main() {
    testDisplayColumns();
    testGapIgnoresCombiningMarks();
    testCandidateDisplayText();
    return 0;
}
