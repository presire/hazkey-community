#include "jis_kana_key.h"

namespace hazkey::frontend {

namespace {

constexpr uint32_t kKeysymZero = 0x0030;       ///< 0
constexpr uint32_t kKeysymBackslash = 0x005C;  ///< backslash
constexpr uint32_t kKeysymBar = 0x007C;        ///< bar
constexpr uint32_t kKeysymYen = 0x00A5;        ///< yen

constexpr uint32_t kEvdevKeyZero = 11;  ///< KEY_0
constexpr uint32_t kEvdevKeyRo = 89;    ///< KEY_RO
constexpr uint32_t kEvdevKeyYen = 124;  ///< KEY_YEN

}  // namespace

hazkey::commands::InputChar::JisKanaKey jisKanaKeyFor(uint32_t keysym,
                                                      uint32_t evdevKeycode,
                                                      bool shift) {
    using hazkey::commands::InputChar;
    if (evdevKeycode == kEvdevKeyRo && keysym == kKeysymBackslash) {
        return InputChar::JIS_KANA_KEY_RO;
    }
    if (evdevKeycode == kEvdevKeyZero && keysym == kKeysymZero && shift) {
        return InputChar::JIS_KANA_KEY_WO;
    }
    if (evdevKeycode == kEvdevKeyYen &&
        (keysym == kKeysymYen || keysym == kKeysymBar)) {
        return InputChar::JIS_KANA_KEY_YEN;
    }
    return InputChar::JIS_KANA_KEY_UNSPECIFIED;
}

bool jisKanaKeymapEnabled(const hazkey::config::Profile& profile) {
    for (const auto& keymap : profile.enabled_keymaps()) {
        // サーバと同じく、組み込みキーマップはファイル名で選び、空の場合は名前で選ぶ
        const auto& identifier =
            keymap.filename().empty() ? keymap.name() : keymap.filename();
        if (keymap.is_built_in() && identifier == "JIS Kana") {
            return true;
        }
    }
    return false;
}

bool kanaDigitRowInputEnabled(const hazkey::config::Profile& profile) {
    if (profile.has_kana_digit_row_input() && !profile.kana_digit_row_input()) {
        return false;
    }
    return jisKanaKeymapEnabled(profile);
}

}  // namespace hazkey::frontend
