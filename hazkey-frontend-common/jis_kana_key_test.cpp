/**
 * @file jis_kana_key_test.cpp
 * @brief JISかな配列のキーの種類と、候補の選択中の数字段の扱いの検証をまとめる
 *
 * サーバやソケットやtoolkitを使用しない純粋関数の検査である
 */

#include "jis_kana_key.h"

#include <cstdint>
#include <iostream>
#include <string>

namespace {

using hazkey::commands::InputChar;
using hazkey::config::Profile;
using hazkey::frontend::jisKanaKeyFor;
using hazkey::frontend::jisKanaKeymapEnabled;
using hazkey::frontend::kanaDigitRowInputEnabled;

int failures = 0;

/**
 * @brief 条件が成り立つかを確かめる
 * @param label 失敗時に表示する名前
 * @param condition 確かめる条件
 */
void expectTrue(const std::string& label, bool condition) {
    if (!condition) {
        std::cerr << "FAIL [" << label << "]\n";
        ++failures;
    }
}

/** @brief 日本語配列とUS配列の代表的なキーの判定を確かめる */
void testJisKanaKeyFor() {
    struct Row {
        const char* label;
        uint32_t keysym;
        uint32_t keycode;
        bool shift;
        InputChar::JisKanaKey want;
    };
    const Row rows[] = {
        {"106/109A [ろ]", 0x5C, 89, false, InputChar::JIS_KANA_KEY_RO},
        {"[ろ] + [Shift]", 0x5F, 89, true, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"109A [Shift] + [0]", 0x30, 11, true, InputChar::JIS_KANA_KEY_WO},
        {"[0]", 0x30, 11, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"109A [¥]", 0xA5, 124, false, InputChar::JIS_KANA_KEY_YEN},
        {"106 [Shift] + [¥]", 0x7C, 124, true, InputChar::JIS_KANA_KEY_YEN},
        {"106 [¥]", 0x5C, 124, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"US backslash", 0x5C, 43, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"US bar", 0x7C, 43, true, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"keycode unknown", 0x5C, 0, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
    };
    for (const Row& row : rows) {
        expectTrue(row.label,
                   jisKanaKeyFor(row.keysym, row.keycode, row.shift) == row.want);
    }
}

/** @brief 設定の有無と「JIS Kana」の有無による判定を確かめる */
void testKanaDigitRowInputEnabled() {
    Profile profile;
    expectTrue("no JIS Kana", !kanaDigitRowInputEnabled(profile));
    expectTrue("no JIS Kana keymap", !jisKanaKeymapEnabled(profile));

    auto* keymap = profile.add_enabled_keymaps();
    keymap->set_name("JIS Kana");
    keymap->set_is_built_in(true);
    expectTrue("empty filename, field missing", kanaDigitRowInputEnabled(profile));

    keymap->set_filename("JIS Kana");
    profile.set_kana_digit_row_input(true);
    expectTrue("on", kanaDigitRowInputEnabled(profile));

    profile.set_kana_digit_row_input(false);
    expectTrue("off", !kanaDigitRowInputEnabled(profile));
    expectTrue("off keeps JIS Kana keymap", jisKanaKeymapEnabled(profile));

    profile.set_kana_digit_row_input(true);
    keymap->set_is_built_in(false);
    expectTrue("custom keymap of the same name", !kanaDigitRowInputEnabled(profile));
    expectTrue("custom keymap is not JIS Kana", !jisKanaKeymapEnabled(profile));
}

}  // namespace

int main() {
    testJisKanaKeyFor();
    testKanaDigitRowInputEnabled();
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "hazkey_jis_kana_key_test: all passed\n";
    return 0;
}
