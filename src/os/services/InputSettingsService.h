#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Input, Language & Microsoft CHS IME Settings Service (L1 LiteShell.OS)
// - Strictly on-demand queries with zero boot footprint.
// - Manages Windows input languages / keyboards / TIPs via input.dll &
//   HKCU\Control Panel\International\User Profile (no UWP SystemSettings).
// - Manages system keyboard options (Per-App Input Method SPI, Default Override)
//   and Microsoft Pinyin / Wubi settings under InputMethod\Settings\CHS.
// - Provides safe hung-guarded foreground IME conversion queries/toggles
//   (Chinese/English, Full/Half-width, Chinese/English punctuation).
// ============================================================================

struct InputProfileEntry {
    std::wstring id;            // e.g. "0804:{81D4E9C9-...}{FA550B04-...}" or "0409:00000409"
    std::wstring display_name;  // Localized keyboard/IME name from input.dll
    std::wstring language_tag;  // BCP-47 tag, e.g. "zh-Hans-CN", "en-US"
    std::wstring language_name; // Localized language display name
    uint16_t lang_id{0};
    bool is_default{false};
    bool is_ime{false};
};

struct InputLanguageCatalogGroup {
    uint16_t lang_id{0};
    std::wstring language_tag;
    std::wstring language_name;
    std::vector<InputProfileEntry> profiles;
};

enum class ChsEnglishSwitchKey : uint8_t {
    Shift = 0, // Default (REG_DWORD 0)
    Ctrl = 1,  // REG_DWORD 1
    None = 2,  // REG_DWORD 2
};

struct ChsImeSettings {
    bool pinyin_enabled{false};
    bool wubi_enabled{false};

    // Microsoft Pinyin / shared CHS settings (HKCU\Software\Microsoft\InputMethod\Settings\CHS)
    bool default_english_mode{false};                           // Default Mode: 0=Chinese, 1=English
    ChsEnglishSwitchKey english_switch_key{ChsEnglishSwitchKey::Shift}; // English Switch Key: 0=Shift, 1=Ctrl, 2=None
    bool half_width_by_default{true};                           // HalfWidthInputModeByDefault: 1=Half, 0=Full
    bool full_half_width_switch_key{false};                     // EnableFullHalfWidthSwitchKey (Shift+Space): 0=Off (Win11 default)
    bool english_punctuation_in_chinese{false};                 // UseEnglishPunctuationsInChineseInputMode: 0=Chinese, 1=English
    bool punctuation_switch_key{true};                          // EnableChineseEnglishPunctuationSwitch (Ctrl+.): 1=On
    bool traditional_output{false};                             // Output CharSet: 0=Simplified, 1=Traditional
    bool simp_trad_switch_key{true};                            // EnableSimplifiedTraditionalOutputSwitch (Ctrl+Shift+F): 1=On
    bool double_pinyin_enabled{false};                          // Enable Double Pinyin: 0=Full, 1=Double
    uint32_t double_pinyin_scheme{0};                           // DoublePinyinScheme: 0=Microsoft, 1=ZhinengABC, 2=Sogou, 3=Nature, >=10=Custom
    bool fuzzy_pinyin_enabled{false};                           // Enable Fuzzy Input: 0=Off
    bool cloud_candidate_enabled{true};                         // Enable Cloud Candidate: 1=On
    bool dynamic_ranking_enabled{true};                         // Enable Dynamic Candidate Ranking: 1=On
    bool self_learning_enabled{true};                           // Enable Self-learning: 1=On
    bool auto_correction_enabled{true};                         // Enable Auto Correction: 1=On
    uint32_t pinyin_max_candidates{5};                          // CandidateWindow\CHS\1\MaxCandidates (3..9)

    // Microsoft Wubi settings
    ChsEnglishSwitchKey wubi_english_switch_key{ChsEnglishSwitchKey::Shift}; // Wubi English Switch Key: 0=Shift, 1=Ctrl, 2=None
    bool wubi_pinyin_mix{false};                                // PinyinMixEnable: 0=Off, 1=On
    bool wubi_single_char_only{false};                          // Wubi Single Char Candidate: 0=Off, 1=On
    bool wubi_beep_enabled{true};                               // Wubi Beep Enable: 1=On
    uint32_t wubi_max_candidates{5};                            // CandidateWindow\CHS\2\MaxCandidates (3..9)
};

