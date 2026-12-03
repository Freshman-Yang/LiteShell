#pragma once

#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/window/ShellHooks.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"
#include "ui/controls/ScrollBarControl.h"
#include "PinnedTrayStateStore.h"
#include "TaskbarTooltipPopup.h"

namespace liteshell::modules::taskbar {

// ============================================================================
// 3.2.5 TrayOverflowFlyout: Third-Party System Tray '^' Rounded Grid Flyout
// - Houses unpinned third-party tray icons in a crisp High-DPI rounded grid
// - Supports dragging icons out onto TaskbarWindow to pin inline, and dropping
//   pinned icons onto the flyout to unpin
// - Hides cleanly on click activation so third-party popup menus are never occluded
// ============================================================================

class TrayOverflowFlyout : public os::Win32Window {
public:
    using VisibilityChangedCallback = std::function<void(bool visible)>;
    using HoverStateChangedCallback = std::function<void(bool hovered)>;
    using HoverTooltipCallback = std::function<void(const TaskbarHoverTooltipTarget& target)>;
    using OverflowDragMoveCallback =
        std::function<void(const os::TrayIconEntry& entry, PointI screen_pt)>;
    using OverflowDragDropCallback =
        std::function<bool(const os::TrayIconEntry& entry, PointI screen_pt)>;
    using IsEntryInlineCallback =
        std::function<bool(const os::TrayIconEntry& entry)>;

    inline static constexpr int32_t kMaxGridColumns = 5;
    inline static constexpr float kCellSizeDip = 36.0f;
    inline static constexpr float kCellGapDip = 6.0f;
    inline static constexpr float kIconSizeDip = 16.0f;
    inline static constexpr float kOuterPaddingDip = 10.0f;
    inline static constexpr float kViewportClipInsetDip = 4.0f;
    inline static constexpr float kMaxFlyoutHeightDip = 350.0f;
    inline static constexpr float kScrollbarExtraRightPadDip = 8.0f;
    inline static constexpr float kScrollbarHitTrackWidthDip = 10.0f;
    inline static constexpr float kCellCornerRadiusDip = 6.0f;
    inline static constexpr float kFlyoutGapFromTaskbarDip = 8.0f;
    inline static constexpr uint64_t kMinRedrawThrottleMs = 33;

    TrayOverflowFlyout();
    ~TrayOverflowFlyout() noexcept override;

    bool Initialize(
        const ShellHostContext& ctx,
        os::TrayProtocolParser* tray_parser,
        PinnedTrayStateStore* pinned_store = nullptr);

    void Shutdown() noexcept;

    void Toggle(const RectI& chevron_screen_rect, HMONITOR monitor);
    void ShowFlyout(const RectI& chevron_screen_rect, HMONITOR monitor);
    void HideFlyout() noexcept;

    // Refreshes visible unpinned items when pinning state changes while open.
    void RefreshPinnedFilterAndLayout(const RectI& updated_chevron_rect);

    void SetExternalUnpinDropHighlight(bool active);
    [[nodiscard]] bool ContainsScreenPoint(PointI screen_pt) const noexcept;
    [[nodiscard]] bool IsDraggingIcon() const noexcept { return is_dragging_icon_; }

    [[nodiscard]] bool IsFlyoutOpen() const noexcept { return is_open_ && IsVisible(); }
    [[nodiscard]] bool IsTrayPopupMenuActive() const noexcept;

    void OnTrayEntryChanged(os::TrayChangeType change_type, const os::TrayIconEntry& entry);
    void OnShellWindowEvent(const os::ShellWindowEvent& ev);

    [[nodiscard]] RectI QueryTrayIconScreenRect(
        const os::TrayIconEntry& entry,
        const RectI& chevron_screen_rect) const noexcept;

    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();
    void TrimIcons() noexcept;

