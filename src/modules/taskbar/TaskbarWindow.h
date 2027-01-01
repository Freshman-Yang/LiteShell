#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"
#include "AppButtonsStripView.h"
#include "StatusAreaStripView.h"
#include "TaskbarUiaProvider.h"
#include "WindowTracker.h"

namespace liteshell::modules::taskbar {

// ============================================================================
// 3.2.1 TaskbarWindow: Per-Monitor Docked Host, Three-State & Pin-Open Machine
// ============================================================================

class TaskbarWindow : public os::Win32Window {
public:
    using ExternalMessageHandler =
        std::function<std::optional<LRESULT>(HWND, UINT, WPARAM, LPARAM)>;

    using BlankAreaContextMenuCallback =
        std::function<void(HMONITOR monitor, PointI screen_pt)>;

    using GeometryChangedCallback = std::function<void()>;
    using HoverTooltipCallback = std::function<void(const TaskbarHoverTooltipTarget& target)>;
    using TrayPopupActiveQueryCallback = std::function<bool()>;
    using TrayYieldTickCallback = std::function<void()>;
    using NonTrayInteractionCallback = std::function<void()>;
    using ActiveSecondaryQueryCallback = std::function<bool()>;

    struct PinOpenStateInputs {
        os::TaskbarVisibilityMode visibility_mode = os::TaskbarVisibilityMode::AlwaysVisible;
        bool cursor_inside_taskbar = false;
        bool associated_flyout_open_or_hovered = false;
        uint32_t active_shell_flyout_mask = 0;
        bool ole_dragging = false;
        bool tray_dragging = false;
        bool app_reordering = false;
        bool has_flashing_window = false;
        bool has_no_visible_normal_windows = false;
    };

    [[nodiscard]] static constexpr bool ShouldFlyoutPinOpenTaskbar(
        events::FlyoutKind kind) noexcept {
        switch (kind) {
            case events::FlyoutKind::StartMenu:
            case events::FlyoutKind::TaskView:
            case events::FlyoutKind::Calendar:
            case events::FlyoutKind::QuickSettings:
            case events::FlyoutKind::WinXMenu:
            case events::FlyoutKind::TrayOverflow:
                return true;
            default:
                return false;
        }
    }

    [[nodiscard]] static constexpr bool EvaluateShouldPinOpen(
        const PinOpenStateInputs& in) noexcept {
        if (in.visibility_mode == os::TaskbarVisibilityMode::AlwaysVisible) {
            return true;
        }
        return in.has_no_visible_normal_windows ||
               in.cursor_inside_taskbar ||
               in.associated_flyout_open_or_hovered ||
               (in.active_shell_flyout_mask != 0) ||
               in.ole_dragging ||
               in.tray_dragging ||
               in.app_reordering ||
               in.has_flashing_window;
    }

    inline static constexpr float kPillHandleWidthNormalDip = 56.0f;
    inline static constexpr float kPillHandleWidthHoverDip = 72.0f;
    inline static constexpr float kPillHandleHeightDip = 4.0f;
    inline static constexpr float kPillHandleCornerRadiusDip = 2.0f;
    inline static constexpr float kShowDesktopSliceWidthDip = 0.0f;
    inline static constexpr float kPrimaryStatusReservedDip = 236.0f;
    inline static constexpr float kSecondaryStatusReservedDip = 188.0f;
    inline static constexpr float kMinAppStripWidthForPinnedTrayDip = 200.0f;
    inline static constexpr float kAbsoluteMinAppStripWidthDip = 52.0f;
    inline static constexpr float kMaxStatusAreaWidthRatio = 0.45f;
    inline static constexpr int32_t kAutoHideWakeStripHeightPx = 3;

    TaskbarWindow();
    ~TaskbarWindow() noexcept override;

    bool Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker,
        const os::MonitorInfo& monitor_info,
        const core::TaskbarConfig& config,
        ExternalMessageHandler primary_msg_handler = nullptr);

    void Shutdown() noexcept;

    // Updates monitor geometry (e.g. after resolution/DPI/work-area change).
    void UpdateMonitorGeometry(const os::MonitorInfo& monitor_info);

    // Applies updated [taskbar] configuration (visibility mode, alignment, heights, delay).
    void ApplyTaskbarConfig(const core::TaskbarConfig& config);

    // Applies updated theme & DWM backdrop material (Acrylic / Blur / Opaque).
    void ApplyThemeAndMaterial();

    // Re-evaluates frame timer cadence when power saver state changes.
    void SyncFrameTimerForPowerState() { StartOrStopFrameTimer(); }

    // Recreates SwapChainSurface after GPU Device Lost recovery.
    void OnDeviceLostRecovered();

    // Refreshes the app button groups from WindowTracker and re-evaluates Pin-Open state.
    void RefreshAppGroups();

    // Updates Pin-Open state when a shell flyout opens or closes.
    void OnFlyoutVisibilityChanged(const events::FlyoutVisibilityChangedEvent& ev);

