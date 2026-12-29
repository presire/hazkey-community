/**
 * @file hazkey_ui.cpp
 * @brief hazkey_ui.hの実装
 *
 * 公開APIの仕様はヘッダ (hazkey_ui.h) を参照のこと
 * 本ファイルには描画処理と匿名名前空間内の内部ヘルパのみを実装する
 */

#include "hazkey_ui.h"
#include <algorithm>
#include "candidate_annotation.h"
#include "hazkey_candidate_selection.h"
#include "hazkey_utf8.h"

// 理由は、hazkey_state.cppを参照:
// IBUS_ATTR_TYPE_HINTマクロは IBus 1.5.33以降にのみ存在するため、無条件の下線に加えて利用可能な場合にだけ付与する
#if IBUS_CHECK_VERSION(1, 5, 33)
#define HAZKEY_IBUS_HAS_ATTR_TYPE_HINT 1
#else
#define HAZKEY_IBUS_HAS_ATTR_TYPE_HINT 0
#endif

/** @brief IBusフロントエンドの描画と入力状態を担う名前空間 */
namespace hazkey::ibus {

namespace {

/**
 * @brief エンジン自身のドメインでメッセージを翻訳する
 *
 * @param messageId 翻訳対象のメッセージID
 * @return 翻訳済み文字列
 * @note 状態機械と同じドメイン (ibus-hazkey-community) でgettext検索する
 */
const char* tr(const char* messageId) {
    return g_dgettext("ibus-hazkey-community", messageId);
}

/**
 * @brief IBus候補テーブルのスロット用選択ラベルを返す
 *
 * FcitxのdefaultSelectionKeys (1..9, 0) を再現し、それ以外のスロットには意図的にラベルを付けない
 *
 * @param localIndex ページ内でのローカル番号
 * @return 対応する選択ラベル (範囲外は空文字列)
 * @note 描画層がロジック側クラスに依存しないよう描画層内にローカルに保持している
 */
std::string selectionLabelForIndex(int localIndex) {
    if (localIndex >= 0 && localIndex < kCandidateSelectionLabelCount - 1) {
        return std::to_string(localIndex + 1);
    }
    if (localIndex == kCandidateSelectionLabelCount - 1) {
        return "0";
    }
    return "";
}

/**
 * @brief 上下の補助テキストを空白区切りで連結する
 *
 * HazkeyState::joinAuxiliaryText()と同じ内容であり、両方が非空の場合のみ空白1つで連結する
 *
 * @param auxUp    上段の補助テキスト
 * @param auxDown  下段の補助テキスト
 * @return 連結後の補助テキスト (片方が空ならもう片方をそのまま返す)
 */
std::string joinAuxiliaryText(const std::string& auxUp,
                              const std::string& auxDown) {
    if (auxUp.empty()) {
        return auxDown;
    }
    if (auxDown.empty()) {
        return auxUp;
    }
    return auxUp + " " + auxDown;
}

/** @brief 訂正候補の注記の文字色 (灰色) */
constexpr guint kTypoAnnotationColor = 0x808080;

}  // namespace

LookupDisplayText lookupDisplayText(const std::string& text,
                                    bool isTypoCorrection,
                                    const std::string& annotation,
                                    int annotationAlignColumns) {
    LookupDisplayText display;
    display.text = makeValidUtf8(text);
    const std::string validAnnotation = makeValidUtf8(annotation);
    if (!isTypoCorrection || validAnnotation.empty()) {
        return display;
    }
    display.text +=
        hazkey::frontend::annotationGap(display.text, annotationAlignColumns);
    display.annotationStart = g_utf8_strlen(display.text.c_str(), -1);
    display.text += validAnnotation;
    display.annotationEnd = g_utf8_strlen(display.text.c_str(), -1);
    return display;
}

HazkeyUi::HazkeyUi(IBusEngine* engine) : engine_(engine) {}


HazkeyUi::~HazkeyUi() {
    // ここで保持するIBus/GObjectメンバは、意図的にunrefしない:
    // 最後のshared_ptrが解放された時にワーカースレッド上で破棄される可能性があるため
    // 解放は、retire() (メインループ) が担当する
    if (!retired_) {
        g_warning("hazkey: HazkeyUi destroyed without retire(); IBus objects leaked");
    }
}

void HazkeyUi::retire() {
    retired_ = true;
    propertiesRegistered_ = false;
    g_clear_object(&lookupTable_);
    g_clear_object(&inputModeProperty_);
    g_clear_object(&zenzaiProperty_);
    g_clear_object(&liveConvertProperty_);
    g_clear_object(&propertyList_);
}

void HazkeyUi::setSecureInput(bool secure) {
    const bool entering = secure && !secureInput_;
    secureInput_ = secure;
    if (retired_ || !entering) {
        return;
    }
    ibus_engine_hide_preedit_text(engine_);
    ibus_engine_hide_auxiliary_text(engine_);
    snapshot_.visible = false;
    ibus_engine_hide_lookup_table(engine_);
}

void HazkeyUi::updatePreeditSelection(const std::string& text,
                                      glong selectionLen) {
    if (retired_ || secureInput_) {
        return;
    }
    const std::string validText = makeValidUtf8(text);
    IBusText* t = ibus_text_new_from_string(validText.c_str());
    if (selectionLen > 0) {
#if HAZKEY_IBUS_HAS_ATTR_TYPE_HINT
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_HINT,
                                   IBUS_ATTR_PREEDIT_SELECTION, 0,
                                   static_cast<guint>(selectionLen));
#endif
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_UNDERLINE,
                                   IBUS_ATTR_UNDERLINE_SINGLE, 0,
                                   static_cast<guint>(selectionLen));
    }
    showPreedit(t, 0);
}

