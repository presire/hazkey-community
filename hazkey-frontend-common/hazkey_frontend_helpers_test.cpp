/**
 * @file hazkey_frontend_helpers_test.cpp
 * @brief 両フロントエンドが共有する純粋関数の検証をまとめる
 *
 * 候補の表示と注記の桁揃え、組成カーソルの表示規則、UTF-8の修復、JISかな配列のキー、テンキー入力、候補更新の間引き
 * サーバやソケットやtoolkitは使用しない
 */

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

#include "candidate_annotation.h"
#include "candidate_refresh_coalescer.h"
#include "composing_cursor_view.h"
#include "hazkey_utf8.h"
#include "jis_kana_key.h"
#include "keypad_input.h"

namespace {

using hazkey::commands::InputChar;
using hazkey::config::Profile;
using hazkey::frontend::annotationGap;
using hazkey::frontend::CandidateRefreshCoalescer;
using hazkey::frontend::ComposingTextWithCursor;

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

/** @brief 半角・全角・結合文字ブロックとその隣接文字の表示桁数を確かめる */
void testDisplayColumns() {
    const struct {
        const char* text;
        int columns;
    } cases[] = {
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
        assert(hazkey::frontend::displayColumns(c.text) == c.columns);
    }
}

/** @brief 結合文字を含む表記も、同じ桁数の表記と同じ位置へ注記を揃えることを確かめる */
void testAnnotationGap() {
    assert(annotationGap("ab", 3) == std::string("\u2002\u3000\u3000"));
    assert(annotationGap("a\u20D7b\u1DC4", 3) == annotationGap("ab", 3));
}

/** @brief 固定中の表記を先頭から省き、省けない候補は表記のまま返すことを確かめる */
void testCandidateDisplayText() {
    using hazkey::frontend::candidateDisplayText;
    assert(candidateDisplayText("会議で資料", "会議で") == "資料");
    assert(candidateDisplayText("会議で資料", "") == "会議で資料");
    assert(candidateDisplayText("かいぎでしりょう", "会議で") == "かいぎでしりょう");
    assert(candidateDisplayText("会議で", "会議で") == "会議で");
    // 空白のみの行は空の候補に見えるため、固定中の表記を省かない
    assert(candidateDisplayText("会議で \u3000", "会議で") == "会議で \u3000");
    assert(candidateDisplayText("会議で\u3000資料", "会議で") == "\u3000資料");
}

/** @brief 組成カーソルの末尾判定と、バイト単位・文字単位の位置を確かめる */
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
        {"4-byte character", "\xF0\x9F\x98\x80", "あ", "", false, 4, 1,
         "\xF0\x9F\x98\x80あ"},
    };
    for (const auto& row : rows) {
        const ComposingTextWithCursor p{row.before, row.onCursor, row.after};
        expectTrue(row.label, hazkey::frontend::cursorAtEnd(p) == row.atEnd);
        expectTrue(row.label, hazkey::frontend::caretByteOffset(p) == row.byteOffset);
        expectTrue(row.label, hazkey::frontend::caretCharOffset(p) == row.charOffset);
        expectTrue(row.label, hazkey::frontend::composingTextOf(p) == row.fullText);
    }
}

/** @brief 仮のプレエディットで入力した文字が欠けず、変換済みの部分が保たれることを確かめる */
void testProvisionalPreedit() {
    const struct {
        const char* label;
        const char* shownText;
        const char* shownReading;
        const char* reading;
        std::optional<std::string> want;
    } rows[] = {
        {"append", "愛", "あい", "あいう", "愛う"},
        {"romaji to kana", "今日k", "きょうk", "きょうか", "今日か"},
        // 「下」と「か」は末尾の1バイトが同じで、文字の途中で分割すると別の文字になる
        {"kana sharing leading bytes", "以下", "いか", "いき", "いき"},
        {"unknown reading", "愛", "", "あいう", "あいう"},
        {"delete kana tail", "今日は", "きょうは", "きょう", "今日"},
        {"delete converted tail", "今日", "きょう", "きょ", std::nullopt},
        {"delete all of shown text", "う", "きょう", "きょ", std::nullopt},
    };
    for (const auto& row : rows) {
        expectTrue(row.label,
                   hazkey::frontend::provisionalPreedit(
                       row.shownText, row.shownReading, row.reading) == row.want);
    }
}

