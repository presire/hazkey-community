#ifndef _FCITX5_HAZKEY_HAZKEY_PREEDIT_H_
#define _FCITX5_HAZKEY_HAZKEY_PREEDIT_H_

/**
 * @file hazkey_preedit.h
 * @brief Fcitx 5の入力パネルに対するpreedit表示と確定操作を宣言する
 */

#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>

namespace fcitx {

/**
 * @class HazkeyPreedit
 * @brief Fcitx 5の入力パネル上でpreeditの表示と確定を扱う
 *
 * 入力コンテキストのCapabilityFlag::Preeditの有無に応じ、
 * インラインのclientPreeditとパネル側のpreeditを使い分ける
 */
class HazkeyPreedit {
   public:
    /**
     * @brief 対象の入力コンテキストを参照して初期化する
     * @param ic 表示操作の対象となる入力コンテキスト (所有権は持たない)
     */
    HazkeyPreedit(InputContext *ic) : ic_(ic) {}

    /**
     * @brief 現在表示中のpreedit文字列を返す
     * @return 表示能力に応じたpreedit領域の文字列
     */
    std::string text() const;
    /**
     * @brief 確定時にアプリケーションへ送出するpreedit文字列を返す
     * @return クライアントpreedit表示に対応する場合はその確定用文字列、非対応時はIME側preeditの確定用文字列
     * @note 表示用のtext()ではなく、確定用のtoStringForCommit()を使用する
     */
    std::string commitText() const;
    /**
     * @brief 単一セグメントのpreeditを強調表示し、カーソルを先頭 (0) へ置く
     * @param text 表示する文字列
     */
    void setSimplePreeditHighlighted(const std::string &text);
    /**
     * @brief 単一セグメントのpreeditを下線表示する
     *
     * インライン表示ではUTF-8バイト末尾 (空文字列では0) へカーソルを置き、
     * 非インライン表示ではパネル側の仕様に合わせて未設定 (-1) を維持する
     *
     * @param text 表示する文字列
     * @param pinnedText 先頭に固定している表記 (textの先頭と一致する範囲を太字にする)
     */
    void setSimplePreedit(const std::string &text,
                          const std::string &pinnedText = "");
    /**
     * @brief 生かなのpreeditを下線表示し、指定したUTF-8バイト位置へカーソルを置く
     * @param text 表示する生かな文字列
     * @param caretByteOffset キャレットを置くUTF-8バイト位置
     */
    void setRawPreeditWithCaret(const std::string &text, int caretByteOffset);
    /**
     * @brief 複数セグメントのpreeditを文節位置に応じた装飾付きで表示する
     *
     * cursorSegmentより前を無装飾、一致する文節を強調、後ろを下線で表示する
     * cursorSegmentが負かつインライン表示のときはUTF-8バイト末尾へカーソルを置く
     *
     * @param texts 文節ごとの文字列一覧
     * @param cursorSegment 強調対象の文節位置 (負なら全セグメントを下線表示)
     */
    void setMultiSegmentPreedit(const std::vector<std::string> &texts,
                                int cursorSegment = 0);
    /**
     * @brief 構築済みのTextを表示能力に応じたpreedit領域へ反映する
     * @param text 設定するpreeditテキスト
     */
    void setPreedit(Text text);
    /** @brief 現在表示中のpreeditを確定文字列として入力先へ送る */
    void commitPreedit();

   private:
    InputContext *ic_;  ///< 非所有の入力コンテキスト参照
};

}  // namespace fcitx

#endif  // _FCITX5_HAZKEY_HAZKEY_PREEDIT_H_