    void SetVisibilityChangedCallback(VisibilityChangedCallback cb) {
        visibility_changed_cb_ = std::move(cb);
    }
    void SetHoverStateChangedCallback(HoverStateChangedCallback cb) {
        hover_changed_cb_ = std::move(cb);
    }
    void SetHoverTooltipCallback(HoverTooltipCallback cb) {
        hover_tooltip_cb_ = std::move(cb);
    }
    void SetDragToTaskbarCallbacks(
        OverflowDragMoveCallback move_cb,
        OverflowDragDropCallback drop_cb) {
        drag_move_cb_ = std::move(move_cb);
        drag_drop_cb_ = std::move(drop_cb);
    }
    void SetIsEntryInlineCallback(IsEntryInlineCallback cb) {
        is_entry_inline_cb_ = std::move(cb);
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class OverflowGridWidget;

    bool EnsureWindowAndSurface();
    void RebuildVisibleItemsAndResize();
    void UpdateFlyoutWindowPlacement();
    void PaintFlyoutFrame();
    [[nodiscard]] RectF GetCellLocalRectDip(size_t index) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestCellIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] bool IsPointInsideActiveTrayMenu(PointI screen_pt) const noexcept;
    void BeginTrayIconInvocation(
        const os::TrayIconEntry& entry,
        ui::MouseButton button,
        bool is_double_click);
    void ResetInvocationTracking() noexcept;
    void DemoteBehindActiveTrayPopups() noexcept;
    [[nodiscard]] bool IsRelatedToInvokedTrayApp(DWORD pid) const;
    [[nodiscard]] bool IsActiveInvocationPopupWindow(
        HWND hwnd,
        RECT* out_rc = nullptr) const;
    [[nodiscard]] bool WasVisibleUnminimizedBeforeInvoke(HWND hwnd) const noexcept;
    [[nodiscard]] bool ShouldDismissForAppWindow(
        HWND hwnd,
        bool from_activation) const;
    ID2D1Bitmap1* ResolveTrayEntryBitmap(const os::TrayIconEntry& entry);

    ShellHostContext ctx_{};
    os::TrayProtocolParser* tray_parser_ = nullptr;
    PinnedTrayStateStore* pinned_store_ = nullptr;

    bool is_open_ = false;
    bool backdrop_active_ = false;
    bool is_mouse_inside_ = false;
    bool is_dragging_icon_ = false;
    bool external_unpin_highlight_ = false;
    bool pending_throttled_refresh_ = false;
    bool in_placement_update_ = false;
    uint64_t last_refresh_tick_ms_ = 0;

    RectI anchor_chevron_rect_{};
    RectI target_bounds_px_{};
    HMONITOR anchor_monitor_ = nullptr;
    int32_t grid_cols_ = 1;
    int32_t grid_rows_ = 1;
    float content_height_dip_ = 0.0f;
    float viewport_height_dip_ = 0.0f;
    float scroll_offset_y_dip_ = 0.0f;
    float max_scroll_y_dip_ = 0.0f;

    std::vector<os::TrayIconEntry> visible_entries_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> icon_bitmap_cache_;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    PointF press_down_pos_dip_{};

    // Short-lived cached rect for third-party Shell_NotifyIconGetRect immediately after click
    os::TrayItemKey last_clicked_key_{};
    RectI last_clicked_screen_rect_{};
    uint64_t last_clicked_tick_ms_ = 0;
    uint64_t last_tray_click_tick_ms_ = 0;
    HWND last_invoked_tray_hwnd_ = nullptr;
    uint64_t last_invoked_tick_ms_ = 0;
    bool outside_mouse_was_down_ = false;
    bool z_order_demoted_ = false;
    bool saw_menu_since_invoke_ = false;
    bool invocation_active_ = false;
    bool invoked_is_right_click_ = false;
    bool invoked_is_double_click_ = false;
    bool menu_cancelled_ = false;
    DWORD invoked_pid_ = 0;
    DWORD invoked_parent_pid_ = 0;
    std::wstring invoked_exe_dir_;
    uint64_t last_invocation_activity_ms_ = 0;
    HWND pre_invoke_fg_hwnd_ = nullptr;
    mutable HWND latched_popup_hwnd_ = nullptr;
    std::vector<HWND> pre_invoke_visible_hwnds_;
    mutable std::unordered_map<DWORD, bool> related_pid_cache_;

    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    std::shared_ptr<OverflowGridWidget> grid_widget_;

    EventBus::ScopedSubscription dismiss_all_sub_;
    EventBus::ScopedSubscription flyout_vis_sub_;

    VisibilityChangedCallback visibility_changed_cb_;
    HoverStateChangedCallback hover_changed_cb_;
    HoverTooltipCallback hover_tooltip_cb_;
    OverflowDragMoveCallback drag_move_cb_;
    OverflowDragDropCallback drag_drop_cb_;
    IsEntryInlineCallback is_entry_inline_cb_;
};

} // namespace liteshell::modules::taskbar