struct InputSettingsSnapshot {
    std::vector<InputProfileEntry> enabled_profiles;
    std::wstring default_override_id; // Empty => Use language list (recommended)
    bool per_app_input_method{false}; // SPI_GETTHREADLOCALINPUTSETTINGS
    ChsImeSettings chs_ime{};
};

struct ForegroundImeStatus {
    bool is_chinese_ime{false};
    bool is_chinese_mode{false};
    bool is_full_width{false};
    bool is_chinese_punctuation{false};
    bool has_active_tip{false};
    std::wstring active_profile_id; // e.g. "0804:{CLSID}{ProfileGUID}" when a TSF TIP is active
    HWND target_hwnd{nullptr};
    HWND ime_hwnd{nullptr};
    HKL current_hkl{nullptr};
};

// Queries current enabled input profiles, advanced keyboard options, and CHS IME settings.
[[nodiscard]] InputSettingsSnapshot QueryInputSettingsSnapshot();

// Lazily enumerates installable keyboards/IMEs grouped by common languages + current user languages.
[[nodiscard]] std::vector<InputLanguageCatalogGroup> QueryAvailableInputCatalog();

// Input language & keyboard/IME list mutations
[[nodiscard]] bool AddInputProfile(std::wstring_view tip_id, std::wstring_view language_tag);
[[nodiscard]] bool RemoveInputProfile(std::wstring_view tip_id);
[[nodiscard]] bool SetDefaultInputProfile(std::wstring_view tip_id);

// Advanced system keyboard options
[[nodiscard]] bool SetInputMethodOverride(std::wstring_view tip_id);
[[nodiscard]] bool SetPerAppInputMethod(bool enabled);

// Microsoft CHS IME (Pinyin / Wubi) live settings
[[nodiscard]] bool SetChsImeDwordSetting(std::wstring_view value_name, uint32_t value);
[[nodiscard]] bool SetChsCandidateWindowMaxCandidates(bool is_wubi, uint32_t max_candidates);

// Classic Win32 dialogs complementary to LiteShell Settings
void LaunchAdvancedKeySettings();
void LaunchKeyboardProperties();
void LaunchRegionSettings();

// Foreground IME conversion mode queries & live toggles (Taskbar IME right-click menu)
[[nodiscard]] ForegroundImeStatus QueryForegroundImeStatus(HWND target_hwnd) noexcept;
[[nodiscard]] bool SetForegroundImeChineseMode(HWND target_hwnd, bool chinese_mode) noexcept;
[[nodiscard]] bool SetForegroundImeFullWidth(HWND target_hwnd, bool full_width) noexcept;
[[nodiscard]] bool SetForegroundImeChinesePunctuation(HWND target_hwnd, bool chinese_punct) noexcept;
[[nodiscard]] bool SwitchForegroundToInputProfile(
    HWND target_hwnd,
    const InputProfileEntry& entry) noexcept;

} // namespace liteshell::os

namespace liteshell {
using os::AddInputProfile;
using os::ChsEnglishSwitchKey;
using os::ChsImeSettings;
using os::ForegroundImeStatus;
using os::InputLanguageCatalogGroup;
using os::InputProfileEntry;
using os::InputSettingsSnapshot;
using os::LaunchAdvancedKeySettings;
using os::LaunchKeyboardProperties;
using os::LaunchRegionSettings;
using os::QueryAvailableInputCatalog;
using os::QueryForegroundImeStatus;
using os::QueryInputSettingsSnapshot;
using os::RemoveInputProfile;
using os::SetChsCandidateWindowMaxCandidates;
using os::SetChsImeDwordSetting;
using os::SetDefaultInputProfile;
using os::SetForegroundImeChineseMode;
using os::SetForegroundImeChinesePunctuation;
using os::SetForegroundImeFullWidth;
using os::SetInputMethodOverride;
using os::SetPerAppInputMethod;
using os::SwitchForegroundToInputProfile;
} // namespace liteshell
