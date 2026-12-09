#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

namespace liteshell::os {

enum class PendingUpdateRebootState : uint8_t {
    None = 0,
    InstallAtShutdownOnly = 1, // Orchestrator has updates staged for shutdown (can still skip via plain shutdown)
    RebootRequired = 2,        // CBS/WUA pending reboot committed (restart will apply updates)
};

enum class WindowsUpdateCategory : uint8_t {
    SecurityQuality = 0,
    Driver = 1,
    Feature = 2,
    Defender = 3,
    Other = 4,
};

struct WindowsUpdateItem {
    std::wstring update_id;
    int32_t revision_number = 0;
    std::wstring title;
    std::wstring kb_article; // e.g. L"KB5048667" (empty if none)
    WindowsUpdateCategory category = WindowsUpdateCategory::Other;
    uint64_t max_download_bytes = 0;
    bool is_downloaded = false;
    bool is_mandatory = false;
    bool reboot_required = false;
    bool is_hidden = false;
};

struct WindowsUpdateHistoryEntry {
    std::wstring title;
    std::wstring date_local;  // YYYY-MM-DD HH:MM
    uint8_t operation = 1;    // 1=Install, 2=Uninstall
    uint8_t result_code = 0;  // 0=NotStarted, 1=InProgress, 2=Succeeded, 3=SucceededWithErrors, 4=Failed, 5=Aborted
    int32_t hresult = 0;
};

[[nodiscard]] constexpr bool IsPendingRebootWuHResult(int32_t hr) noexcept {
    const uint32_t u = static_cast<uint32_t>(hr);
    return u == 0x80242014u || // WU_E_UH_POSTREBOOTSTILLPENDING (staged, waiting for reboot)
           u == 0x00240005u || // WU_S_REBOOT_REQUIRED
           u == 0x00000BC2u || // ERROR_SUCCESS_REBOOT_REQUIRED (3010)
           u == 0x80070BC2u;   // HRESULT_FROM_WIN32(ERROR_SUCCESS_REBOOT_REQUIRED)
}

struct UninstallableKbItem {
    std::wstring package_identity; // CBS package identity (e.g. Package_for_RollupFix~...)
    std::wstring kb_digits;        // Numeric KB without "KB" prefix (e.g. L"5132061")
    std::wstring title;
    std::wstring install_date_local;
    uint64_t install_time_ft = 0;
};

struct WindowsUpdatePolicySnapshot {
    // OS & Edition info
    std::wstring os_display_version; // e.g. L"26H2"
    std::wstring os_build;           // e.g. L"26300.9974"
    std::wstring edition_id;         // e.g. L"Professional"
    bool is_pro_or_higher = false;

    // Pending reboot / shutdown update state
    PendingUpdateRebootState pending_reboot = PendingUpdateRebootState::None;

    // Pause state (All editions, UX\Settings + UpdatePolicy\Settings)
    bool is_paused = false;
    std::wstring pause_expiry_iso;
    std::wstring pause_expiry_local; // YYYY-MM-DD
    int32_t pause_remaining_days = 0;

    // Anti-disturbance UX settings (All editions, Medium-IL writable)
    bool continuous_innovation_opted_in = false; // "Get latest updates as soon as available"
    int32_t active_hours_start = 8;              // 0..23
    int32_t active_hours_end = 23;               // 0..23
    bool smart_active_hours = true;
    bool restart_notifications_allowed = false;

