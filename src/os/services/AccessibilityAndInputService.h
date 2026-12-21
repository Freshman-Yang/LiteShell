#pragma once

#include <cstdint>

namespace liteshell::os {

struct AccessibilitySettingsSnapshot {
    bool sticky_keys_on = false;
    bool sticky_keys_hotkey = false;
    bool sticky_keys_audible = false;

    bool filter_keys_on = false;
    bool filter_keys_hotkey = false;

    bool toggle_keys_on = false;
    bool toggle_keys_hotkey = false;

    bool high_contrast_on = false;
    bool high_contrast_hotkey = false;

    bool color_filter_active = false;
    bool color_filter_hotkey = false;

    bool operator==(const AccessibilitySettingsSnapshot&) const noexcept = default;
};

struct KeyboardAndMouseExtraSnapshot {
    uint32_t double_click_time_ms = 500u;
    uint32_t keyboard_delay = 1u;   // 0 (shortest) .. 3 (longest)
    uint32_t keyboard_speed = 31u;  // 0 (slowest)  .. 31 (fastest)
    int32_t caret_blink_rate_ms = 530; // -1 = disabled, otherwise 200..1200 ms

    bool operator==(const KeyboardAndMouseExtraSnapshot&) const noexcept = default;
};

[[nodiscard]] AccessibilitySettingsSnapshot QueryAccessibilitySettings() noexcept;
[[nodiscard]] bool SetStickyKeysOptions(bool enabled, bool hotkey_active, bool audible_feedback) noexcept;
[[nodiscard]] bool SetFilterKeysOptions(bool enabled, bool hotkey_active) noexcept;
[[nodiscard]] bool SetToggleKeysOptions(bool enabled, bool hotkey_active) noexcept;
[[nodiscard]] bool SetHighContrastHotkeyActive(bool hotkey_active) noexcept;
[[nodiscard]] bool SetColorFilterHotkeyEnabled(bool hotkey_enabled) noexcept;
[[nodiscard]] bool DisableColorFilterNow() noexcept;
[[nodiscard]] bool ToggleColorFilterIfHotkeyEnabled(bool* out_new_active = nullptr) noexcept;

[[nodiscard]] KeyboardAndMouseExtraSnapshot QueryKeyboardAndMouseExtras() noexcept;
[[nodiscard]] bool SetMouseDoubleClickTimeMs(uint32_t ms) noexcept;
[[nodiscard]] bool SetKeyboardRepeatDelay(uint32_t delay_0_to_3) noexcept;
[[nodiscard]] bool SetKeyboardRepeatSpeed(uint32_t speed_0_to_31) noexcept;
[[nodiscard]] bool SetCaretBlinkRateMs(int32_t ms_or_neg1) noexcept;

} // namespace liteshell::os