    // Updates taskbar notification/DND indicator state.
    void OnNotificationCenterStateChanged(
        bool do_not_disturb,
        uint32_t unread_count,
        uint32_t total_count,
        bool allow_repaint = true);

    // Updates taskbar real-time privacy usage indicator state (Location / Mic / Camera).
    void OnPrivacyUsageChanged(
        const os::PrivacyUsageSnapshot& snapshot,
        bool allow_repaint = true);

    // Applies centrally probed system status snapshots (zero redundant OS probes on secondary monitors).
    void ApplySystemStatusSnapshots(
        const StatusAreaStripView::SystemStatusSnapshots& snapshots,
        bool include_ime = false,
        bool allow_repaint = true);
    void ApplyAudioSnapshot(
        const os::AudioEndpointSnapshot& audio,
        bool allow_repaint = true);
    void ApplyBatterySnapshot(
        const os::BatteryStatusSnapshot& battery,
        bool allow_repaint = true);
    void ApplyImeSnapshot(
        const StatusAreaStripView::ImeStateSnapshot& ime,
        bool allow_repaint = true);

    // Toggles visibility of the taskbar unread notification dot.
    void SetShowUnreadNotificationDot(bool show, bool allow_repaint = true);

    // Updates fullscreen retreat state when monitor occlusion changes.
    void OnMonitorOcclusionChanged(events::OcclusionState state);

    // Evaluates the 4 Pin-Open conditions and transitions between
    // Expanded (48 DIP) and Collapsed (24 DIP Half-Hidden / 2px Auto-Hide).
    void EvaluatePinOpenStateMachine();

    [[nodiscard]] HMONITOR GetMonitorHandle() const noexcept { return monitor_info_.handle; }
    [[nodiscard]] bool IsPrimaryMonitor() const noexcept { return monitor_info_.is_primary; }
    [[nodiscard]] bool IsFullscreenRetreated() const noexcept { return is_fullscreen_retreated_; }
    [[nodiscard]] bool IsExpanded() const noexcept { return is_expanded_; }
    [[nodiscard]] int32_t GetExpandedTopScreenY() const noexcept;
    [[nodiscard]] float GetStatusReservedWidthDip() const noexcept;
    [[nodiscard]] os::TaskbarVisibilityMode GetVisibilityMode() const noexcept {
        return visibility_mode_;
    }

    [[nodiscard]] AppButtonsStripView* GetAppButtonsStrip() const noexcept {
        return app_strip_.get();
    }

    [[nodiscard]] StatusAreaStripView* GetStatusAreaStrip() const noexcept {
        return status_strip_.get();
    }

    // Allows Part B to attach StatusAreaStripView into the right status slot.
    void AttachStatusAreaWidget(const ui::Widget::Ptr& status_widget);
    void ArmMinuteAlignedClockTimer() noexcept;
    void ScheduleDebouncedImeProbes() noexcept;
    void SetAssociatedFlyoutHovered(bool hovered);
    void SetTrayDragActive(bool active);
    void SetTrayZOrderYielded(bool yielded) noexcept;
    [[nodiscard]] bool IsTrayZOrderYielded() const noexcept { return tray_z_order_yielded_; }
    void SetTrayPopupActiveQueryCallback(TrayPopupActiveQueryCallback cb) {
        tray_popup_active_query_cb_ = std::move(cb);
    }
    void SetTrayYieldTickCallback(TrayYieldTickCallback cb) {
        tray_yield_tick_cb_ = std::move(cb);
    }
    void SetNonTrayInteractionCallback(NonTrayInteractionCallback cb) {
        non_tray_interaction_cb_ = std::move(cb);
    }
    void SetHoverTooltipCallback(HoverTooltipCallback cb);
    void SetBlankAreaContextMenuCallback(BlankAreaContextMenuCallback cb) {
        blank_context_menu_cb_ = std::move(cb);
    }
    void SetGeometryChangedCallback(GeometryChangedCallback cb) {
        geometry_changed_cb_ = std::move(cb);
    }
    void SetActiveSecondaryQueryCallback(ActiveSecondaryQueryCallback cb) {
        active_secondary_query_cb_ = std::move(cb);
    }

    // Returns the right-side notification area rectangle in client physical pixels (for TrayNotifyWnd).
    [[nodiscard]] RectI GetNotificationAreaClientRectPx() const noexcept;

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class TaskbarRootWidget;
    class TaskbarDropTarget;
    class HalfHiddenStripWindow;

    void ConfigureUipiMessageFilters() noexcept;
    [[nodiscard]] bool IsUsingHalfHiddenStrip() const noexcept {
        return visibility_mode_ == os::TaskbarVisibilityMode::HalfHidden && !is_expanded_;
    }
    bool EnsureHalfHiddenStripCreated();
    void DestroyHalfHiddenStrip() noexcept;
    void OnHalfHiddenStripWake();
    void OnHalfHiddenStripDpiChanged(uint32_t new_dpi);
    void PaintHalfHiddenStripFrame();
    [[nodiscard]] std::vector<TaskbarUiaControlInfo> CollectUiaControls() const;