    // Pro / Enterprise / Education native policies
    int32_t au_options = 0;              // 0=Default, 2=Notify only, 3=Auto download/Notify install
    int32_t defer_quality_days = 0;      // 0..30
    bool target_release_locked = false;
    std::wstring target_release_version; // e.g. L"26H2"
    bool exclude_drivers = false;
    bool p2p_delivery_disabled = false;
};

struct WindowsUpdateCatalogSnapshot {
    bool query_succeeded = false;
    bool cancelled = false;
    bool was_online_scan = false;
    bool wua_reboot_required = false;
    int32_t hresult = 0;
    std::wstring error_message;
    std::wstring last_search_local;
    std::wstring last_install_local;
    std::vector<WindowsUpdateItem> pending_updates;
    std::vector<WindowsUpdateItem> pending_reboot_updates;
    std::vector<WindowsUpdateItem> hidden_updates;
    std::vector<WindowsUpdateHistoryEntry> recent_history;
};

struct WindowsUpdateInstallProgress {
    // 0=Preparing, 1=Downloading, 2=Installing, 3=Done, 4=Error
    uint8_t phase = 0;
    int32_t percent = 0; // 0..100
    int32_t current_index = 0;
    int32_t total_count = 0;
    std::wstring current_title;
};

struct WindowsUpdateOpResult {
    bool ok = false;
    bool user_cancelled = false;
    bool reboot_required = false;
    int32_t installed_count = 0;
    int32_t failed_count = 0;
    int32_t exit_code = -1;
    std::wstring message;
};

using WindowsUpdateProgressCallback =
    std::function<void(const WindowsUpdateInstallProgress& progress)>;

// Ultra-fast (<1ms, pure Registry, no COM) check for Start Menu Power button linkage.
[[nodiscard]] PendingUpdateRebootState QueryPendingUpdateRebootStateFast() noexcept;

// Fast (<5ms, pure Registry) query of OS edition, pause state, UX settings, and Pro policies.
[[nodiscard]] WindowsUpdatePolicySnapshot QueryWindowsUpdatePolicySnapshot() noexcept;

// Medium-IL (no UAC) WUA COM catalog & history query.
// When `online == false`, reads local cache (~1.5s, zero network).
// When `online == true`, checks Microsoft Update servers and supports cancellation via `cancel_flag`.
[[nodiscard]] WindowsUpdateCatalogSnapshot QueryWindowsUpdateCatalogSnapshot(
    bool online,
    const std::atomic<bool>* cancel_flag = nullptr) noexcept;

// Fast (<10ms, pure CBS Registry + .mum metadata) enumeration of truly uninstallable updates
// (automatically filters out permanent Servicing Stack packages).
[[nodiscard]] std::vector<UninstallableKbItem> QueryUninstallableUpdates() noexcept;

// Medium-IL (auto-falls back to elevated `--wu-op` only if ACL denies) Pause / Resume updates.
// days <= 0 resumes updates. When `extend_from_current` is true, extends from max(now, current expiry).
[[nodiscard]] WindowsUpdateOpResult SetWindowsUpdatePauseDays(
    int32_t days,
    bool extend_from_current = false) noexcept;

// Medium-IL (auto-falls back to elevated `--wu-op` if needed) UX preferences:
// - L"continuous_innovation": v1 = 0|1
// - L"restart_notify": v1 = 0|1
// - L"smart_active_hours": v1 = 0|1
// - L"active_hours": v1 = start (0..23), v2 = end (0..23)
[[nodiscard]] WindowsUpdateOpResult SetWindowsUpdateUxPreference(
    std::wstring_view pref_key,
    int32_t v1,
    int32_t v2 = 0) noexcept;

struct WindowsUpdatePolicyBatch {
    int32_t au_options = 0;          // 0=Default, 2=Notify only, 3=Auto download/Notify install
    int32_t defer_quality_days = 0;  // 0..30
    bool target_release_locked = false;
    std::wstring target_release_version; // e.g. L"26H2"
    bool exclude_drivers = false;
    bool p2p_delivery_disabled = false;
};

// Elevated Pro/Enterprise policy writes (`LiteShell.Host.exe --wu-op set-policy ...`):
// - L"au_mode": v1 = 0 (default) | 2 (notify only) | 3 (auto download, manual install)
// - L"defer_quality": v1 = 0..30 (days)
// - L"target_release": v1 = 0|1, str_val = target DisplayVersion (e.g. L"26H2")
// - L"exclude_drivers": v1 = 0|1
// - L"disable_p2p": v1 = 0|1
[[nodiscard]] WindowsUpdateOpResult SetWindowsUpdatePolicyElevated(
    std::wstring_view policy_key,
    int32_t value,
    std::wstring_view str_value = {}) noexcept;

// Elevated batched Pro/Enterprise policy write (single UAC prompt for all 5 policies).
[[nodiscard]] WindowsUpdateOpResult ApplyWindowsUpdatePoliciesBatchElevated(
    const WindowsUpdatePolicyBatch& batch) noexcept;

// Elevated selective download & install with live progress & cancel support (never auto-reboots).
[[nodiscard]] WindowsUpdateOpResult InstallSelectedWindowsUpdatesElevated(
    const std::vector<std::wstring>& update_ids,
    const WindowsUpdateProgressCallback& on_progress = nullptr,
    const std::atomic<bool>* cancel_flag = nullptr) noexcept;

// Elevated hide / unhide single update by UpdateID.
[[nodiscard]] WindowsUpdateOpResult SetWindowsUpdateHiddenElevated(
    const std::wstring& update_id,
    bool hide) noexcept;

// Elevated KB / CBS package uninstall (always passes /norestart; never forces reboot).
[[nodiscard]] WindowsUpdateOpResult UninstallWindowsUpdateElevated(
    const UninstallableKbItem& item) noexcept;

// One-shot elevated CLI dispatcher invoked from LiteShell.Host.exe main() for `--wu-op ...`.
[[nodiscard]] int ExecuteElevatedWindowsUpdateOpCommand(int argc, wchar_t** argv) noexcept;

} // namespace liteshell::os
