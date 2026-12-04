/**
 * @file hazkey_preedit_test.cpp
 * @brief HazkeyPreeditのインライン・非インライン表示とカーソル位置を検証する単体テスト
 */

#include <cassert>
#include <string>
#include <vector>

#include <fcitx/inputcontextmanager.h>
#include <fcitx/text.h>

#include "hazkey_preedit.h"

namespace {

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

    /** @brief Fcitx 5のInputContext規約に従い破棄前にdestroy()を呼ぶ */
    ~FakeInputContext() override { destroy(); }

    /** @brief テスト用フロントエンド名を返す */
    const char* frontend() const override { return "test"; }

    /** @brief 最後に確定された文字列を返す */
    const std::string& lastCommitted() const { return lastCommitted_; }

   protected:
    /** @brief 確定文字列を検証用に記録する */
    void commitStringImpl(const std::string& text) override {
        lastCommitted_ = text;
    }
    /** @brief 周辺テキスト削除は本テストの対象外のため何もしない */
    void deleteSurroundingTextImpl([[maybe_unused]] int offset,
                                   [[maybe_unused]] unsigned int size) override {}
    /** @brief キー転送は本テストの対象外のため何もしない */
    void forwardKeyImpl(
        [[maybe_unused]] const fcitx::ForwardKeyEvent& key) override {}
    /** @brief preedit更新通知はInputPanelの直接検査で足りるため何もしない */
    void updatePreeditImpl() override {}

   private:
    std::string lastCommitted_;  ///< 最後にcommitStringImplで受け取った確定文字列
};

/**
 * @brief 表示モードに応じて使用される側のpreeditを返す
 * @param ic 検査対象の入力コンテキスト
 * @param inlinePreedit インライン表示を検証する場合はtrue
 * @return clientPreeditまたはpreeditへの参照
 */
const fcitx::Text& activePreedit(const fcitx::InputContext& ic,
                                 bool inlinePreedit) {
    return inlinePreedit ? ic.inputPanel().clientPreedit()
                         : ic.inputPanel().preedit();
}

/**
 * @brief 表示モードに応じて未使用となる側のpreeditを返す
 * @param ic 検査対象の入力コンテキスト
 * @param inlinePreedit インライン表示を検証する場合はtrue
 * @return 未使用側のpreeditへの参照
 */
const fcitx::Text& inactivePreedit(const fcitx::InputContext& ic,
                                   bool inlinePreedit) {
    return inlinePreedit ? ic.inputPanel().preedit()
                         : ic.inputPanel().clientPreedit();
}

