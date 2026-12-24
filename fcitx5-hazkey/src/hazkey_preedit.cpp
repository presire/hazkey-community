/**
 * @file hazkey_preedit.cpp
 * @brief HazkeyPreeditの表示構築と確定処理を実装する
 */

#include "hazkey_preedit.h"

#include <optional>
#include <utility>

namespace fcitx {

namespace {

/**
 * @brief 下線付き単一セグメントのpreeditを構築する
 *
 * 空文字列で長さ0のセグメントを作らないことで、Text::empty()の判定と既存のクリア経路を保つ
 *
 * @param text 表示する文字列
 * @param caretByteOffset 明示的に設定するUTF-8バイト位置、未設定のままならstd::nullopt
 * @param pinnedText 先頭に固定している表記 (textの先頭と一致する範囲を太字にする)
 * @return 構築したpreeditテキスト
 */
Text makeUnderlinedPreedit(const std::string &text,
                           std::optional<int> caretByteOffset,
                           const std::string &pinnedText = "") {
    auto preedit = Text();
    const size_t pinnedLength =
        text.compare(0, pinnedText.size(), pinnedText) == 0 ? pinnedText.size()
                                                            : 0;
    if (pinnedLength > 0) {
        preedit.append(
            pinnedText,
            TextFormatFlags{TextFormatFlag::Underline, TextFormatFlag::Bold});
    }
    if (text.size() > pinnedLength) {
        preedit.append(text.substr(pinnedLength), TextFormatFlag::Underline);
    }
    if (caretByteOffset.has_value()) {
        preedit.setCursor(*caretByteOffset);
    }
    return preedit;
}

}  // namespace

std::string HazkeyPreedit::text() const {
    if (ic_->capabilityFlags().test(CapabilityFlag::Preedit)) {
        return ic_->inputPanel().clientPreedit().toString();
    } else {
        return ic_->inputPanel().preedit().toString();
    }
}

/**
 * @brief 確定時にアプリへ送出するpreedit文字列を返す
 * @return クライアントpreedit表示に対応する場合はその確定用文字列、非対応時はIME側preeditの確定用文字列
 */
std::string HazkeyPreedit::commitText() const {
    if (ic_->capabilityFlags().test(CapabilityFlag::Preedit)) {
        return ic_->inputPanel().clientPreedit().toStringForCommit();
    } else {
        return ic_->inputPanel().preedit().toStringForCommit();
    }
}

void HazkeyPreedit::setPreedit(Text text) {
    if (ic_->capabilityFlags().test(CapabilityFlag::Preedit)) {
        ic_->inputPanel().setClientPreedit(text);
    } else {
        ic_->inputPanel().setPreedit(text);
    }
}

void HazkeyPreedit::setSimplePreeditHighlighted(const std::string &text) {
    std::vector<std::string> texts = {text};
    setMultiSegmentPreedit(texts, 0);
}

void HazkeyPreedit::setSimplePreedit(const std::string &text,
                                     const std::string &pinnedText) {
    auto preedit = makeUnderlinedPreedit(text, std::nullopt, pinnedText);
    if (ic_->capabilityFlags().test(CapabilityFlag::Preedit)) {
        // インラインpreeditでカーソル未設定 (-1) にするとGTK・Qt・XIMが先頭へ丸めるため末尾を明示する
        // 空文字列でも0を設定し、Fcitx 5.0.4系と5.1.1以降でカーソル位置を揃える
        // 非インライン表示 (ClassicUI・Kimpanel) では-1が仕様上の意味を持つため変更しない
        preedit.setCursor(static_cast<int>(preedit.textLength()));
    }
    setPreedit(std::move(preedit));
}

void HazkeyPreedit::setRawPreeditWithCaret(const std::string &text,
                                           int caretByteOffset) {
    // ライブ変換の一時停止時も通常表示と同じ下線形式を保ち、サーバ側の実カーソル位置を反映する
    setPreedit(makeUnderlinedPreedit(text, caretByteOffset));
}

void HazkeyPreedit::setMultiSegmentPreedit(
    const std::vector<std::string> &texts, int cursorSegment) {
    auto preedit = Text();
    for (int i = 0; size_t(i) < texts.size(); i++) {
        if (i < cursorSegment) {
            preedit.append(texts[i], TextFormatFlag::NoFlag);
        } else if (i == cursorSegment) {
            preedit.setCursor(static_cast<int>(preedit.textLength()));
            preedit.append(texts[i], TextFormatFlag::HighLight);
            continue;
        } else {
            preedit.append(texts[i], TextFormatFlag::Underline);
        }
    }
    if (cursorSegment < 0 &&
        ic_->capabilityFlags().test(CapabilityFlag::Preedit)) {
        // インライン表示で強調文節を持たない場合も末尾 (空なら0) を明示して先頭への丸めを防ぐ
        preedit.setCursor(static_cast<int>(preedit.textLength()));
    }
    setPreedit(std::move(preedit));
}

void HazkeyPreedit::commitPreedit() {
    ic_->commitString(commitText());
}

}  // namespace fcitx
