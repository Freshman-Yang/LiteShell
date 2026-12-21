#pragma once

#include "os/pch.h"
#include "os/window/ShellHooks.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "host/SnapLayoutOverlay.h"

namespace liteshell::host {

// ============================================================================
// 3.7.3 ~ 3.7.4 Keyboard Window Snap State Machine, Top-Center Drag Snap
// Layouts & Cross-Monitor Migration
// ============================================================================

enum class WindowSnapState : uint8_t {
    Normal = 0,
    SnappedLeft,
    SnappedRight,
    SnappedTop,
    SnappedBottom,
    SnappedTopLeft,
    SnappedBottomLeft,
    SnappedTopRight,
    SnappedBottomRight,
    SnappedCustomZone,
    VerticallyStretched,
    Maximized,
};

struct TrackedWindowSnapRecord {
    HWND hwnd{nullptr};
    WindowSnapState state{WindowSnapState::Normal};
    HMONITOR monitor{nullptr};
    RectF custom_zone_ratio{0.0f, 0.0f, 1.0f, 1.0f};
    RectI pre_snap_restore_rect{};
    RectI last_applied_snapped_rect{};
    uint64_t last_programmatic_move_tick_ms{0};
};

class WindowSnapManager {
public:
    WindowSnapManager();
    ~WindowSnapManager() noexcept;

    WindowSnapManager(const WindowSnapManager&) = delete;
    WindowSnapManager& operator=(const WindowSnapManager&) = delete;

    bool Initialize(
        core::EventBus* event_bus,
        os::WorkAreaManager* work_area_mgr,
        core::RenderEngine* render_engine = nullptr,
        core::BrushAndFontCache* brush_cache = nullptr,
        core::ThemeManager* theme_manager = nullptr);
    void Shutdown() noexcept;
    void CancelActiveSnapDrag() noexcept;

    // ------------------------------------------------------------------------
    // 3.7.3 Keyboard Snap State Machine Actions (Win + Arrows / Alt+Up/Down / Shift+Up/Down)
    // ------------------------------------------------------------------------

    bool SnapForegroundLeft();
    bool SnapForegroundRight();
    bool SnapForegroundUpOrMaximize();
    bool SnapForegroundDownOrMinimize();
    bool SnapForegroundTopHalf();
    bool SnapForegroundBottomHalf();
    bool StretchForegroundVertically();
    bool RestoreOrMinimizeForegroundVertically();

    // ------------------------------------------------------------------------
    // 3.7.4 Cross-Monitor DPI-Adaptive Migration (Win + Shift + Left / Right)
    // direction: -1 for Left adjacent monitor, +1 for Right adjacent monitor
    // ------------------------------------------------------------------------

    bool MoveForegroundToAdjacentMonitor(int32_t direction);

    // ------------------------------------------------------------------------
    // 3.7.5 MRU Focus Fallback (After Minimizing Foreground Window)
    // ------------------------------------------------------------------------

    void ActivateNextMruWindow(HWND excluded_hwnd = nullptr, HMONITOR preferred_monitor = nullptr) noexcept;

    // ------------------------------------------------------------------------
    // Window Eligibility & DWM Extended Frame Bounds Compensation Helpers
    // ------------------------------------------------------------------------

    [[nodiscard]] static bool IsSnapEligibleWindow(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsMinimizableWindow(HWND hwnd) noexcept;

    // Computes the outer SetWindowPos rectangle that places the visible DWM frame
    // (DWMWA_EXTENDED_FRAME_BOUNDS) flush against target_visible_rect with zero gap.
    [[nodiscard]] static RectI ComputeDwmCompensatedRect(
        HWND hwnd,
        const RectI& target_visible_rect) noexcept;

private:
    struct OrderedMonitorEntry {
        HMONITOR monitor{nullptr};
        RectI monitor_rect{};
        RectI work_area_rect{};
        uint32_t dpi{kDefaultSystemDpi};
        bool is_primary{false};
    };

    static void CALLBACK MoveSizeWinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG id_object,
        LONG id_child,
        DWORD id_event_thread,
        DWORD time_ms) noexcept;

    void OnMoveSizeWinEvent(DWORD event, HWND hwnd) noexcept;
    void OnWorkAreaChanged(const events::WorkAreaChangedEvent& ev);
    void OnDisplayTopologyChanged(const events::DisplayTopologyChangedEvent& ev);

    void PruneDeadWindows() noexcept;
    void RearrangeSnappedWindowsForMonitor(HMONITOR monitor, const RectI& work_area);
    void RescueOffscreenWindowsToPrimary(const std::vector<OrderedMonitorEntry>& monitors);

    [[nodiscard]] std::vector<OrderedMonitorEntry> QueryOrderedMonitors() const;
    [[nodiscard]] OrderedMonitorEntry ResolveWindowMonitor(
        HWND hwnd,
        const std::vector<OrderedMonitorEntry>& monitors) const noexcept;
    [[nodiscard]] OrderedMonitorEntry FindAdjacentMonitor(
        HMONITOR current_monitor,
        int32_t direction,
        const std::vector<OrderedMonitorEntry>& monitors) const noexcept;

    void CapturePreSnapRestoreRect(HWND hwnd, TrackedWindowSnapRecord& record) noexcept;
    void SyncLiveWindowState(HWND hwnd, TrackedWindowSnapRecord& record) noexcept;
    [[nodiscard]] static RectI ComputeTargetQuadrantRect(
        WindowSnapState state,
        const RectI& work_area) noexcept;
    [[nodiscard]] static RectI ComputeRecordTargetRect(
        const TrackedWindowSnapRecord& record,
        const RectI& work_area) noexcept;
    bool ApplySnapStateToWindow(
        HWND hwnd,
        TrackedWindowSnapRecord& record,
        WindowSnapState new_state,
        const OrderedMonitorEntry& target_mon) noexcept;
    bool ApplyCustomZoneToWindow(
        HWND hwnd,
        TrackedWindowSnapRecord& record,
        const SnapZoneSelection& selection,
        const RectI& fallback_pre_drag_rect) noexcept;
    bool ApplyEdgeHalfSnapToWindow(
        HWND hwnd,
        WindowSnapState side_state,
        HMONITOR monitor,
        const RectI& work_area,
        const RectI& fallback_pre_drag_rect) noexcept;
    bool RestoreWindowToNormal(HWND hwnd, TrackedWindowSnapRecord& record) noexcept;

    [[nodiscard]] static SizeI QueryWindowMinTrackSize(HWND hwnd) noexcept;

    core::EventBus* event_bus_{nullptr};
    os::WorkAreaManager* work_area_mgr_{nullptr};
    core::EventBus::ScopedSubscription work_area_sub_;
    core::EventBus::ScopedSubscription topology_sub_;
    core::EventBus::ScopedSubscription custom_drag_begin_sub_;
    core::EventBus::ScopedSubscription custom_drag_update_sub_;
    core::EventBus::ScopedSubscription custom_drag_end_sub_;
    core::EventBus::ScopedSubscription custom_snap_apply_sub_;

    SnapLayoutOverlay snap_overlay_;
    RectI active_drag_pre_snap_rect_{};
    HWND active_drag_hwnd_{nullptr};

    HWINEVENTHOOK move_size_hook_{nullptr};
    std::unordered_map<HWND, TrackedWindowSnapRecord> tracked_windows_;
    bool initialized_{false};
};

} // namespace liteshell::host
