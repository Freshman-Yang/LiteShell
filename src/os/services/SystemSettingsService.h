#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// System Settings Service (L1 LiteShell.OS)
// - Display CCD/GDI Advanced Controls (DPI Scale, HDR, DRR, Orientation, Primary)
// - Power Performance Overlay Modes & Screen/Sleep Timeouts
// - Precision Touchpad Parameters (SPI / RawInput + Registry Fallback)
// - Printers & Scanners (Safe Read-Only Spooler SCM Check + Lazy winspool.drv)
// ============================================================================

struct DisplayColorProfileEntry {
    std::wstring file_name;    // Installed filename under spool\drivers\color, e.g. L"sRGB Color Space Profile.icm"
    std::wstring display_name; // Human-readable ICC description (desc/mluc), fallback to filename stem
};

struct DisplayAdvancedInfo {
    std::wstring gdi_device_name;
    bool is_primary{false};
    bool is_internal{false};            // Built-in laptop/tablet/handheld panel (eDP / LVDS / Internal)
    uint32_t orientation{DMDO_DEFAULT}; // 0=0°, 1=90°, 2=180°, 3=270°
    uint32_t preferred_width{0};        // Native preferred resolution (orientation-adjusted to match GDI DEVMODE)
    uint32_t preferred_height{0};
    bool dpi_supported{false};
    std::vector<uint32_t> dpi_values;   // e.g. {100, 125, 150, 175, 200, ...}
    uint32_t current_dpi_percent{100};
    uint32_t recommended_dpi_percent{100};
    bool hdr_supported{false};
    bool hdr_enabled{false};
    bool wcg_supported{false};          // Windows 11 Auto Color Management (ACM / WCG)
    bool wcg_enabled{false};
    bool drr_supported{false};
    bool drr_enabled{false};
    uint32_t drr_virtual_hz{0};
    uint32_t drr_physical_hz{0};
    std::wstring default_sdr_color_profile_file;
    std::wstring default_sdr_color_profile_name;
    std::vector<DisplayColorProfileEntry> sdr_color_profiles;
    std::wstring default_hdr_color_profile_file;
    std::wstring default_hdr_color_profile_name;
    std::vector<DisplayColorProfileEntry> hdr_color_profiles;
};

[[nodiscard]] DisplayAdvancedInfo QueryDisplayAdvancedInfo(std::wstring_view gdi_device_name);
[[nodiscard]] bool SetDisplayDpiScale(std::wstring_view gdi_device_name, uint32_t target_dpi_percent);
[[nodiscard]] bool SetDisplayHdrEnabled(std::wstring_view gdi_device_name, bool enabled);
[[nodiscard]] bool SetDisplayWcgEnabled(std::wstring_view gdi_device_name, bool enabled);
[[nodiscard]] bool SetDisplayColorProfileDefault(
    std::wstring_view gdi_device_name,
    std::wstring_view profile_file_name,
    bool is_hdr_profile);
[[nodiscard]] bool AddDisplayColorProfileAssociation(
    std::wstring_view gdi_device_name,
    std::wstring_view profile_file_or_path,
    bool is_hdr_profile,
    bool set_as_default = true);
[[nodiscard]] bool RemoveDisplayColorProfileAssociation(
    std::wstring_view gdi_device_name,
    std::wstring_view profile_file_name,
    bool is_hdr_profile);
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

enum class PowerButtonAction : uint8_t {
    DoNothing = 0,
    Sleep = 1,
    Hibernate = 2,
    ShutDown = 3,
};

struct PowerSettingsSnapshot {
    bool overlay_supported{false};
    bool split_mode_supported{false};
    bool active_scheme_is_balanced{true};
    std::wstring active_scheme_name;
    PowerPerformanceMode mode{PowerPerformanceMode::Balanced};
    PowerPerformanceMode ac_mode{PowerPerformanceMode::Balanced};
    PowerPerformanceMode dc_mode{PowerPerformanceMode::Balanced};
    bool has_battery{false};
    bool lid_present{false};
    bool hibernate_supported{false};
    bool power_button_supported{false};
    PowerButtonAction ac_power_button_action{PowerButtonAction::ShutDown};
    PowerButtonAction dc_power_button_action{PowerButtonAction::Sleep};
    PowerButtonAction ac_lid_close_action{PowerButtonAction::Sleep};
    PowerButtonAction dc_lid_close_action{PowerButtonAction::Sleep};
    uint32_t ac_screen_timeout_sec{600};
    uint32_t dc_screen_timeout_sec{300};
    uint32_t ac_sleep_timeout_sec{1800};
    uint32_t dc_sleep_timeout_sec{600};
    bool console_lock_supported{false};
    bool ac_console_lock{true};
    bool dc_console_lock{true};
    bool energy_saver_threshold_supported{false};
    uint32_t energy_saver_threshold_percent{30};
};

[[nodiscard]] PowerSettingsSnapshot QueryPowerSettings();
[[nodiscard]] bool SetPowerPerformanceMode(PowerPerformanceMode mode);
[[nodiscard]] bool SetPowerPerformanceModeForSource(bool on_battery, PowerPerformanceMode mode);
[[nodiscard]] bool SetScreenTimeoutSeconds(bool on_battery, uint32_t seconds);
[[nodiscard]] bool SetSleepTimeoutSeconds(bool on_battery, uint32_t seconds);
[[nodiscard]] bool SetPowerButtonAction(bool on_battery, PowerButtonAction action);
[[nodiscard]] bool SetLidCloseAction(bool on_battery, PowerButtonAction action);
[[nodiscard]] uint32_t QueryEnergySaverBatteryThresholdPercent();
[[nodiscard]] bool SetEnergySaverBatteryThresholdPercent(uint32_t percent);
[[nodiscard]] bool SetConsoleLockOnWake(
    bool on_battery,
    bool require_signin,
    bool* out_user_cancelled = nullptr);

