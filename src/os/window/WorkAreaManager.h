#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.2.1 Taskbar Visibility Modes & Work Area Reservation Policy
// ============================================================================

enum class TaskbarVisibilityMode : uint8_t {
    AlwaysVisible = 0, // Deducts full 48 DIP from monitor work area
    HalfHidden = 1,    // Deducts constant half height (24 DIP) from work area; expands as overlay
    AutoHide = 2,      // Deducts 0 DIP (100% screen work area); wakes via 2px bottom hot zone
};

[[nodiscard]] TaskbarVisibilityMode ParseTaskbarVisibilityMode(
    std::string_view mode_str,
    TaskbarVisibilityMode fallback = TaskbarVisibilityMode::AlwaysVisible) noexcept;

[[nodiscard]] TaskbarVisibilityMode ParseTaskbarVisibilityMode(
    std::wstring_view mode_str,
    TaskbarVisibilityMode fallback = TaskbarVisibilityMode::AlwaysVisible) noexcept;

[[nodiscard]] constexpr std::string_view ToVisibilityModeString(
    TaskbarVisibilityMode mode) noexcept {
    switch (mode) {
        case TaskbarVisibilityMode::HalfHidden:
            return "half_hidden";
        case TaskbarVisibilityMode::AutoHide:
            return "auto_hide";
        case TaskbarVisibilityMode::AlwaysVisible:
        default:
            return "always_visible";
    }
}

// ============================================================================
// Multi-Monitor Topology & Geometry Descriptor
// ============================================================================

struct MonitorInfo {
    HMONITOR handle = nullptr;
    std::wstring device_name;
    RectI monitor_rect;
    RectI work_area_rect;
    RectI taskbar_full_rect;
    RectI taskbar_collapsed_rect;
    uint32_t dpi = kDefaultSystemDpi;
    bool is_primary = false;
    bool is_portrait = false;
};

struct DockedAppBarEntry {
    HWND hwnd = nullptr;
    UINT callback_message = 0;
    UINT edge = ABE_TOP;
    RectI docked_rect;
    HMONITOR monitor = nullptr;
    bool is_registered = false;
    bool is_pos_set = false;
};

// ============================================================================
// WorkAreaManager: SPI_SETWORKAREA Sovereignty & SHAppBarMessage Server (dwData=0)
// ============================================================================

class WorkAreaManager {
public:
    using TopologyChangedCallback = std::function<void(const std::vector<MonitorInfo>&)>;

    static inline constexpr float kDefaultFullTaskbarHeightDip = 48.0f;
    static inline constexpr float kDefaultHalfTaskbarHeightDip = 24.0f;
    static inline constexpr int32_t kAutoHideWakeTriggerPx = 2;

    WorkAreaManager() = default;
    ~WorkAreaManager() noexcept;

    WorkAreaManager(const WorkAreaManager&) = delete;
    WorkAreaManager& operator=(const WorkAreaManager&) = delete;
    WorkAreaManager(WorkAreaManager&&) = delete;
    WorkAreaManager& operator=(WorkAreaManager&&) = delete;

    void Initialize(
        TaskbarVisibilityMode visibility_mode = TaskbarVisibilityMode::AlwaysVisible,
        float full_height_dip = kDefaultFullTaskbarHeightDip,
        float half_height_dip = kDefaultHalfTaskbarHeightDip,
        bool show_on_secondary_monitors = true);

    void Shutdown() noexcept;

    // Registers an additional topology/work-area listener and returns its non-zero ID.
    uint64_t AddTopologyChangedCallback(TopologyChangedCallback callback);
    void RemoveTopologyChangedCallback(uint64_t callback_id) noexcept;

    // Legacy single-slot setter preserved for compatibility (updates a dedicated slot).
    void SetTopologyChangedCallback(TopologyChangedCallback callback);

    // Refreshes current monitor topology and applies work areas if in Production mode.
    void RefreshMonitors(bool broadcast_setting_change = true);

    // Updates taskbar visibility mode / secondary-monitor taskbar policy and immediately recalculates work areas.
    bool SetVisibilityMode(
        TaskbarVisibilityMode mode,
        float full_height_dip = kDefaultFullTaskbarHeightDip,
        float half_height_dip = kDefaultHalfTaskbarHeightDip,
        bool show_on_secondary_monitors = true);