    void SyncBackdropMaterialForCollapseState();
    void SyncAutoHideEdgePollTimer() noexcept;
    void OnAutoHideEdgePollTick();
    void UpdateWindowBoundsForState(bool animate = true);
    [[nodiscard]] float ComputeStatusMaxWidthBudgetDip(float taskbar_width_dip) const noexcept;
    bool SyncHorizontalStripBudgets();
    void StartOrStopFrameTimer();
    void OnFrameTimerTick();

    [[nodiscard]] bool IsCursorPhysicallyInsideTaskbar() const noexcept;
    [[nodiscard]] bool ShouldPinOpen() const noexcept;
    void ExpandTaskbarOverlay();
    void CollapseTaskbarIfAllowed();

    void PaintTaskbarFrame();
    void RequestCoalescedPaint();
    void PaintHalfHiddenCollapsedContent(
        const ui::PaintContext& paint_ctx,
        const SizeF& surface_size_dip);
    void PaintBuiltInStatusFallback(
        const ui::PaintContext& paint_ctx,
        const SizeF& surface_size_dip);

    [[nodiscard]] bool IsPerSecondClockActive() const noexcept;

    void HandleOleDragEnterOrOver(POINTL pt_screen);
    void HandleOleDragLeave() noexcept;
    void HandleOleDropFiles(const std::vector<std::wstring>& dropped_paths, POINTL pt_screen);

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    os::MonitorInfo monitor_info_{};
    ExternalMessageHandler primary_msg_handler_;
    BlankAreaContextMenuCallback blank_context_menu_cb_;
    GeometryChangedCallback geometry_changed_cb_;
    HoverTooltipCallback hover_tooltip_cb_;
    TrayPopupActiveQueryCallback tray_popup_active_query_cb_;
    TrayYieldTickCallback tray_yield_tick_cb_;
    NonTrayInteractionCallback non_tray_interaction_cb_;
    ActiveSecondaryQueryCallback active_secondary_query_cb_;

    os::TaskbarVisibilityMode visibility_mode_ = os::TaskbarVisibilityMode::AlwaysVisible;
    bool center_aligned_ = true;
    bool show_task_view_button_ = true;
    bool show_clock_seconds_ = false;
    std::string clock_date_format_{"yyyy/MM/dd"};
    bool clock_date_pad_zero_ = true;
    bool filter_current_monitor_only_ = false;
    float full_height_dip_ = os::WorkAreaManager::kDefaultFullTaskbarHeightDip;
    float half_height_dip_ = os::WorkAreaManager::kDefaultHalfTaskbarHeightDip;
    uint32_t auto_hide_delay_ms_ = 400;

    // Three-state & Pin-Open state machine fields
    bool is_expanded_ = true;
    bool is_fullscreen_retreated_ = false;
    bool is_display_off_ = false;
    bool is_mouse_inside_ = false;
    bool mouse_leave_tracked_ = false;
    bool backdrop_active_ = false;
    bool backdrop_suppressed_for_autohide_ = false;
    bool is_associated_flyout_hovered_ = false;
    bool is_ole_dragging_ = false;
    bool is_tray_dragging_ = false;
    bool is_collapse_timer_armed_ = false;
    bool edge_poll_timer_running_ = false;
    bool tray_z_order_yielded_ = false;
    bool tray_yield_timer_running_ = false;
    uint32_t active_flyout_mask_ = 0;
    events::OcclusionState occlusion_state_ = events::OcclusionState::Normal;
    HPOWERNOTIFY power_notify_handle_ = nullptr;

    // Touch swipe-up & Pill Handle hover state
    bool pill_handle_hovered_ = false;
    bool pill_handle_pressed_ = false;
    float pill_handle_width_dip_ = kPillHandleWidthNormalDip;
    uint32_t active_pointer_id_ = 0;
    PointI pointer_down_screen_pt_{};

    // Show Desktop slice hover state
    bool show_desktop_slice_hovered_ = false;

    // Rendering & UI tree
    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    std::shared_ptr<TaskbarRootWidget> root_widget_;
    std::shared_ptr<AppButtonsStripView> app_strip_;
    std::shared_ptr<StatusAreaStripView> status_strip_;
    ui::Widget::Ptr status_area_widget_;
    Microsoft::WRL::ComPtr<IDropTarget> ole_drop_target_;
    std::unique_ptr<HalfHiddenStripWindow> half_strip_;
    TaskbarUiaProviderHost uia_provider_;

    bool frame_timer_running_ = false;
    UINT frame_timer_interval_ms_ = 0u;
    bool deferred_paint_pending_ = false;
    uint64_t last_frame_tick_ms_ = 0;
    uint64_t last_paint_tick_ms_ = 0;
};

} // namespace liteshell::modules::taskbar