/** @brief 補助表示の開閉条件が、方式とカーソル位置の組合せで正しいことを確かめる */
void testAuxTextGate() {
    const struct {
        Profile::AuxTextMode mode;
        bool atEnd;
        bool want;
    } rows[] = {
        {Profile::AUX_TEXT_DISABLED, false, false},
        {Profile::AUX_TEXT_SHOW_ALWAYS, true, true},
        {Profile::AUX_TEXT_SHOW_WHEN_CURSOR_NOT_AT_END, true, false},
        {Profile::AUX_TEXT_SHOW_WHEN_CURSOR_NOT_AT_END, false, true},
        {Profile::AUX_TEXT_MODE_UNSPECIFIED, true, false},
        {Profile::AUX_TEXT_MODE_UNSPECIFIED, false, true},
    };
    for (const auto& row : rows) {
        expectTrue("aux-text gate",
                   hazkey::frontend::shouldShowAuxText(row.mode, row.atEnd) == row.want);
    }
}

/**
 * @brief 正しいUTF-8は不変のまま、不正なバイト列は1バイトずつ置換文字へ直ることを確かめる
 *
 * NUL・単独継続・過長・代理・U+10FFFF超・末尾の切り詰めと、正しい文字との混在
 */
void testRepairUtf8() {
    const auto replacements = [](std::size_t count) {
        std::string output;
        for (std::size_t index = 0; index < count; ++index) {
            output.append("\uFFFD");
        }
        return output;
    };
    const struct {
        std::string input;
        std::string output;
    } cases[] = {
        {"！👩‍💻", "！👩‍💻"},
        {std::string("a\0b", 3), "a" + replacements(1) + "b"},
        {std::string("\x80", 1), replacements(1)},
        {std::string("\xC0\xAF", 2), replacements(2)},
        {std::string("\xED\xA0\x80", 3), replacements(3)},
        {std::string("\xF4\x90\x80\x80", 4), replacements(4)},
        {std::string("\xE3\x81", 2), replacements(2)},
        {std::string("A\x80", 2) + "日\xFFZ",
         "A" + replacements(1) + "日" + replacements(1) + "Z"},
    };
    for (const auto& c : cases) {
        assert(hazkey::frontend::makeValidUtf8(c.input) == c.output);
    }
}

/** @brief JISかな配列のキーの種類を、日本語配列とUS配列の代表的なキーで確かめる */
void testJisKanaKeyFor() {
    const struct {
        const char* label;
        uint32_t keysym;
        uint32_t keycode;
        bool shift;
        InputChar::JisKanaKey want;
    } rows[] = {
        {"106/109A [ろ]", 0x5C, 89, false, InputChar::JIS_KANA_KEY_RO},
        {"[ろ] + [Shift]", 0x5F, 89, true, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"109A [Shift] + [0]", 0x30, 11, true, InputChar::JIS_KANA_KEY_WO},
        {"[0]", 0x30, 11, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"109A [¥]", 0xA5, 124, false, InputChar::JIS_KANA_KEY_YEN},
        {"106 [Shift] + [¥]", 0x7C, 124, true, InputChar::JIS_KANA_KEY_YEN},
        {"106 [¥]", 0x5C, 124, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"US backslash", 0x5C, 43, false, InputChar::JIS_KANA_KEY_UNSPECIFIED},
        {"US bar", 0x7C, 43, true, InputChar::JIS_KANA_KEY_UNSPECIFIED},
    };
    for (const auto& row : rows) {
        expectTrue(row.label, hazkey::frontend::jisKanaKeyFor(
                                  row.keysym, row.keycode, row.shift) == row.want);
    }
}

