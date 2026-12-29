/**
 * @file jis_kana_key.h
 * @brief JISかな配列のキーの種類と、候補の選択中の数字段の扱いを判定する
 *
 * [ろ]キーと[¥]キーは同じ文字が届く場合があり、[Shift] + [0]キーは配列により[Shift]なしと同じ文字が届く
 * そのため、keysymと物理キーの番号の組で見分ける
 * Fcitx 5とIBusのキー値は、どちらもX11のkeysymと同じ値である
 *
 * @note Fcitx 5、IBus、GLibの型を使わない純粋関数のみを置く
 */

#ifndef HAZKEY_JIS_KANA_KEY_H
#define HAZKEY_JIS_KANA_KEY_H

#include <cstdint>

#include "commands.pb.h"
#include "config.pb.h"

namespace hazkey::frontend {

/**
 * @brief JISかな配列のキーの種類を返す
 * @param keysym 正規化前のkeysym
 * @param evdevKeycode evdevのキー番号 (XKBの番号から8を引いた値、不明な場合は0)
 * @param shift [Shift]キーが押されている場合はtrue
 * @return [ろ]・[Shift] + [0]・[¥]に該当する種類、それ以外はJIS_KANA_KEY_UNSPECIFIED
 */
hazkey::commands::InputChar::JisKanaKey jisKanaKeyFor(uint32_t keysym,
                                                      uint32_t evdevKeycode,
                                                      bool shift);

/**
 * @brief 組み込みの「JIS Kana」が有効かを返す
 * @param profile サーバから読み込んだプロファイル
 * @return 組み込みの「JIS Kana」が有効であればtrue
 */
bool jisKanaKeymapEnabled(const hazkey::config::Profile& profile);

/**
 * @brief 候補の選択中も、メインキーの数字段でかなを入力するかを返す
 * @param profile サーバから読み込んだプロファイル
 * @return 組み込みの「JIS Kana」が有効で、kana_digit_row_inputがfalseでなければtrue
 */
bool kanaDigitRowInputEnabled(const hazkey::config::Profile& profile);

}  // namespace hazkey::frontend

#endif  // HAZKEY_JIS_KANA_KEY_H
