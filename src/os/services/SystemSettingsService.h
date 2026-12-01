#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// System Settings Service (L1 LiteShell.OS)
// - Display CCD/GDI Advanced Controls (DPI Scale, HDR, DRR, Orientation, Primary)
// - Power Performance Overlay Modes & Screen/Sleep Timeouts
// ============================================================================

struct DisplayAdvancedInfo {
    std::wstring gdi_device_name;
    bool is_primary{false};
    uint32_t orientation{DMDO_DEFAULT}; // 0=0°, 1=90°, 2=180°, 3=270°
    bool dpi_supported{false};
    std::vector<uint32_t> dpi_values;   // e.g. {100, 125, 150, 175, 200, ...}
    uint32_t current_dpi_percent{100};
    uint32_t recommended_dpi_percent{100};
    bool hdr_supported{false};
    bool hdr_enabled{false};
    bool drr_supported{false};
    bool drr_enabled{false};
    uint32_t drr_virtual_hz{0};
    uint32_t drr_physical_hz{0};
};

[[nodiscard]] DisplayAdvancedInfo QueryDisplayAdvancedInfo(std::wstring_view gdi_device_name);
[[nodiscard]] bool SetDisplayDpiScale(std::wstring_view gdi_device_name, uint32_t target_dpi_percent);
[[nodiscard]] bool SetDisplayHdrEnabled(std::wstring_view gdi_device_name, bool enabled);
[[nodiscard]] bool SetDisplayDrrEnabled(std::wstring_view gdi_device_name, bool enabled);
[[nodiscard]] bool SetDisplayOrientation(
    std::wstring_view gdi_device_name,
    uint32_t new_orientation,
    DEVMODEW* out_prev_mode = nullptr);
[[nodiscard]] bool SetPrimaryDisplay(std::wstring_view gdi_device_name);

enum class PowerPerformanceMode : uint8_t {
    BestPowerEfficiency = 0,
    Balanced = 1,
    BestPerformance = 2,
};

struct PowerSettingsSnapshot {
    bool overlay_supported{false};
    bool split_mode_supported{false};
    PowerPerformanceMode mode{PowerPerformanceMode::Balanced};
    PowerPerformanceMode ac_mode{PowerPerformanceMode::Balanced};
    PowerPerformanceMode dc_mode{PowerPerformanceMode::Balanced};
    bool has_battery{false};
    uint32_t ac_screen_timeout_sec{600};
    uint32_t dc_screen_timeout_sec{300};
    uint32_t ac_sleep_timeout_sec{1800};
    uint32_t dc_sleep_timeout_sec{600};
};

[[nodiscard]] PowerSettingsSnapshot QueryPowerSettings();
[[nodiscard]] bool SetPowerPerformanceMode(PowerPerformanceMode mode);
[[nodiscard]] bool SetPowerPerformanceModeForSource(bool on_battery, PowerPerformanceMode mode);
[[nodiscard]] bool SetScreenTimeoutSeconds(bool on_battery, uint32_t seconds);
[[nodiscard]] bool SetSleepTimeoutSeconds(bool on_battery, uint32_t seconds);

} // namespace liteshell::os

namespace liteshell {
using os::DisplayAdvancedInfo;
using os::PowerPerformanceMode;
using os::PowerSettingsSnapshot;
using os::QueryDisplayAdvancedInfo;
using os::QueryPowerSettings;
using os::SetDisplayDpiScale;
using os::SetDisplayDrrEnabled;
using os::SetDisplayHdrEnabled;
using os::SetDisplayOrientation;
using os::SetPowerPerformanceMode;
using os::SetPowerPerformanceModeForSource;
using os::SetPrimaryDisplay;
using os::SetScreenTimeoutSeconds;
using os::SetSleepTimeoutSeconds;
} // namespace liteshell