void HazkeyUi::updatePreeditRange(const std::string& text, glong startChar,
                                  glong endChar, guint cursorChar,
                                  glong pinnedLen) {
    if (retired_ || secureInput_) {
        return;
    }
    const std::string validText = makeValidUtf8(text);
    IBusText* t = ibus_text_new_from_string(validText.c_str());
    if (endChar > startChar) {
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_UNDERLINE,
                                   IBUS_ATTR_UNDERLINE_SINGLE,
                                   static_cast<guint>(startChar),
                                   static_cast<guint>(endChar));
    }
    if (pinnedLen > 0) {
        // IBusのWaylandクライアントは、この背景色と文字色の組を装飾として認識する
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_BACKGROUND, 0xC8C8F0, 0,
                                   static_cast<guint>(pinnedLen));
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_FOREGROUND, 0x000000, 0,
                                   static_cast<guint>(pinnedLen));
    }
    showPreedit(t, cursorChar);
}

void HazkeyUi::updatePreeditHighlighted(const std::string& text) {
    if (retired_ || secureInput_) {
        return;
    }
    const std::string validText = makeValidUtf8(text);
    IBusText* t = ibus_text_new_from_string(validText.c_str());
    const glong charLen = g_utf8_strlen(validText.c_str(), -1);
    if (charLen > 0) {
#if HAZKEY_IBUS_HAS_ATTR_TYPE_HINT
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_HINT,
                                   IBUS_ATTR_PREEDIT_SELECTION, 0,
                                   static_cast<guint>(charLen));
#endif
        ibus_text_append_attribute(t, IBUS_ATTR_TYPE_UNDERLINE,
                                   IBUS_ATTR_UNDERLINE_SINGLE, 0,
                                   static_cast<guint>(charLen));
    }
    showPreedit(t, 0);
}

void HazkeyUi::showPreedit(IBusText* text, guint cursorChar) {
    // 離脱後のCommitTextは元の入力欄へ届かないため、離脱時の確定はIBusとクライアントに任せる
    ibus_engine_update_preedit_text_with_mode(engine_, text, cursorChar, TRUE,
                                              IBUS_ENGINE_PREEDIT_COMMIT);
}

void HazkeyUi::hidePreedit() {
    if (retired_) {
        return;
    }
    ibus_engine_hide_preedit_text(engine_);
}

void HazkeyUi::commitText(const std::string& text) {
    if (retired_ || secureInput_) {
        return;
    }
    const std::string validText = makeValidUtf8(text);
    IBusText* t = ibus_text_new_from_string(validText.c_str());
    ibus_engine_commit_text(engine_, t);
}

void HazkeyUi::deleteSurroundingText(gint offset, guint nchars) {
    if (retired_ || secureInput_ || nchars == 0) {
        return;
    }
    ibus_engine_delete_surrounding_text(engine_, offset, nchars);
}

