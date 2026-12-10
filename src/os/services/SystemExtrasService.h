#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// System Extras Service (L1 LiteShell.OS)
// Native Explorer-less system settings (x64 & ARM64, zero boot footprint):
// - Lock Screen Wallpaper (C++/WinRT LockScreen::SetImageFileAsync)
// - Mouse Essentials (SystemParametersInfoW)
// - Date & Time (Dynamic Time Zone + W32Time Resync)
// - System Proxy (HKCU Internet Settings + WinINet Refresh)
// - Device Specs, Rename This PC & Windows Activation (sppc.dll / changepk.exe)
// ============================================================================

// --- Lock Screen Wallpaper ---
struct LockScreenWallpaperInfo {
    std::wstring current_image_path;         // Decoded local path (original file, cached LockScreen.jpg, or built-in img)
    std::vector<std::wstring> recent_paths;  // Up to 5 recent/built-in lock screen image paths
    bool show_background_on_signin{true};    // !(DisableLogonBackgroundImage == 1 || HideLogonBackgroundImage == 1)
    bool signin_background_blur{true};       // !(DisableAcrylicBackgroundOnLogon == 1)
    bool available{true};
};

[[nodiscard]] LockScreenWallpaperInfo QueryLockScreenWallpaperInfo();
[[nodiscard]] bool SetLockScreenWallpaper(const std::wstring& image_path, std::wstring& out_error);
[[nodiscard]] bool SetShowLockScreenBackgroundOnSignIn(bool enable, bool* out_cancelled = nullptr);
[[nodiscard]] bool SetSignInBackgroundBlur(bool enable, bool* out_cancelled = nullptr);

// --- Mouse Essentials ---
struct MouseSettingsSnapshot {
    bool swap_buttons{false};               // false = Left primary, true = Right primary
    uint32_t pointer_speed{10};             // 1..20 (default 10)
    bool enhance_pointer_precision{true};   // Mouse acceleration
    uint32_t wheel_scroll_lines{3};         // 1..100, or 0xFFFFFFFF (WHEEL_PAGESCROLL = one screen)
};

[[nodiscard]] MouseSettingsSnapshot QueryMouseSettings();
[[nodiscard]] bool SetMouseSwapButtons(bool swap_buttons);
[[nodiscard]] bool SetMousePointerSpeed(uint32_t speed);
[[nodiscard]] bool SetMouseEnhancePrecision(bool enable);
[[nodiscard]] bool SetMouseWheelScrollLines(uint32_t lines);

// --- Date & Time ---
struct TimeZoneEntry {
    std::wstring key_name;
    std::wstring display_name;
    int32_t bias_minutes{0}; // Standard Windows bias (UTC = local + bias; e.g. UTC+8 -> -480)
    bool supports_dst{false};
};

struct DateTimeSnapshot {
    std::wstring current_tz_key;
    std::wstring current_tz_display;
    bool current_tz_supports_dst{false};
    bool auto_dst_enabled{true};
    std::wstring ntp_server;
    std::vector<TimeZoneEntry> time_zones;
};

[[nodiscard]] DateTimeSnapshot QueryDateTimeSnapshot();
[[nodiscard]] bool SetTimeZoneByKey(
    std::wstring_view tz_key,
    bool auto_dst,
    std::wstring& out_error);
[[nodiscard]] bool SyncSystemTimeNow(std::wstring& out_error);
void LaunchLegacyDateTimeDialog();

// --- System Proxy ---
struct SystemProxySnapshot {
    bool enabled{false};
    std::wstring server;      // e.g. "127.0.0.1:7890"
    std::wstring bypass_list; // Semicolon-separated list without "<local>"
    bool bypass_local{false};
    bool pac_enabled{false};
    std::wstring pac_url;     // AutoConfigURL (e.g. "http://127.0.0.1:7890/pac")
};

[[nodiscard]] SystemProxySnapshot QuerySystemProxy();
[[nodiscard]] bool ApplySystemProxy(const SystemProxySnapshot& next);
[[nodiscard]] bool ValidatePacUrl(
    std::wstring_view url,
    std::wstring& out_reason,
    bool is_english);
void LaunchNetworkConnectionsDialog();

// --- About / Rename This PC / Activation ---
struct DeviceGpuInfo {
    std::wstring name;                    // Full DXGI adapter description
    std::wstring short_name;              // Cleaned display name for summary card
    uint64_t dedicated_vram_bytes{0};
    uint64_t shared_mem_bytes{0};
    std::wstring vram_display;            // e.g. L"16 GB" (empty if < 960 MiB dedicated)
    bool is_integrated{false};
};