    [[nodiscard]] TaskbarVisibilityMode GetVisibilityMode() const noexcept {
        return visibility_mode_;
    }

    [[nodiscard]] bool GetShowOnSecondaryMonitors() const noexcept {
        return show_on_secondary_monitors_;
    }

    // Applies SPI_SETWORKAREA across all monitors (only mutates system work area in Production mode).
    bool ApplyWorkAreas(bool broadcast_setting_change = true);

    // Restores full monitor bounds as work areas when LiteShell exits or falls back to Explorer.
    void RestoreDefaultWorkAreas() noexcept;

    // Handles WM_DISPLAYCHANGE / WM_SETTINGCHANGE(SPI_SETWORKAREA) notifications.
    void OnDisplayOrSettingChange(UINT msg, WPARAM wparam, LPARAM lparam);

    // Server-side handler for SHAppBarMessage (WM_COPYDATA with dwData == 0 on Shell_TrayWnd).
    [[nodiscard]] std::optional<LRESULT> HandleAppBarCopyData(
        HWND tray_hwnd, WPARAM wparam, const COPYDATASTRUCT* cds);

    [[nodiscard]] const std::vector<MonitorInfo>& GetMonitors() const noexcept {
        return monitors_;
    }
    [[nodiscard]] const MonitorInfo* GetPrimaryMonitor() const noexcept;
    [[nodiscard]] const MonitorInfo* FindMonitor(HMONITOR handle) const noexcept;
    [[nodiscard]] const MonitorInfo* FindMonitorFromWindow(HWND hwnd) const noexcept;
    [[nodiscard]] const MonitorInfo* FindMonitorFromPoint(PointI screen_pt) const noexcept;

    // ------------------------------------------------------------------------
    // Pin-Open State Machine & Fullscreen Detection Helpers (3.2.1)
    // ------------------------------------------------------------------------
    [[nodiscard]] static float GetReservedHeightDip(
        TaskbarVisibilityMode mode,
        float full_height_dip = kDefaultFullTaskbarHeightDip,
        float half_height_dip = kDefaultHalfTaskbarHeightDip) noexcept;

    [[nodiscard]] static bool IsMonitorRunningFullscreenApp(HMONITOR monitor) noexcept;
    [[nodiscard]] static bool DoesWindowCoverMonitor(HWND hwnd, HMONITOR monitor) noexcept;
    [[nodiscard]] static bool HasVisibleNormalWindowsOnMonitor(HMONITOR monitor) noexcept;

private:
    void PruneDeadAppBars() noexcept;
    [[nodiscard]] bool HasTaskbarOnMonitor(const MonitorInfo& mon) const noexcept;
    void UpdateMonitorTaskbarRects(MonitorInfo& mon) const noexcept;
    [[nodiscard]] RectI ComputeMonitorWorkArea(const MonitorInfo& mon) const noexcept;
    void NotifyTopologyChanged();

    TaskbarVisibilityMode visibility_mode_ = TaskbarVisibilityMode::AlwaysVisible;
    float full_height_dip_ = kDefaultFullTaskbarHeightDip;
    float half_height_dip_ = kDefaultHalfTaskbarHeightDip;
    bool show_on_secondary_monitors_ = true;
    bool initialized_ = false;
    bool work_areas_claimed_ = false;
    bool applying_work_areas_ = false;

    std::vector<MonitorInfo> monitors_;
    std::vector<DockedAppBarEntry> appbars_;
    std::unordered_map<HMONITOR, std::array<HWND, 4>> autohide_appbars_;
    std::vector<std::pair<uint64_t, TopologyChangedCallback>> topology_callbacks_;
    uint64_t next_topology_callback_id_ = 1;
    uint64_t legacy_topology_callback_id_ = 0;
};

} // namespace liteshell::os

namespace liteshell {
using os::MonitorInfo;
using os::ParseTaskbarVisibilityMode;
#ifndef LITESHELL_TASKBAR_VISIBILITY_MODE_USING_DEFINED
#define LITESHELL_TASKBAR_VISIBILITY_MODE_USING_DEFINED
using os::TaskbarVisibilityMode;
#endif
using os::ToVisibilityModeString;
using os::WorkAreaManager;
} // namespace liteshell
