/**
 * @file candidate_annotation_test.cpp
 * @brief 候補の注記の桁揃えで使う表示桁数の検証をまとめる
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
        {"a\u1AB0", 1},
        {"a\u1DC0", 1},
        {"a\u20D0", 1},
        {"a\uFE20", 1},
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

}  // namespace

/**
 * @brief 候補の注記の桁揃えの単体テストを実行する
 * @return 常に零
 */
int main() {
    testDisplayColumns();
    testGapIgnoresCombiningMarks();
    return 0;
}