void HazkeyUi::updateLookupTable(const std::vector<LookupCandidate>& candidates,
                                 int pageSize, int cursorIndex, int generation) {
    if (retired_ || secureInput_) {
        return;
    }
    g_clear_object(&lookupTable_);
    if (candidates.empty() || pageSize <= 0) {
        snapshot_ = LookupSnapshot{};
        snapshot_.generation = generation;
        ibus_engine_hide_lookup_table(engine_);
        return;
    }
    pageSize = clampCandidatePageSize(pageSize);
    std::vector<LookupCandidate> validCandidates = candidates;
    for (auto& candidate : validCandidates) {
        candidate.text = makeValidUtf8(candidate.text);
    }
    IBusLookupTable* table = ibus_lookup_table_new(
        static_cast<guint>(pageSize), 0, FALSE, FALSE);
    ibus_lookup_table_set_orientation(table, IBUS_ORIENTATION_VERTICAL);
    const std::string annotation = tr("*[Correction]*");
    // 訂正候補の注記を、最も長い訂正候補の表記の後ろで揃える
    int annotationAlignColumns = 0;
    for (const auto& c : validCandidates) {
        if (c.isTypoCorrection) {
            annotationAlignColumns =
                std::max(annotationAlignColumns,
                         hazkey::frontend::displayColumns(c.text));
        }
    }
    for (const auto& c : validCandidates) {
        const LookupDisplayText display = lookupDisplayText(
            c.text, c.isTypoCorrection, annotation, annotationAlignColumns);
        IBusText* t = ibus_text_new_from_string(display.text.c_str());
        if (display.annotationEnd > display.annotationStart) {
            ibus_text_append_attribute(
                t, IBUS_ATTR_TYPE_FOREGROUND, kTypoAnnotationColor,
                static_cast<guint>(display.annotationStart),
                static_cast<guint>(display.annotationEnd));
        }
        ibus_lookup_table_append_candidate(table, t);
    }
    const int effectiveCursor = cursorIndex >= 0 ? cursorIndex : 0;
    const int pageStart = (effectiveCursor / pageSize) * pageSize;
    for (int i = pageStart;
         i < std::min(static_cast<int>(validCandidates.size()),
                      pageStart + pageSize);
         ++i) {
        ibus_lookup_table_set_label(
            table, i,
            ibus_text_new_from_string(
                selectionLabelForIndex(i - pageStart).c_str()));
    }
    g_object_ref_sink(table);
    lookupTable_ = table;

    const guint n = static_cast<guint>(validCandidates.size());
    guint pos = 0;
    if (cursorIndex >= 0 && static_cast<guint>(cursorIndex) < n) {
        pos = static_cast<guint>(cursorIndex);
    }
    ibus_lookup_table_set_cursor_pos(table, pos);
    ibus_lookup_table_set_cursor_visible(table, cursorIndex >= 0);
    ibus_engine_update_lookup_table(engine_, table, TRUE);

    snapshot_ = LookupSnapshot{};
    snapshot_.generation = generation;
    snapshot_.pageSize = pageSize;
    snapshot_.total = static_cast<int>(n);
    snapshot_.cursorPos = cursorIndex;
    snapshot_.visible = true;
    snapshot_.pageStart = pageStart;
}

void HazkeyUi::hideLookupTable(int generation) {
    if (retired_) {
        return;
    }
    g_clear_object(&lookupTable_);
    snapshot_ = LookupSnapshot{};
    snapshot_.generation = generation;
    ibus_engine_hide_lookup_table(engine_);
}

void HazkeyUi::updateAuxiliaryTextPlain(const std::string& text) {
    if (retired_ || secureInput_) {
        return;
    }
    const std::string validText = makeValidUtf8(text);
    IBusText* aux = ibus_text_new_from_string(validText.c_str());
    ibus_engine_update_auxiliary_text(engine_, aux, !validText.empty());
}

void HazkeyUi::updateAuxiliaryTextWithCursor(const std::string& auxUp,
                                             glong underlineStart,
                                             glong underlineEnd,
                                             const std::string& auxDown) {
    if (retired_ || secureInput_) {
        return;
    }
    const std::string text = joinAuxiliaryText(makeValidUtf8(auxUp),
                                               makeValidUtf8(auxDown));
    IBusText* aux = ibus_text_new_from_string(text.c_str());
    if (underlineStart >= 0 && underlineEnd > underlineStart) {
        ibus_text_append_attribute(aux, IBUS_ATTR_TYPE_UNDERLINE,
                                   IBUS_ATTR_UNDERLINE_SINGLE,
                                   static_cast<guint>(underlineStart),
                                   static_cast<guint>(underlineEnd));
    }
    ibus_engine_update_auxiliary_text(engine_, aux, !text.empty());
}

