/**
 * @file hazkey_preedit_test.cpp
 * @brief HazkeyPreeditのインライン・非インライン表示とカーソル位置を検証する
 *
 * 同じ入力に対する両表示の差 (表示先とカーソル基準) だけを表の列として持ち、
 * 書式・連結文字列・セグメント数を各ケースで確認する
 */

#include <cassert>
#include <string>
#include <vector>

#include <fcitx/inputcontextmanager.h>
#include <fcitx/text.h>

#include "hazkey_preedit.h"

namespace {

/**
 * @brief 検証に使う表示モードの一件分
 */
struct DisplayMode {
    bool inlinePreedit;  ///< インライン表示を検証する場合はtrue
    const char* name;    ///< 表示用のモード名
};

/// 両方の表示モードを常に同じ表で検証する
const std::vector<DisplayMode> kModes = {{false, "non-inline"},
                                        {true, "inline"}};

/**
 * @class FakeInputContext
 * @brief InputPanelとcommitStringの結果を検証するためのテスト用InputContext
 */
class FakeInputContext final : public fcitx::InputContext {
   public:
    /**
     * @brief 指定した能力フラグを持つテスト用InputContextを生成する
     * @param manager 所属させるInputContextManager
     * @param flags テスト対象へ与える能力フラグ
     */
    FakeInputContext(fcitx::InputContextManager& manager,
                     fcitx::CapabilityFlags flags)
        : fcitx::InputContext(manager) {
        created();
        setCapabilityFlags(flags);
    }

    /// Fcitx 5のInputContext規約に従い破棄前にdestroy()を呼ぶ
    ~FakeInputContext() override { destroy(); }

    /// テスト用フロントエンド名を返す
    const char* frontend() const override { return "test"; }

    /// 最後に確定された文字列を返す
    const std::string& lastCommitted() const { return lastCommitted_; }

   protected:
    /// 確定文字列を検証用に記録する
    void commitStringImpl(const std::string& text) override {
        lastCommitted_ = text;
    }
    void deleteSurroundingTextImpl([[maybe_unused]] int offset,
                                   [[maybe_unused]] unsigned int size) override {}
    void forwardKeyImpl(
        [[maybe_unused]] const fcitx::ForwardKeyEvent& key) override {}
    void updatePreeditImpl() override {}

   private:
    std::string lastCommitted_;  ///< 最後にcommitStringImplで受け取った確定文字列
};

/// 表示モードに応じて使用される側のpreeditを返す
const fcitx::Text& activePreedit(const fcitx::InputContext& ic,
                                 bool inlinePreedit) {
    return inlinePreedit ? ic.inputPanel().clientPreedit()
                         : ic.inputPanel().preedit();
}

/// 表示モードに応じて未使用となる側のpreeditを返す
const fcitx::Text& inactivePreedit(const fcitx::InputContext& ic,
                                   bool inlinePreedit) {
    return inlinePreedit ? ic.inputPanel().preedit()
                         : ic.inputPanel().clientPreedit();
}

/// セグメントを連結した文字列を返す
std::string joinedText(const fcitx::Text& text) {
    std::string joined;
    for (size_t i = 0; i < text.size(); ++i) {
        joined += text.stringAt(i);
    }
    return joined;
}

/// 全セグメントが同じ書式かを返す
bool allSegmentsHave(const fcitx::Text& text, fcitx::TextFormatFlag flag) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.formatAt(i) != flag) {
            return false;
        }
    }
    return true;
}

/**
 * @brief setSimplePreeditが非インラインではカーソル未設定、インラインではUTF-8バイト末尾へ置くことを検証する
 */
void testSimplePreedit() {
    /// 単一セグメント表示の一件分
    struct Case {
        const char* text;  ///< 表示する文字列
    };
    const std::vector<Case> cases = {
        {"hello"}, {"こんにちは"}, {"あ😀い"}, {"あ👩‍💻"}, {""}};
    for (const auto& mode : kModes) {
        for (const auto& tc : cases) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setSimplePreedit(tc.text);

            const std::string text(tc.text);
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(shown.toString() == text);
            assert(shown.cursor() ==
                   (mode.inlinePreedit ? static_cast<int>(text.size()) : -1));
            assert(inactivePreedit(ic, mode.inlinePreedit).empty());
            if (text.empty()) {
                assert(shown.empty());
            } else {
                assert(shown.size() >= 1);
                assert(joinedText(shown) == text);
                assert(allSegmentsHave(shown, fcitx::TextFormatFlag::Underline));
            }
        }
    }
    std::cout << "[PASS] simple preedit\n";
}

/**
 * @brief 固定中の表記と一致する先頭のみが太字になり、表示とカーソルは変わらないことを検証する
 */
void testSimplePreeditPinned() {
    /// 固定中の表示の一件分
    struct Case {
        const char* text;    ///< 表示する文字列
        const char* pinned;  ///< 先頭に固定している表記
        const char* bold;    ///< 太字になる範囲
    };
    const std::vector<Case> cases = {{"会議を使う", "会議", "会議"},
                                     {"会議", "会議", "会議"},
                                     {"かいぎ", "会議", ""},
                                     {"会", "会議", ""},
                                     {"会議を使う", "", ""}};
    for (const auto& mode : kModes) {
        for (const auto& tc : cases) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setSimplePreedit(tc.text, tc.pinned);

            const std::string text(tc.text);
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(joinedText(shown) == text);
            assert(shown.cursor() ==
                   (mode.inlinePreedit ? static_cast<int>(text.size()) : -1));
            std::string bold;
            for (size_t i = 0; i < shown.size(); ++i) {
                assert(shown.formatAt(static_cast<int>(i)).test(fcitx::TextFormatFlag::Underline));
                if (shown.formatAt(static_cast<int>(i)).test(fcitx::TextFormatFlag::Bold)) {
                    bold += shown.stringAt(static_cast<int>(i));
                }
            }
            assert(bold == tc.bold);
        }
    }
    std::cout << "[PASS] simple preedit pinned\n";
}