/** @brief 非インラインのsetSimplePreeditがカーソル未設定 (-1) で下線表示することを検証する */
void testSimplePreeditNonInline() {
    fcitx::InputContextManager manager;
    FakeInputContext ic(manager, fcitx::CapabilityFlags{});
    fcitx::HazkeyPreedit preedit(&ic);

    preedit.setSimplePreedit("あ😀い");
    const auto& panelPreedit = ic.inputPanel().preedit();
    assert(panelPreedit.toString() == "あ😀い");
    assert(panelPreedit.cursor() == -1);
    assert(panelPreedit.size() == 1);
    assert(panelPreedit.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(ic.inputPanel().clientPreedit().empty());

    preedit.setSimplePreedit("");
    const auto& emptyPanelPreedit = ic.inputPanel().preedit();
    assert(emptyPanelPreedit.empty());
    assert(emptyPanelPreedit.toString().empty());
    assert(emptyPanelPreedit.cursor() == -1);
    assert(ic.inputPanel().clientPreedit().empty());
}

/**
 * @brief setRawPreeditWithCaretがインライン有無に依らず指定UTF-8バイト位置へカーソルを置くことを検証する
 * @param inlinePreedit インライン表示を検証する場合はtrue
 */
void testRawPreeditWithCaret(bool inlinePreedit) {
    fcitx::InputContextManager manager;
    const fcitx::CapabilityFlags flags =
        inlinePreedit ? fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit}
                      : fcitx::CapabilityFlags{};
    FakeInputContext ic(manager, flags);
    fcitx::HazkeyPreedit preedit(&ic);

    preedit.setRawPreeditWithCaret("あ😀い", 7);
    const auto& mid = activePreedit(ic, inlinePreedit);
    assert(mid.toString() == "あ😀い");
    assert(mid.cursor() == 7);
    assert(mid.size() == 1);
    assert(mid.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(inactivePreedit(ic, inlinePreedit).empty());

    preedit.setRawPreeditWithCaret("あ😀い", 0);
    const auto& head = activePreedit(ic, inlinePreedit);
    assert(head.toString() == "あ😀い");
    assert(head.cursor() == 0);
    assert(head.size() == 1);
    assert(head.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(inactivePreedit(ic, inlinePreedit).empty());
}

/**
 * @brief setSimplePreeditHighlightedが先頭カーソル (0) で単一セグメントを強調表示することを検証する
 * @param inlinePreedit インライン表示を検証する場合はtrue
 */
void testSimplePreeditHighlighted(bool inlinePreedit) {
    fcitx::InputContextManager manager;
    const fcitx::CapabilityFlags flags =
        inlinePreedit ? fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit}
                      : fcitx::CapabilityFlags{};
    FakeInputContext ic(manager, flags);
    fcitx::HazkeyPreedit preedit(&ic);

    preedit.setSimplePreeditHighlighted("漢字");
    const auto& highlighted = activePreedit(ic, inlinePreedit);
    assert(highlighted.toString() == "漢字");
    assert(highlighted.cursor() == 0);
    assert(highlighted.size() == 1);
    assert(highlighted.formatAt(0) == fcitx::TextFormatFlag::HighLight);
    assert(inactivePreedit(ic, inlinePreedit).empty());
}

/**
 * @brief setMultiSegmentPreeditが文節位置に応じて装飾とUTF-8バイトカーソルを設定することを検証する
 * @param inlinePreedit インライン表示を検証する場合はtrue
 */
void testMultiSegmentPreeditWithCursorSegment(bool inlinePreedit) {
    fcitx::InputContextManager manager;
    const fcitx::CapabilityFlags flags =
        inlinePreedit ? fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit}
                      : fcitx::CapabilityFlags{};
    FakeInputContext ic(manager, flags);
    fcitx::HazkeyPreedit preedit(&ic);

    std::vector<std::string> twoSegments{"変換", "ちゅう"};
    preedit.setMultiSegmentPreedit(twoSegments, 0);
    const auto& firstCursor = activePreedit(ic, inlinePreedit);
    assert(firstCursor.toString() == "変換ちゅう");
    assert(firstCursor.cursor() == 0);
    assert(firstCursor.size() == 2);
    assert(firstCursor.stringAt(0) == "変換");
    assert(firstCursor.formatAt(0) == fcitx::TextFormatFlag::HighLight);
    assert(firstCursor.stringAt(1) == "ちゅう");
    assert(firstCursor.formatAt(1) == fcitx::TextFormatFlag::Underline);
    assert(inactivePreedit(ic, inlinePreedit).empty());

    std::vector<std::string> threeSegments{"確定", "変換", "残り"};
    preedit.setMultiSegmentPreedit(threeSegments, 1);
    const auto& middleCursor = activePreedit(ic, inlinePreedit);
    assert(middleCursor.toString() == "確定変換残り");
    assert(middleCursor.cursor() == 6);
    assert(middleCursor.size() == 3);
    assert(middleCursor.stringAt(0) == "確定");
    assert(middleCursor.formatAt(0) == fcitx::TextFormatFlag::NoFlag);
    assert(middleCursor.stringAt(1) == "変換");
    assert(middleCursor.formatAt(1) == fcitx::TextFormatFlag::HighLight);
    assert(middleCursor.stringAt(2) == "残り");
    assert(middleCursor.formatAt(2) == fcitx::TextFormatFlag::Underline);
    assert(inactivePreedit(ic, inlinePreedit).empty());
}