// ============================================================================
// Precision Touchpad Settings
// ============================================================================

struct TouchpadSettingsSnapshot {
    bool present{false};
    bool spi_supported{false};
    bool enabled{true};
    bool allow_active_when_mouse_present{true};
    bool tap_enabled{true};
    bool tap_and_drag_enabled{true};
    bool two_finger_tap_enabled{true};
    bool pan_enabled{true};
    bool zoom_enabled{true};
    bool scroll_direction_reversed{false}; // false = down motion scrolls up (Win default), true = down motion scrolls down (traditional)
    uint32_t sensitivity_level{2};         // 0=MostSensitive, 1=High, 2=Medium, 3=Low, 4=LeastSensitive
    uint32_t cursor_speed{10};             // 1..20
    bool feedback_supported{false};
    bool feedback_enabled{false};

    bool operator==(const TouchpadSettingsSnapshot&) const noexcept = default;
};

[[nodiscard]] TouchpadSettingsSnapshot QueryTouchpadSettings();
[[nodiscard]] bool ApplyTouchpadSettings(const TouchpadSettingsSnapshot& next);

// ============================================================================
// Printers & Scanners
// ============================================================================

enum class SpoolerServiceState : uint8_t {
    Unknown = 0,
    Running = 1,
    Stopped = 2,
    Disabled = 3,
};

struct PrinterEntry {
    std::wstring name;
    std::wstring driver_name;
    std::wstring port_name;
    uint32_t status{0};
    uint32_t jobs_count{0};
    bool is_default{false};
    bool is_network{false};
    bool is_offline{false};
};

struct PrintersSnapshot {
    SpoolerServiceState spooler_state{SpoolerServiceState::Unknown};
    std::vector<PrinterEntry> printers;
};

[[nodiscard]] PrintersSnapshot QueryPrintersSnapshot();
[[nodiscard]] bool SetDefaultPrinterByName(std::wstring_view printer_name);
void LaunchPrinterAddWizard();
void LaunchPrinterQueue(std::wstring_view printer_name);
void LaunchPrinterPreferences(std::wstring_view printer_name);
void LaunchPrinterProperties(std::wstring_view printer_name);
void LaunchScannerWizard();

// ---------------------------------------------------------------------------
// Multi-display topology (QueryDisplayConfig / SetDisplayConfig)
// ---------------------------------------------------------------------------
enum class DisplayTopologyMode : uint8_t {
    Internal = 0, // PC screen only
    Clone    = 1, // Duplicate
    Extend   = 2, // Extend
    External = 3, // Second screen only
};

[[nodiscard]] uint32_t CountAvailableDisplayTargets() noexcept;
[[nodiscard]] DisplayTopologyMode QueryDisplayTopologyMode() noexcept;
[[nodiscard]] uint32_t ToSetDisplayConfigFlag(DisplayTopologyMode mode) noexcept;
[[nodiscard]] bool ApplyDisplayTopologyMode(DisplayTopologyMode mode) noexcept;

} // namespace liteshell::os

namespace liteshell {
using os::ApplyDisplayTopologyMode;
using os::ApplyTouchpadSettings;
using os::CountAvailableDisplayTargets;
using os::DisplayAdvancedInfo;
using os::DisplayTopologyMode;
using os::QueryDisplayTopologyMode;
using os::ToSetDisplayConfigFlag;
using os::LaunchPrinterAddWizard;
using os::LaunchPrinterPreferences;
using os::LaunchPrinterProperties;
using os::AddDisplayColorProfileAssociation;
using os::DisplayColorProfileEntry;
using os::LaunchPrinterQueue;
using os::LaunchScannerWizard;
using os::PowerButtonAction;
using os::PowerPerformanceMode;
using os::PowerSettingsSnapshot;
using os::PrinterEntry;
using os::PrintersSnapshot;
using os::QueryDisplayAdvancedInfo;
using os::QueryEnergySaverBatteryThresholdPercent;
using os::QueryPowerSettings;
using os::QueryPrintersSnapshot;
using os::QueryTouchpadSettings;
using os::RemoveDisplayColorProfileAssociation;
using os::SetConsoleLockOnWake;
using os::SetDefaultPrinterByName;
using os::SetDisplayColorProfileDefault;
using os::SetDisplayDpiScale;
using os::SetDisplayDrrEnabled;
using os::SetDisplayHdrEnabled;
using os::SetDisplayOrientation;
using os::SetDisplayWcgEnabled;
using os::SetEnergySaverBatteryThresholdPercent;
using os::SetLidCloseAction;
using os::SetPowerButtonAction;
using os::SetPowerPerformanceMode;
using os::SetPowerPerformanceModeForSource;
using os::SetPrimaryDisplay;
using os::SetScreenTimeoutSeconds;
using os::SetSleepTimeoutSeconds;
using os::SpoolerServiceState;
using os::TouchpadSettingsSnapshot;
} // namespace liteshell