/** @brief 組み込みの「JIS Kana」と数字段の設定の判定を確かめる */
void testKanaDigitRowInputEnabled() {
    using hazkey::frontend::jisKanaKeymapEnabled;
    using hazkey::frontend::kanaDigitRowInputEnabled;
    Profile profile;
    expectTrue("no JIS Kana", !kanaDigitRowInputEnabled(profile));
    expectTrue("no JIS Kana keymap", !jisKanaKeymapEnabled(profile));

    auto* keymap = profile.add_enabled_keymaps();
    keymap->set_name("JIS Kana");
    keymap->set_is_built_in(true);
    expectTrue("empty filename, field missing", kanaDigitRowInputEnabled(profile));

    // ファイル名がある場合は、表示名ではなくファイル名で選ぶ
    keymap->set_name("renamed");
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

/**
 * @brief テンキー文字キーの半角・全角の変換と、入力方法の反映を確かめる
 *
 * 全角の記号はJapanese Symbolキーマップ (・ 。 、) ではなく印字どおりの文字 (／ ． ，)
 */
void testKeypadCharTable() {
    using hazkey::frontend::keypadCharForMode;
    const struct {
        uint32_t keysym;
        const char* name;
        const char* half;
        const char* full;
    } rows[] = {
        {0xFFB0, "KP_0", "0", "０"},
        {0xFFAE, "KP_Decimal", ".", "．"},
        {0xFFAF, "KP_Divide", "/", "／"},
        {0xFFAC, "KP_Separator", ",", "，"},
    };
    for (const auto& row : rows) {
        const std::string name = row.name;
        expectTrue(name + " half",
                   hazkey::frontend::keypadHalfwidthChar(row.keysym) == row.half);
        expectTrue(name + " full",
                   hazkey::frontend::keypadFullwidthChar(row.keysym) == row.full);
    }

    constexpr uint32_t kKp0 = 0xFFB0;
    expectTrue("KP_0 is keypad char", hazkey::frontend::isKeypadCharKeySym(kKp0));
    expectTrue("mode half",
               keypadCharForMode(kKp0, Profile::KEYPAD_INPUT_HALFWIDTH) == "0");
    expectTrue("mode full",
               keypadCharForMode(kKp0, Profile::KEYPAD_INPUT_FULLWIDTH) == "０");
    expectTrue("mode passthrough",
               !keypadCharForMode(kKp0, Profile::KEYPAD_INPUT_PASSTHROUGH));
    expectTrue("mode unspecified",
               !keypadCharForMode(kKp0, Profile::KEYPAD_INPUT_MODE_UNSPECIFIED));
}

/** @brief 文字キーでないテンキーとメインキーが対象外であることを確かめる */
void testNonKeypadCharKeySymsAreExcluded() {
    constexpr uint32_t kKpEnter = 0xFF8D;
    constexpr uint32_t kKpHome = 0xFF95;
    constexpr uint32_t kMainZero = 0x0030;
    expectTrue("KP_Enter", !hazkey::frontend::isKeypadCharKeySym(kKpEnter));
    expectTrue("KP_Home", !hazkey::frontend::isKeypadCharKeySym(kKpHome));
    expectTrue("main 0", !hazkey::frontend::isKeypadCharKeySym(kMainZero));
    expectTrue("KP_Enter half", !hazkey::frontend::keypadHalfwidthChar(kKpEnter));
    expectTrue("KP_Enter full", !hazkey::frontend::keypadFullwidthChar(kKpEnter));
}

/** @brief 入力方法の欠落・UNSPECIFIED・未知の値が、素通りに補完されることを確かめる */
void testNormalizeKeypadInputMode() {
    using hazkey::frontend::normalizeKeypadInputMode;
    Profile profile;
    expectTrue("missing -> passthrough",
               normalizeKeypadInputMode(profile) == Profile::KEYPAD_INPUT_PASSTHROUGH);

    profile.set_keypad_input_mode(Profile::KEYPAD_INPUT_MODE_UNSPECIFIED);
    expectTrue("unspecified -> passthrough",
               normalizeKeypadInputMode(profile) == Profile::KEYPAD_INPUT_PASSTHROUGH);

    // 新しいサーバが追加した未知の値は、IMEを素通りする扱いにする
    profile.set_keypad_input_mode(static_cast<Profile::KeypadInputMode>(99));
    expectTrue("unknown -> passthrough",
               normalizeKeypadInputMode(profile) == Profile::KEYPAD_INPUT_PASSTHROUGH);

    profile.set_keypad_input_mode(Profile::KEYPAD_INPUT_FULLWIDTH);
    expectTrue("fullwidth is kept",
               normalizeKeypadInputMode(profile) == Profile::KEYPAD_INPUT_FULLWIDTH);
}

/// 候補更新の既定の最小間隔[us] (30ms相当)
constexpr uint64_t kInterval = 30000;

/**
 * @struct CoalescerHarness
 * @brief 判定クラスと実行・保留の定型操作をまとめる補助
 */
struct CoalescerHarness {
    CandidateRefreshCoalescer coalescer;  ///< 検証対象

    /// 即時実行できることを確認して実行開始を記録する
    void runImmediately(uint64_t nowUsec) {
        assert(coalescer.shouldRunImmediately(nowUsec, kInterval));
        coalescer.onRun(nowUsec);
    }

    /// 即時実行できず新しく保留へ回ることを確認する
    void defer(uint64_t nowUsec) {
        assert(!coalescer.shouldRunImmediately(nowUsec, kInterval));
        assert(coalescer.shouldSchedule(nowUsec, kInterval));
    }

    /// 保留中の要求が既存の期限へまとめられることを確認する
    void merge(uint64_t nowUsec) {
        const uint64_t deadline = coalescer.pendingDeadlineUsec();
        assert(!coalescer.shouldRunImmediately(nowUsec, kInterval));
        assert(!coalescer.shouldSchedule(nowUsec, kInterval));
        assert(coalescer.pendingDeadlineUsec() == deadline);
    }
};

/** @brief 初回は即時実行し、後続は期限を延ばさず1回へまとめることを確かめる */
void testCoalescerFixedDeadline() {
    CoalescerHarness harness;
    harness.runImmediately(0);
    harness.defer(1000);
    assert(harness.coalescer.pendingDeadlineUsec() == 31000);
    // 最小間隔より短い25ms間隔のキーリピートでも期限を延ばさない
    harness.merge(26000);
    // 保留中は、待機期間を過ぎても即時実行しない
    assert(!harness.coalescer.shouldRunImmediately(999999, kInterval));
    assert(!harness.coalescer.shouldFire(30999));
    assert(harness.coalescer.shouldFire(31000));

    // 保留を消費した実行時刻が次の待機期間の基準になる
    harness.coalescer.onRun(31000);
    assert(!harness.coalescer.hasPending());
    assert(!harness.coalescer.shouldRunImmediately(60999, kInterval));
    assert(harness.coalescer.shouldRunImmediately(61000, kInterval));
    harness.defer(51000);
    assert(harness.coalescer.pendingDeadlineUsec() == 81000);
}

/** @brief 取消は保留のみを消し、初期化は先頭の即時実行を復活させることを確かめる */
void testCoalescerCancelAndReset() {
    CoalescerHarness harness;
    harness.runImmediately(0);
    harness.defer(0);
    harness.coalescer.onCancel();
    assert(!harness.coalescer.shouldFire(30000));
    // 実行履歴は残るため、再び保留する
    harness.defer(0);
    harness.coalescer.resetPolicy();
    harness.runImmediately(0);
}

/** @brief 遅い更新は完了時刻を基準にし、初期化後の完了通知は無視することを確かめる */
void testCoalescerCompletionRebase() {
    CoalescerHarness harness;
    harness.runImmediately(0);
    harness.coalescer.onRunFinished(250000);
    assert(!harness.coalescer.shouldRunImmediately(250001, kInterval));
    assert(harness.coalescer.shouldRunImmediately(280000, kInterval));

    harness.coalescer.resetPolicy();
    harness.coalescer.onRunFinished(250000);
    assert(harness.coalescer.shouldRunImmediately(250001, kInterval));
}

}  // namespace

int main() {
    testDisplayColumns();
    testAnnotationGap();
    testCandidateDisplayText();
    testCursorPositions();
    testProvisionalPreedit();
    testAuxTextGate();
    testRepairUtf8();
    testJisKanaKeyFor();
    testKanaDigitRowInputEnabled();
    testKeypadCharTable();
    testNonKeypadCharKeySymsAreExcluded();
    testNormalizeKeypadInputMode();
    testCoalescerFixedDeadline();
    testCoalescerCancelAndReset();
    testCoalescerCompletionRebase();
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "hazkey_frontend_helpers_test: all passed\n";
    return 0;
}