struct DeviceAboutSnapshot {
    std::wstring computer_name;           // Active hostname
    std::wstring pending_computer_name;   // Non-empty if renamed and awaiting reboot
    bool has_pending_rename{false};
    std::wstring cpu_name;
    std::wstring cpu_short_name;          // Cleaned display name for summary card
    uint32_t cpu_base_mhz{0};             // Nominal base frequency in MHz
    std::wstring cpu_freq_display;        // e.g. L"3.70 GHz"
    uint32_t physical_cores{0};
    uint32_t logical_cores{0};
    uint64_t ram_bytes{0};
    uint32_t ram_speed_mts{0};            // SMBIOS configured speed in MT/s (fallback: rated speed)
    std::wstring ram_type;                // e.g. L"DDR4", L"DDR5", L"LPDDR5"
    std::wstring ram_display;             // e.g. L"32 GB"
    std::wstring ram_detail_display;      // e.g. L"32 GB (DDR4 · 3600 MT/s)"
    std::vector<DeviceGpuInfo> gpus;      // All physical GPUs (discrete first, then integrated)
    std::wstring gpu_name;                // Primary GPU full name (gpus[0].name)
    uint64_t gpu_vram_bytes{0};           // Primary GPU dedicated VRAM
    std::wstring gpu_vram_display;        // Primary GPU formatted VRAM
    uint64_t storage_total_bytes{0};      // Total capacity across fixed local drives
    uint64_t storage_free_bytes{0};       // Free capacity across fixed local drives
    uint64_t storage_used_bytes{0};       // Used capacity across fixed local drives
    std::wstring storage_total_display;   // e.g. L"930 GB"
    std::wstring storage_free_display;    // e.g. L"621 GB"
    std::wstring storage_used_display;    // e.g. L"310 GB"
    std::wstring device_id;               // SQM MachineId (uppercase GUID without braces)
    std::wstring product_id;              // Windows NT CurrentVersion ProductId
    std::wstring manufacturer;
    std::wstring product_model;
    std::wstring model_display;           // Cleaned vendor + model display string
    bool model_is_motherboard{false};     // True on DIY desktop motherboards vs OEM systems
    std::wstring arch_name;               // L"x64" or L"ARM64"
    std::wstring windows_edition;         // Localized edition when available, else English
    std::wstring windows_edition_en;      // English edition (e.g. L"Windows 11 Pro")
    std::wstring windows_edition_zh;      // Simplified Chinese edition (e.g. L"Windows 11 专业版")
    std::wstring windows_display_version; // e.g. L"24H2" / L"26H2"
    std::wstring windows_build;           // e.g. L"26300.10248"
    std::wstring install_date_display;    // e.g. L"2025/10/18"
};

[[nodiscard]] DeviceAboutSnapshot QueryDeviceAboutSnapshot();
[[nodiscard]] std::wstring ResolveDeviceWindowsEdition(
    const DeviceAboutSnapshot& snap,
    bool is_english);
[[nodiscard]] std::wstring FormatDeviceSpecsText(
    const DeviceAboutSnapshot& snap,
    bool is_english);
[[nodiscard]] bool ValidateComputerName(
    std::wstring_view name,
    std::wstring& out_reason,
    bool is_english);
[[nodiscard]] bool RenameComputer(
    std::wstring_view new_name,
    std::wstring& out_error);
[[nodiscard]] bool ValidateProxyServerAddress(
    std::wstring_view server,
    std::wstring& out_reason,
    bool is_english);
[[nodiscard]] bool ValidateProductKey(
    std::wstring_view raw_key,
    std::wstring& out_formatted,
    std::wstring& out_reason,
    bool is_english);

enum class WindowsLicenseStatus : uint8_t {
    Unknown = 0,
    Unlicensed = 1,
    Licensed = 2,
    OobGrace = 3,
    OotGrace = 4,
    NonGenuineGrace = 5,
    Notification = 6,
    ExtendedGrace = 7,
};

struct WindowsActivationSnapshot {
    bool queried{false};
    bool query_succeeded{false};
    WindowsLicenseStatus status{WindowsLicenseStatus::Unknown};
    std::wstring sku_name;
    std::wstring channel_description;
    std::wstring partial_product_key;
};

// Call on a background worker thread (~50-400ms via sppc.dll).
[[nodiscard]] WindowsActivationSnapshot QueryWindowsActivationSnapshot();
// Installs a validated 25-character Windows product key via elevated slmgr.vbs /ipk.
[[nodiscard]] bool InstallWindowsProductKey(
    std::wstring_view formatted_key,
    std::wstring& out_message,
    bool& out_cancelled,
    bool is_english);
void LaunchChangeProductKey();

} // namespace liteshell::os

namespace liteshell {
using os::ApplySystemProxy;
using os::DateTimeSnapshot;
using os::DeviceAboutSnapshot;
using os::FormatDeviceSpecsText;
using os::InstallWindowsProductKey;
using os::LaunchChangeProductKey;
using os::LaunchLegacyDateTimeDialog;
using os::LaunchNetworkConnectionsDialog;
using os::LockScreenWallpaperInfo;
using os::MouseSettingsSnapshot;
using os::QueryDateTimeSnapshot;
using os::QueryDeviceAboutSnapshot;
using os::QueryLockScreenWallpaperInfo;
using os::QueryMouseSettings;
using os::QuerySystemProxy;
using os::QueryWindowsActivationSnapshot;
using os::RenameComputer;
using os::ResolveDeviceWindowsEdition;
using os::SetLockScreenWallpaper;
using os::SetShowLockScreenBackgroundOnSignIn;
using os::SetSignInBackgroundBlur;
using os::SetMouseEnhancePrecision;
using os::SetMousePointerSpeed;
using os::SetMouseSwapButtons;
using os::SetMouseWheelScrollLines;
using os::SetTimeZoneByKey;
using os::SyncSystemTimeNow;
using os::SystemProxySnapshot;
using os::TimeZoneEntry;
using os::ValidateComputerName;
using os::ValidatePacUrl;
using os::ValidateProductKey;
using os::ValidateProxyServerAddress;
using os::WindowsActivationSnapshot;
using os::WindowsLicenseStatus;
} // namespace liteshell
