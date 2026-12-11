    /**
 * @file surrounding_text_snapshot.cpp
 * @brief 周辺テキストの送信スナップショット生成を実装する
 *
 * 公開関数の意味は、ヘッダ側の文書を正とする
 * ここでは不正UTF-8の判定など内部補助だけを文書化する
 */

#include "surrounding_text_snapshot.h"
#include <algorithm>
#include <cstddef>
#include <vector>

namespace hazkey::frontend {

namespace {

/**
 * @brief 先頭バイトから符号点のUTF-8バイト長を返す
 *
 * 不正な先頭バイト(継続バイトや範囲外)には0を返す
 *
 * @param firstByte 先頭バイト
 * @return 符号点のバイト長、または不正なら0
 */
int utf8SequenceLength(unsigned char firstByte) {
    if (firstByte < 0x80) {
        return 1;
    }
    if (firstByte >= 0xC2 && firstByte <= 0xDF) {
        return 2;
    }
    if (firstByte >= 0xE0 && firstByte <= 0xEF) {
        return 3;
    }
    if (firstByte >= 0xF0 && firstByte <= 0xF4) {
        return 4;
    }
    return 0;
}

/**
 * @brief UTF-8の継続バイトか判定する
 */
bool isContinuationByte(unsigned char byte) { return (byte & 0xC0) == 0x80; }

/**
 * @brief 指定長のUTF-8並びが正当な1符号点か判定する
 *
 * 継続バイトの位置と、過長符号やサロゲートやU+10FFFF超過を排除する先頭バイト固有の制約を検査する
 *
 * @param bytes 先頭を指すバイト並び
 * @param length 符号点のバイト長
 * @return 正当ならtrue
 */
bool isValidSequence(const unsigned char* bytes, int length) {
    switch (length) {
        case 1:
            return true;
        case 2:
            return isContinuationByte(bytes[1]);
        case 3:
            if (!isContinuationByte(bytes[1]) || !isContinuationByte(bytes[2])) {
                return false;
            }
            if (bytes[0] == 0xE0) {
                return bytes[1] >= 0xA0;
            }
            if (bytes[0] == 0xED) {
                return bytes[1] <= 0x9F;
            }
            return true;
        case 4:
            if (!isContinuationByte(bytes[1]) || !isContinuationByte(bytes[2]) ||
                !isContinuationByte(bytes[3])) {
                return false;
            }
            if (bytes[0] == 0xF0) {
                return bytes[1] >= 0x90;
            }
            if (bytes[0] == 0xF4) {
                return bytes[1] <= 0x8F;
            }
            return true;
        default:
            return false;
    }
}

/**
 * @brief 文字列を符号点ごとの部分文字列へ分割する
 *
 * 不正なUTF-8が含まれる場合は分割せず偽を返す
 *
 * @param text 分割する対象
 * @param out 符号点ごとの部分文字列の出力先
 * @return 正当なUTF-8ならtrue
 */
bool splitCodePoints(const std::string& text,
                     std::vector<std::string>* out) {
    out->clear();
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    std::size_t offset = 0;
    while (offset < text.size()) {
        const int length = utf8SequenceLength(bytes[offset]);
        if (length == 0 ||
            offset + static_cast<std::size_t>(length) > text.size()) {
            return false;
        }
        if (!isValidSequence(bytes + offset, length)) {
            return false;
        }
        out->push_back(text.substr(offset, static_cast<std::size_t>(length)));
        offset += static_cast<std::size_t>(length);
    }
    return true;
}

/**
 * @brief 符号点列に非BMPの符号点が含まれるか調べる
 *
 * UTF-8で4バイトになる符号点を非BMPとみなす
 * 非BMP符号点の位置を正しく扱えないフロントエンドがあるため、呼び出し側の指定で取消の基準から除外する
 *
 * @param codePoints 符号点単位に分割した文字列
 * @return 非BMPの符号点を含めばtrue
 */
bool hasNonBmp(const std::vector<std::string>& codePoints) {
    for (const auto& cp : codePoints) {
        if (cp.size() == 4) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 取消基準のカーソル位置へ文字列を挿入する
 *
 * 挿入する文字列が不正なUTF-8の場合は、空の文脈を取消基準にしないよう基準を持たない
 *
 * @param base 検証済みの取消基準
 * @param append カーソル位置へ挿入する文字列
 * @return 挿入後の取消基準、挿入できない場合はstd::nullopt
 */
std::optional<SurroundingSnapshot> appendToUndoBase(
    const SurroundingSnapshot& base, const std::string& append) {
    std::vector<std::string> appendPoints;
    if (!splitCodePoints(append, &appendPoints)) {
        return std::nullopt;
    }
    return buildSurroundingSnapshot(base.text, base.anchor, base.anchor,
                                    append);
}

}  // namespace

SurroundingSnapshot buildSurroundingSnapshot(const std::string& text, int cursor,
                                              int anchor,
                                              const std::string& append) {
    std::vector<std::string> textPoints;
    std::vector<std::string> appendPoints;
    if (!splitCodePoints(text, &textPoints) ||
        !splitCodePoints(append, &appendPoints)) {
        return {"", 0};
    }

    const int count = static_cast<int>(textPoints.size());
    const int clampedCursor = std::clamp(cursor, 0, count);
    const int clampedAnchor = std::clamp(anchor, 0, count);
    const int lo = std::min(clampedCursor, clampedAnchor);
    const int hi = std::max(clampedCursor, clampedAnchor);

    std::string result;
    result.reserve(text.size() + append.size());
    for (int i = 0; i < lo; ++i) {
        result += textPoints[static_cast<std::size_t>(i)];
    }
    result += append;
    for (int i = hi; i < count; ++i) {
        result += textPoints[static_cast<std::size_t>(i)];
    }

    return {result, lo + static_cast<int>(appendPoints.size())};
}

bool CompositionSurroundingFreeze::liveLagsBehindCarry(
    const std::string& liveText, int liveCursor, int liveAnchor) const {
    if (liveCursor != liveAnchor || liveText == text_) {
        return false;
    }
    std::vector<std::string> livePoints;
    std::vector<std::string> carriedPoints;
    if (!splitCodePoints(liveText, &livePoints) ||
        !splitCodePoints(text_, &carriedPoints)) {
        return false;
    }
    const int liveLeftCount =
        std::clamp(liveCursor, 0, static_cast<int>(livePoints.size()));
    if (liveLeftCount < baseCursor_ || liveLeftCount >= cursor_) {
        return false;
    }
    if (!std::equal(livePoints.begin(), livePoints.begin() + liveLeftCount,
                    carriedPoints.begin())) {
        return false;
    }
    // 左側だけでは別の行と区別できないため、持ち越した内容の右側が残っていることも確かめる
    const auto carriedRight = carriedPoints.begin() + cursor_;
    const auto carriedRightCount = carriedPoints.end() - carriedRight;
    const auto liveRightCount =
        static_cast<std::ptrdiff_t>(livePoints.size()) - liveLeftCount;
    if (carriedRightCount == 0) {
        return true;
    }
    if (liveRightCount < carriedRightCount) {
        return false;
    }
    return std::equal(carriedRight, carriedPoints.end(),
                      livePoints.end() - carriedRightCount);
}

SurroundingSnapshot CompositionSurroundingFreeze::resolve(
    const std::string& liveText, int liveCursor, int liveAnchor,
    const std::string& append, std::optional<SurroundingSnapshot> undoBase,
    bool liveArrived) {
    // 持ち越し中でも、アプリケーションが終了後に周辺テキストを報告し直していれば、新しいライブ値を優先する
    const bool useStored =
        state_ == State::Frozen ||
        (state_ == State::Carried &&
         ((liveText == carriedLiveText_ && liveCursor == carriedLiveCursor_ &&
           liveAnchor == carriedLiveAnchor_) ||
          liveLagsBehindCarry(liveText, liveCursor, liveAnchor)));
    const SurroundingSnapshot snapshot =
        useStored ? buildSurroundingSnapshot(text_, cursor_, cursor_, append)
                  : buildSurroundingSnapshot(liveText, liveCursor, liveAnchor,
                                             append);
    if (useStored) {
        if (undoBase_.has_value()) {
            undoBase_ = appendToUndoBase(*undoBase_, append);
        }
        if (baseUnarrived_) {
            unarrivedCommitted_ += append;
        }
    } else {
        baseCursor_ =
            buildSurroundingSnapshot(liveText, liveCursor, liveAnchor, "").anchor;
        // 取消基準は、壊れていない本文と範囲内のカーソルのときだけ持つ
        std::vector<std::string> basePoints;
        undoBase_.reset();
        if (undoBase.has_value() &&
            splitCodePoints(undoBase->text, &basePoints) &&
            undoBase->anchor >= 0 &&
            undoBase->anchor <= static_cast<int>(basePoints.size())) {
            undoBase_ = appendToUndoBase(*undoBase, append);
        }
        // 未着で固定した組成は、確定時に周辺テキストから補助基準を作る対象にする
        baseUnarrived_ = !liveArrived;
        unarrivedCommitted_ = baseUnarrived_ ? append : std::string();
    }
    state_ = State::Frozen;
    text_ = snapshot.text;
    cursor_ = snapshot.anchor;
    carriedLiveText_.clear();
    carriedLiveCursor_ = 0;
    carriedLiveAnchor_ = 0;
    return snapshot;
}

void CompositionSurroundingFreeze::appendCommitted(
    const std::string& committed) {
    if (state_ == State::Idle || committed.empty()) {
        return;
    }
    // 部分確定を経ても未着の記録は残し、全確定時の補助基準がその確定文字を含むかの照合に使う
    if (baseUnarrived_) {
        unarrivedCommitted_ += committed;
    }
    const SurroundingSnapshot snapshot =
        buildSurroundingSnapshot(text_, cursor_, cursor_, committed);
    text_ = snapshot.text;
    cursor_ = snapshot.anchor;
    if (undoBase_.has_value()) {
        undoBase_ = appendToUndoBase(*undoBase_, committed);
    }
}

void CompositionSurroundingFreeze::finish(bool liveAvailable,
                                          const std::string& liveText,
                                          int liveCursor, int liveAnchor) {
    if (!liveAvailable) {
        release();
        return;
    }
    if (state_ == State::Idle) {
        return;
    }
    state_ = State::Carried;
    carriedLiveText_ = liveText;
    carriedLiveCursor_ = liveCursor;
    carriedLiveAnchor_ = liveAnchor;
    baseUnarrived_ = false;
    unarrivedCommitted_.clear();
}

void CompositionSurroundingFreeze::observeLive(const std::string& liveText,
                                               int liveCursor, int liveAnchor) {
    if (state_ == State::Carried &&
        reflectsCarry(liveText, liveCursor, liveAnchor)) {
        release();
    }
}

bool CompositionSurroundingFreeze::reflectsCarry(const std::string& liveText,
                                                 int liveCursor,
                                                 int liveAnchor) const {
    return liveText == text_ && liveCursor == cursor_ && liveAnchor == cursor_;
}

void CompositionSurroundingFreeze::release() {
    state_ = State::Idle;
    text_.clear();
    cursor_ = 0;
    baseCursor_ = 0;
    carriedLiveText_.clear();
    carriedLiveCursor_ = 0;
    carriedLiveAnchor_ = 0;
    undoBase_.reset();
    baseUnarrived_ = false;
    unarrivedCommitted_.clear();
}

void CompositionSurroundingFreeze::restoreContext(const std::string& text,
                                                  int cursor) {
    const SurroundingSnapshot snapshot =
        buildSurroundingSnapshot(text, cursor, cursor, "");
    state_ = State::Frozen;
    text_ = snapshot.text;
    cursor_ = snapshot.anchor;
    baseCursor_ = snapshot.anchor;
    carriedLiveText_.clear();
    carriedLiveCursor_ = 0;
    carriedLiveAnchor_ = 0;
    undoBase_ = snapshot;
    // 復元した文脈は確定時の値なので、未着の記録は持たない
    baseUnarrived_ = false;
    unarrivedCommitted_.clear();
}

bool CompositionSurroundingFreeze::fallbackBaseCoversPartialCommits(
    const SurroundingSnapshot& base) const {
    if (unarrivedCommitted_.empty()) {
        return true;
    }
    std::vector<std::string> basePoints;
    std::vector<std::string> committedPoints;
    if (!splitCodePoints(base.text, &basePoints) ||
        !splitCodePoints(unarrivedCommitted_, &committedPoints) ||
        base.anchor < static_cast<int>(committedPoints.size()) ||
        base.anchor > static_cast<int>(basePoints.size())) {
        return false;
    }
    return std::equal(committedPoints.begin(), committedPoints.end(),
                      basePoints.begin() + base.anchor -
                          static_cast<std::ptrdiff_t>(committedPoints.size()));
}

// 判定順と各引数の意味はヘッダの宣言を参照する
std::optional<SurroundingSnapshot> fallbackUndoBase(
    bool liveAvailable, bool surroundingCapable, const std::string& liveText,
    int liveCursor, int liveAnchor, const std::string& preeditText,
    int preeditCursorCp) {
    if (!surroundingCapable) {
        return std::nullopt;
    }
    if (!liveAvailable) {
        return SurroundingSnapshot{std::string(), 0};
    }
    std::vector<std::string> livePoints;
    if (!splitCodePoints(liveText, &livePoints)) {
        return std::nullopt;
    }
    const int liveLen = static_cast<int>(livePoints.size());
    if (liveCursor < 0 || liveCursor > liveLen || liveCursor != liveAnchor) {
        return std::nullopt;
    }
    if (!preeditText.empty()) {
        std::vector<std::string> preeditPoints;
        if (!splitCodePoints(preeditText, &preeditPoints)) {
            return std::nullopt;
        }
        const int preeditLen = static_cast<int>(preeditPoints.size());
        const int preeditCursor =
            preeditCursorCp < 0 ? preeditLen : preeditCursorCp;
        if (preeditCursor >= 0 && preeditCursor <= preeditLen) {
            const int start = liveCursor - preeditCursor;
            const int end = liveCursor + (preeditLen - preeditCursor);
            if (start >= 0 && end <= liveLen) {
                bool matches = true;
                for (int i = 0; i < preeditLen; ++i) {
                    if (livePoints[start + i] != preeditPoints[i]) {
                        matches = false;
                        break;
                    }
                }
                if (matches) {
                    std::string text;
                    for (int i = 0; i < start; ++i) {
                        text += livePoints[i];
                    }
                    for (int i = end; i < liveLen; ++i) {
                        text += livePoints[i];
                    }
                    return SurroundingSnapshot{text, start};
                }
            }
        }
    }
    return SurroundingSnapshot{liveText, liveCursor};
}

std::optional<LastCommitWindow> makeLastCommitWindow(
    const std::string& preCommitText, int preCommitCursor, int preCommitAnchor,
    const std::string& committedText, bool rejectNonBmp) {
    return makeLastCommitWindow(preCommitText, preCommitCursor, preCommitAnchor,
                                committedText, rejectNonBmp, preCommitText,
                                preCommitCursor, preCommitAnchor);
}

std::optional<LastCommitWindow> makeLastCommitWindow(
    const std::string& preCommitText, int preCommitCursor, int preCommitAnchor,
    const std::string& committedText, bool rejectNonBmp,
    const std::string& preCommitLiveText, int preCommitLiveCursor,
    int preCommitLiveAnchor) {
    if (committedText.empty() || preCommitCursor != preCommitAnchor) {
        return std::nullopt;
    }
    std::vector<std::string> prePoints;
    std::vector<std::string> commitPoints;
    if (!splitCodePoints(preCommitText, &prePoints) ||
        !splitCodePoints(committedText, &commitPoints)) {
        return std::nullopt;
    }
    const int preCount = static_cast<int>(prePoints.size());
    if (preCommitCursor < 0 || preCommitCursor > preCount) {
        return std::nullopt;
    }
    if (rejectNonBmp && (hasNonBmp(prePoints) || hasNonBmp(commitPoints))) {
        return std::nullopt;
    }

    std::string expected;
    expected.reserve(preCommitText.size() + committedText.size());
    for (int i = 0; i < preCommitCursor; ++i) {
        expected += prePoints[static_cast<std::size_t>(i)];
    }
    expected += committedText;
    for (int i = preCommitCursor; i < preCount; ++i) {
        expected += prePoints[static_cast<std::size_t>(i)];
    }

    const int deleteCount = static_cast<int>(commitPoints.size());
    const int expectedCursor = preCommitCursor + deleteCount;
    LastCommitWindow window;
    window.committedText = committedText;
    window.deleteCodePoints = deleteCount;
    window.expectedPostCommitText = std::move(expected);
    window.expectedPostCommitCursor = expectedCursor;
    window.preCommitLiveText = preCommitLiveText;
    window.preCommitLiveCursor = preCommitLiveCursor;
    window.preCommitLiveAnchor = preCommitLiveAnchor;
    return window;
}

bool matchesPostCommitSurrounding(const LastCommitWindow& window,
                                  const std::string& liveText, int liveCursor,
                                  int liveAnchor, bool rejectNonBmp) {
    if (liveCursor != liveAnchor) {
        return false;
    }
    std::vector<std::string> livePoints;
    if (!splitCodePoints(liveText, &livePoints)) {
        return false;
    }
    if (rejectNonBmp && hasNonBmp(livePoints)) {
        return false;
    }
    return liveText == window.expectedPostCommitText &&
           liveCursor == window.expectedPostCommitCursor;
}

bool isStalePreCommitSurrounding(const LastCommitWindow& window,
                                 const std::string& liveText, int liveCursor,
                                 int liveAnchor) {
    return liveText == window.preCommitLiveText &&
           liveCursor == window.preCommitLiveCursor &&
           liveAnchor == window.preCommitLiveAnchor;
}

}  // namespace hazkey::frontend