/**
 * @brief setRawPreeditWithCaretがインライン有無に依らず指定UTF-8バイト位置へカーソルを置くことを検証する
 */
void testRawPreeditWithCaret() {
    for (const auto& mode : kModes) {
        for (const int cursor : {7, 0}) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setRawPreeditWithCaret("あ😀い", cursor);
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(shown.toString() == "あ😀い");
            assert(shown.cursor() == cursor);
            assert(joinedText(shown) == "あ😀い");
            assert(allSegmentsHave(shown, fcitx::TextFormatFlag::Underline));
            assert(inactivePreedit(ic, mode.inlinePreedit).empty());
        }
    }
    std::cout << "[PASS] raw preedit with caret\n";
}

/**
 * @brief setSimplePreeditHighlightedが先頭カーソル (0) で単一セグメントを強調表示することを検証する
 */
void testSimplePreeditHighlighted() {
    for (const auto& mode : kModes) {
        fcitx::InputContextManager manager;
        FakeInputContext ic(
            manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                        : fcitx::CapabilityFlags{});
        fcitx::HazkeyPreedit preedit(&ic);
        preedit.setSimplePreeditHighlighted("漢字");
        const auto& shown = activePreedit(ic, mode.inlinePreedit);
        assert(shown.toString() == "漢字");
        assert(shown.cursor() == 0);
        assert(shown.size() == 1);
        assert(shown.formatAt(0) == fcitx::TextFormatFlag::HighLight);
        assert(inactivePreedit(ic, mode.inlinePreedit).empty());
    }
    std::cout << "[PASS] simple preedit highlighted\n";
}

/**
 * @brief setMultiSegmentPreeditが文節位置に応じて装飾とUTF-8バイトカーソルを設定することを検証する
 *
 * 負のcursorSegmentは未設定へ、インラインではUTF-8バイト末尾 (空は0) へ解決する
 */
void testMultiSegmentPreedit() {
    /// 複数セグメント表示の一件分
    struct Case {
        std::vector<std::string> segments;  ///< 文節列
        int cursorSegment;                  ///< カーソルを置く文節番号
    };
    const std::vector<Case> cases = {
        {{"変換", "ちゅう"}, 0},
        {{"確定", "変換", "残り"}, 1},
        {{"あ", "😀い"}, -1},
        {{}, -1},
    };
    for (const auto& mode : kModes) {
        for (const auto& tc : cases) {
            fcitx::InputContextManager manager;
            FakeInputContext ic(
                manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                            : fcitx::CapabilityFlags{});
            fcitx::HazkeyPreedit preedit(&ic);
            preedit.setMultiSegmentPreedit(tc.segments, tc.cursorSegment);

            std::string expectedText;
            for (const auto& segment : tc.segments) {
                expectedText += segment;
            }
            const auto& shown = activePreedit(ic, mode.inlinePreedit);
            assert(shown.toString() == expectedText);
            assert(joinedText(shown) == expectedText);
            assert(inactivePreedit(ic, mode.inlinePreedit).empty());
            if (tc.segments.empty()) {
                assert(shown.empty());
                assert(shown.cursor() == (mode.inlinePreedit ? 0 : -1));
                continue;
            }
            if (tc.cursorSegment < 0) {
                assert(shown.cursor() ==
                       (mode.inlinePreedit
                            ? static_cast<int>(expectedText.size())
                            : -1));
                assert(allSegmentsHave(shown,
                                       fcitx::TextFormatFlag::Underline));
                continue;
            }
            assert(shown.cursor() ==
                   static_cast<int>([&] {
                       std::string prefix;
                       for (int i = 0; i < tc.cursorSegment; ++i) {
                           prefix += tc.segments[i];
                       }
                       return prefix.size();
                   }()));
            assert(shown.size() == tc.segments.size());
            for (size_t i = 0; i < tc.segments.size(); ++i) {
                assert(shown.stringAt(i) == tc.segments[i]);
                const auto expectedFormat =
                    static_cast<int>(i) == tc.cursorSegment
                        ? fcitx::TextFormatFlag::HighLight
                        : (static_cast<int>(i) < tc.cursorSegment
                               ? fcitx::TextFormatFlag::NoFlag
                               : fcitx::TextFormatFlag::Underline);
                assert(shown.formatAt(i) == expectedFormat);
            }
        }
    }
    std::cout << "[PASS] multi segment preedit\n";
}

/**
 * @brief text()とcommitPreedit()がインライン・非インライン双方で設定文字列を扱うことを検証する
 */
void testTextAndCommitPreedit() {
    for (const auto& mode : kModes) {
        fcitx::InputContextManager manager;
        FakeInputContext ic(
            manager, mode.inlinePreedit ? fcitx::CapabilityFlag::Preedit
                                        : fcitx::CapabilityFlags{});
        fcitx::HazkeyPreedit preedit(&ic);
        preedit.setSimplePreedit("変換結果");
        assert(preedit.text() == "変換結果");
        preedit.commitPreedit();
        assert(ic.lastCommitted() == "変換結果");
    }
    std::cout << "[PASS] text and commit preedit\n";
}

}  // namespace

/**
 * @brief HazkeyPreeditの表示モード別の単体テストを実行する
 * @return 常に零
 */
int main() {
    testSimplePreedit();
    testSimplePreeditPinned();
    testRawPreeditWithCaret();
    testSimplePreeditHighlighted();
    testMultiSegmentPreedit();
    testTextAndCommitPreedit();
    return 0;
}