void HazkeyUi::registerProperties(
    hazkey::commands::CurrentInputModeInfo::InputMode inputMode,
    bool zenzaiEnabled, bool liveConvertEnabled) {
    if (retired_) {
        return;
    }
    if (propertyList_ == nullptr) {
        propertyList_ = ibus_prop_list_new();
        g_object_ref_sink(propertyList_);
        inputModeProperty_ = ibus_property_new(
            "InputMode", PROP_TYPE_NORMAL, ibus_text_new_from_string(tr("あ")),
            nullptr, ibus_text_new_from_string(tr("Hiragana input")), TRUE, TRUE,
            PROP_STATE_UNCHECKED, nullptr);
        zenzaiProperty_ = ibus_property_new(
            "Zenzai", PROP_TYPE_TOGGLE,
            ibus_text_new_from_string(tr("Neural conversion")), nullptr,
            ibus_text_new_from_string(tr("Neural conversion disabled")), TRUE, TRUE,
            PROP_STATE_UNCHECKED, nullptr);
        liveConvertProperty_ = ibus_property_new(
            "LiveConvert", PROP_TYPE_TOGGLE,
            ibus_text_new_from_string(tr("Live conversion")), nullptr,
            ibus_text_new_from_string(tr("Live conversion disabled")), TRUE,
            TRUE, PROP_STATE_UNCHECKED, nullptr);
        g_object_ref_sink(inputModeProperty_);
        g_object_ref_sink(zenzaiProperty_);
        g_object_ref_sink(liveConvertProperty_);
        ibus_prop_list_append(propertyList_, inputModeProperty_);
        ibus_prop_list_append(propertyList_, zenzaiProperty_);
        ibus_prop_list_append(propertyList_, liveConvertProperty_);
    }
    // 先に状態を適用しておくことで、登録するリスト自体に反映済みの状態が載る
    // propertiesRegistered_を落としておけば、更新はオブジェクトへの反映だけになる
    propertiesRegistered_ = false;
    updateInputModeProperty(inputMode);
    updateZenzaiProperty(zenzaiEnabled);
    updateLiveConvertProperty(liveConvertEnabled);
    ibus_engine_register_properties(engine_, propertyList_);
    propertiesRegistered_ = true;
}

void HazkeyUi::reregisterPropertiesIfChanged(bool changed) {
    if (changed) {
        ibus_engine_register_properties(engine_, propertyList_);
    }
}

void HazkeyUi::updateInputModeProperty(
    hazkey::commands::CurrentInputModeInfo::InputMode inputMode) {
    if (retired_ || inputModeProperty_ == nullptr) {
        return;
    }
    const bool changed = inputMode != inputMode_;
    inputMode_ = inputMode;
    const char* label = "あ";
    const char* tooltip = "Hiragana input";
    if (inputMode == hazkey::commands::CurrentInputModeInfo::DIRECT) {
        label = "A";
        tooltip = "[Direct Input]";
    } else if (inputMode == hazkey::commands::CurrentInputModeInfo::FULLWIDTH_DIRECT) {
        label = "Ａ";
        tooltip = "[Fullwidth Direct Input]";
    }
    ibus_property_set_label(inputModeProperty_,
                            ibus_text_new_from_string(tr(label)));
    ibus_property_set_tooltip(inputModeProperty_,
                              ibus_text_new_from_string(tr(tooltip)));
    if (!propertiesRegistered_) {
        return;
    }
    ibus_engine_update_property(engine_, inputModeProperty_);
    reregisterPropertiesIfChanged(changed);
}

void HazkeyUi::updateZenzaiProperty(bool enabled) {
    if (retired_ || zenzaiProperty_ == nullptr) {
        return;
    }
    const bool changed = enabled != zenzaiChecked_;
    zenzaiChecked_ = enabled;
    ibus_property_set_state(zenzaiProperty_,
                            enabled ? PROP_STATE_CHECKED
                                    : PROP_STATE_UNCHECKED);
    ibus_property_set_tooltip(
        zenzaiProperty_,
        ibus_text_new_from_string(
            tr(enabled ? "Neural conversion enabled" : "Neural conversion disabled")));
    if (!propertiesRegistered_) {
        return;
    }
    ibus_engine_update_property(engine_, zenzaiProperty_);
    reregisterPropertiesIfChanged(changed);
}

void HazkeyUi::updateLiveConvertProperty(bool enabled) {
    if (retired_ || liveConvertProperty_ == nullptr) {
        return;
    }
    const bool changed = enabled != liveConvertChecked_;
    liveConvertChecked_ = enabled;
    ibus_property_set_state(liveConvertProperty_,
                            enabled ? PROP_STATE_CHECKED
                                    : PROP_STATE_UNCHECKED);
    ibus_property_set_tooltip(
        liveConvertProperty_,
        ibus_text_new_from_string(tr(enabled ? "Live conversion enabled"
                                             : "Live conversion disabled")));
    if (!propertiesRegistered_) {
        return;
    }
    ibus_engine_update_property(engine_, liveConvertProperty_);
    reregisterPropertiesIfChanged(changed);
}

void HazkeyUi::requestSurroundingText() {
    if (retired_ || secureInput_) {
        return;
    }
    ibus_engine_get_surrounding_text(engine_, nullptr, nullptr, nullptr);
}

void HazkeyUi::forwardKeyEvent(guint keyval, guint keycode, guint state) {
    if (retired_) {
        return;
    }
    ibus_engine_forward_key_event(engine_, keyval, keycode, state);
}

}  // namespace hazkey::ibus
