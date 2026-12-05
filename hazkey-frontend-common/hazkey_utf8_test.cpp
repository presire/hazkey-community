/**
 * @file hazkey_utf8_test.cpp
 * @brief glib互換のUTF-8修復の検証をまとめる
 *
 * 正しいUTF-8が不変であること、不正なバイト列が1バイトずつ置換文字へ直ること、修復が冪等であることを確認する
 * サーバやソケットやtoolkitを使用しない純粋関数の検査である
 */

#include <cassert>
#include <cstddef>
#include <iostream>
#include <string>
#include <string_view>

#include "hazkey_utf8.h"

namespace {

/// 置換文字U+FFFDを指定個数連結する
std::string replacementBytes(std::size_t count) {
    std::string output;
    for (std::size_t index = 0; index < count; ++index) {
        output.append("\xEF\xBF\xBD");
    }
    return output;
}

/// 修復前後の対応の1件
struct Utf8Case {
    std::string input;   ///< 修復前のバイト列
    std::string output;  ///< 期待する修復結果
};

/**
 * @brief 正しいUTF-8は不変のまま、不正なバイト列は1バイトずつ置換文字へ直ることを確かめる
 *
 * NUL・単独継続・0xFF・過長・代理・U+10FFFF超・末尾の切り詰めを、正しい文字との混在も含めて検査する
 */
void testRepairCases() {
    const std::string invalidMixed =
        std::string("A\x80", 2) + "日" + std::string("\xFF", 1) + "Z";
    const Utf8Case cases[] = {
        {"Hazkey community", "Hazkey community"},
        {"かな漢字", "かな漢字"},
        {"👩‍💻", "👩‍💻"},
        {std::string("a\0b", 3), std::string("a") + replacementBytes(1) + "b"},
        {std::string(1, static_cast<char>(0x80)), replacementBytes(1)},
        {std::string(1, static_cast<char>(0xFF)), replacementBytes(1)},
        {std::string("\xC0\xAF", 2), replacementBytes(2)},
        {std::string("\xED\xA0\x80", 3), replacementBytes(3)},
        {std::string("\xF4\x90\x80\x80", 4), replacementBytes(4)},
        {std::string("\xE3\x81", 2), replacementBytes(2)},
        {invalidMixed, std::string("A") + replacementBytes(1) + "日" +
                           replacementBytes(1) + "Z"},
    };
    for (const auto& c : cases) {
        assert(hazkey::frontend::makeValidUtf8(c.input) == c.output);
    }
    std::cout << "[PASS] repair cases\n";
}

/**
 * @brief 修復済みの文字列を再度修復しても変化しないことを確かめる
 */
void testRepairIsIdempotent() {
    const std::string invalid =
        std::string("A\xED\xA0\x80", 4) + "日本" + std::string("\xE3\x81", 2);
    const std::string repaired = hazkey::frontend::makeValidUtf8(invalid);
    assert(hazkey::frontend::makeValidUtf8(repaired) == repaired);
    std::cout << "[PASS] repair is idempotent\n";
}

}  // namespace

/**
 * @brief glib互換のUTF-8修復の単体テストを実行する
 * @return 常に零
 */
int main() {
    testRepairCases();
    testRepairIsIdempotent();
    return 0;
}
