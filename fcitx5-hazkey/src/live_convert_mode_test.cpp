/**
 * @file live_convert_mode_test.cpp
 * @brief ライブ変換トグルのモード遷移と復帰先の記憶を検証する
 */

#include <cassert>
#include <iostream>
#include "config.pb.h"
#include "live_convert_mode.h"

using M = hazkey::config::Profile_AutoConvertMode;

/**
 * @brief 現在モードと記憶モードから、次モードと更新後の記憶モードを表で確認する
 * @return 常に零
 */
int main() {
    /// 遷移の一件分
    struct Case {
        M current;           ///< 現在モード
        M rememberedBefore;  ///< 切替前の記憶モード
        M expectedNext;      ///< 期待する次モード
        M expectedRemembered;///< 期待する更新後の記憶モード
        const char* name;    ///< 検証表示用の名前
    };
    const Case cases[] = {
        // 無効時は記憶済みの有効モードへ戻る
        {M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         "DISABLED + remembered=ALWAYS -> ALWAYS"},
        // 有効化中の無効化は現在モードを記憶する
        {M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         "ALWAYS -> DISABLED, remembered=ALWAYS"},
        {M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_ALWAYS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         "FOR_MULTIPLE_CHARS -> DISABLED, remembered=FOR_MULTIPLE_CHARS"},
        // ALWAYSとFOR_MULTIPLE_CHARSは互いに直接遷移せず、無効を挟んで復帰する
        {M::Profile_AutoConvertMode_AUTO_CONVERT_DISABLED,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         M::Profile_AutoConvertMode_AUTO_CONVERT_FOR_MULTIPLE_CHARS,
         "DISABLED + remembered=FOR_MULTIPLE_CHARS -> FOR_MULTIPLE_CHARS"},
    };
    for (const auto& tc : cases) {
        M remembered = tc.rememberedBefore;
        const M next = fcitx::computeNextAutoConvertMode(tc.current, remembered);
        assert(next == tc.expectedNext);
        assert(remembered == tc.expectedRemembered);
        std::cout << "[PASS] " << tc.name << "\n";
    }
    return 0;
}