/** @brief 非インラインのsetMultiSegmentPreeditで負のcursorSegmentが未設定 (-1) になることを検証する */
void testMultiSegmentPreeditNegativeCursorNonInline() {
    fcitx::InputContextManager manager;
    FakeInputContext ic(manager, fcitx::CapabilityFlags{});
    fcitx::HazkeyPreedit preedit(&ic);

    std::vector<std::string> segments{"あ", "😀い"};
    preedit.setMultiSegmentPreedit(segments, -1);
    const auto& panelPreedit = ic.inputPanel().preedit();
    assert(panelPreedit.toString() == "あ😀い");
    assert(panelPreedit.cursor() == -1);
    assert(panelPreedit.size() == 2);
    assert(panelPreedit.stringAt(0) == "あ");
    assert(panelPreedit.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(panelPreedit.stringAt(1) == "😀い");
    assert(panelPreedit.formatAt(1) == fcitx::TextFormatFlag::Underline);
    assert(ic.inputPanel().clientPreedit().empty());
}

/**
 * @brief text()とcommitPreedit()がインライン・非インライン双方で設定文字列を扱うことを検証する
 * @param inlinePreedit インライン表示を検証する場合はtrue
 */
void testTextAndCommitPreedit(bool inlinePreedit) {
    fcitx::InputContextManager manager;
    const fcitx::CapabilityFlags flags =
        inlinePreedit ? fcitx::CapabilityFlags{fcitx::CapabilityFlag::Preedit}
                      : fcitx::CapabilityFlags{};
    FakeInputContext ic(manager, flags);
    fcitx::HazkeyPreedit preedit(&ic);

    preedit.setSimplePreedit("変換結果");
    assert(preedit.text() == "変換結果");

    preedit.commitPreedit();
    assert(ic.lastCommitted() == "変換結果");
}

/** @brief インラインのsetSimplePreeditがUTF-8バイト末尾 (空文字列は0) へカーソルを置くことを検証する */
void testSimplePreeditInline() {
    fcitx::InputContextManager manager;
    FakeInputContext ic(manager, fcitx::CapabilityFlag::Preedit);
    fcitx::HazkeyPreedit preedit(&ic);

    preedit.setSimplePreedit("hello");
    const auto& ascii = ic.inputPanel().clientPreedit();
    assert(ascii.toString() == "hello");
    assert(ascii.cursor() == 5);
    assert(ascii.size() == 1);
    assert(ascii.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(ic.inputPanel().preedit().empty());

    preedit.setSimplePreedit("こんにちは");
    const auto& japanese = ic.inputPanel().clientPreedit();
    assert(japanese.toString() == "こんにちは");
    assert(japanese.cursor() == 15);
    assert(japanese.size() == 1);
    assert(japanese.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(ic.inputPanel().preedit().empty());

    preedit.setSimplePreedit("あ😀い");
    const auto& emoji = ic.inputPanel().clientPreedit();
    assert(emoji.toString() == "あ😀い");
    assert(emoji.cursor() == 10);
    assert(emoji.size() == 1);
    assert(emoji.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(ic.inputPanel().preedit().empty());

    const std::string zwjEmoji = "あ👩‍💻";
    preedit.setSimplePreedit(zwjEmoji);
    const auto& zwj = ic.inputPanel().clientPreedit();
    assert(zwj.toString() == zwjEmoji);
    assert(zwj.cursor() == 14);
    assert(zwj.size() == 1);
    assert(zwj.formatAt(0) == fcitx::TextFormatFlag::Underline);
    assert(ic.inputPanel().preedit().empty());

    preedit.setSimplePreedit("");
    const auto& emptyClientPreedit = ic.inputPanel().clientPreedit();
    assert(emptyClientPreedit.empty());
    assert(emptyClientPreedit.toString().empty());
    assert(emptyClientPreedit.cursor() == 0);
    assert(ic.inputPanel().preedit().empty());
}

/** @brief インラインのsetMultiSegmentPreeditで負のcursorSegmentがUTF-8バイト末尾 (空は0) になることを検証する */
void testMultiSegmentPreeditNegativeCursorInline() {
    fcitx::InputContextManager manager;
    FakeInputContext ic(manager, fcitx::CapabilityFlag::Preedit);
    fcitx::HazkeyPreedit preedit(&ic);

    std::vector<std::string> segments{"あ", "😀い"};
    preedit.setMultiSegmentPreedit(segments, -1);
    const auto& clientPreedit = ic.inputPanel().clientPreedit();
    assert(clientPreedit.toString() == "あ😀い");
    assert(clientPreedit.cursor() == 10);
    // Fcitx 5.1.1以降はText::normalize()で同一書式の隣接セグメントを統合する一方、
    // 5.0.4系では統合されないため、セグメント数は固定せず連結文字列と全セグメントの下線を検証する
    assert(!clientPreedit.empty());
    std::string joined;
    for (size_t i = 0; i < clientPreedit.size(); ++i) {
        assert(clientPreedit.formatAt(i) == fcitx::TextFormatFlag::Underline);
        joined += clientPreedit.stringAt(i);
    }
    assert(joined == "あ😀い");
    assert(ic.inputPanel().preedit().empty());

    std::vector<std::string> emptySegments;
    preedit.setMultiSegmentPreedit(emptySegments, -1);
    const auto& emptyClientPreedit = ic.inputPanel().clientPreedit();
    assert(emptyClientPreedit.empty());
    assert(emptyClientPreedit.toString().empty());
    assert(emptyClientPreedit.cursor() == 0);
    assert(ic.inputPanel().preedit().empty());
}

}  // namespace

/**
 * @brief HazkeyPreeditのインライン・非インライン表示とカーソル位置の単体テストを実行する
 * @return 全テスト通過時は0
 */
int main() {
    testSimplePreeditInline();
    testSimplePreeditNonInline();
    testRawPreeditWithCaret(true);
    testRawPreeditWithCaret(false);
    testSimplePreeditHighlighted(true);
    testSimplePreeditHighlighted(false);
    testMultiSegmentPreeditWithCursorSegment(true);
    testMultiSegmentPreeditWithCursorSegment(false);
    testMultiSegmentPreeditNegativeCursorInline();
    testMultiSegmentPreeditNegativeCursorNonInline();
    testTextAndCommitPreedit(true);
    testTextAndCommitPreedit(false);
    return 0;
}
