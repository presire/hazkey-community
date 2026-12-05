/**
 * @file composing_cursor_view_test.cpp
 * @brief 合成カーソル表示規則の単体検証をまとめる
 *
 * 末尾判定とバイト単位・文字単位のcaret位置算出と補助表示開閉条件を検証し、両フロントエンドの共通判定がずれないことを保証する
 * サーバやソケットやtoolkitを使用しない純粋関数の検査である
 */

#include "composing_cursor_view.h"
#include <iostream>
#include <string>

namespace {

using hazkey::frontend::caretByteOffset;
using hazkey::frontend::caretCharOffset;
using hazkey::frontend::composingTextOf;
using hazkey::frontend::ComposingTextWithCursor;
using hazkey::frontend::cursorAtEnd;
using hazkey::frontend::shouldShowAuxText;

int failures = 0;

/**
 * @brief 条件が成り立つかを確かめる
 * @param condition 確かめる条件
 * @param label 失敗時に表示する名前
 */
void check(bool condition, const char* label) {
    if (!condition) {
        std::cerr << "FAIL [" << label << "]\n";
        ++failures;
    }
}

/**
 * @brief 空合成・末尾配置・最終文字上配置・中間配置の末尾判定と位置を表で確かめる
 *
 * 後方が空でもカーソル上に文字があれば内部扱いとなり、位置は前方文字列の長さに一致することを含めて確認する
 */
void testCursorPositions() {
    const struct {
        const char* label;
        const char* before;
        const char* onCursor;
        const char* after;
        bool atEnd;
        std::size_t byteOffset;
        std::size_t charOffset;
        const char* fullText;
    } rows[] = {
        {"empty", "", "", "", true, 0, 0, ""},
        {"at end", "あいう", "", "", true, 9, 3, "あいう"},
        {"on last character", "あい", "う", "", false, 6, 2, "あいう"},
        {"in the middle", "あ", "い", "うえ", false, 3, 1, "あいうえ"},
    };
    for (const auto& row : rows) {
        const ComposingTextWithCursor p{row.before, row.onCursor, row.after};
        check(cursorAtEnd(p) == row.atEnd, row.label);
        check(caretByteOffset(p) == row.byteOffset, row.label);
        check(caretCharOffset(p) == row.charOffset, row.label);
        check(composingTextOf(p) == row.fullText, row.label);
    }
}

/**
 * @brief バイト単位と文字単位の位置が別単位であることを確かめる
 *
 * かなでは両単位が異なり、英字かな混在ではかな分だけ差が出て、純粋英字では一致し、絵文字が一文字扱いであることを確認する
 */
void testMultibyteCaretUnits() {
    const auto kana = ComposingTextWithCursor{"あいう", "え", "お"};
    check(caretByteOffset(kana) == 9, "kana byte offset");
    check(caretCharOffset(kana) == 3, "kana char offset");

    const auto mixed = ComposingTextWithCursor{"abあ", "い", ""};
    check(caretByteOffset(mixed) == 5, "mixed byte offset");
    check(caretCharOffset(mixed) == 3, "mixed char offset");

    const auto ascii = ComposingTextWithCursor{"abc", "d", ""};
    check(caretByteOffset(ascii) == 3, "ascii byte offset");
    check(caretCharOffset(ascii) == 3, "ascii char offset");

    const auto emoji = ComposingTextWithCursor{"\xF0\x9F\x98\x80", "あ", ""};
    check(caretByteOffset(emoji) == 4, "emoji byte offset");
    check(caretCharOffset(emoji) == 1, "emoji char offset");
}

/**
 * @brief 補助表示の開閉条件が四方式とカーソル位置の組合せで正しいことを確かめる
 */
void testAuxTextGate() {
    using Mode = hazkey::config::Profile_AuxTextMode;
    const struct {
        Mode mode;
        bool atEnd;
        bool want;
    } rows[] = {
        {Mode::Profile_AuxTextMode_AUX_TEXT_DISABLED, true, false},
        {Mode::Profile_AuxTextMode_AUX_TEXT_DISABLED, false, false},
        {Mode::Profile_AuxTextMode_AUX_TEXT_SHOW_ALWAYS, true, true},
        {Mode::Profile_AuxTextMode_AUX_TEXT_SHOW_ALWAYS, false, true},
        {Mode::Profile_AuxTextMode_AUX_TEXT_SHOW_WHEN_CURSOR_NOT_AT_END, true, false},
        {Mode::Profile_AuxTextMode_AUX_TEXT_SHOW_WHEN_CURSOR_NOT_AT_END, false, true},
        {Mode::Profile_AuxTextMode_AUX_TEXT_MODE_UNSPECIFIED, true, false},
        {Mode::Profile_AuxTextMode_AUX_TEXT_MODE_UNSPECIFIED, false, true},
    };
    for (const auto& row : rows) {
        check(shouldShowAuxText(row.mode, row.atEnd) == row.want, "aux-text gate");
    }
}

}  // namespace

int main() {
    testCursorPositions();
    testMultibyteCaretUnits();
    testAuxTextGate();
    if (failures > 0) {
        std::cerr << "composing_cursor_view_test: " << failures << " failures\n";
        return 1;
    }
    std::cout << "composing_cursor_view_test: OK\n";
    return 0;
}
