#pragma once

#include "os/pch.h"
#include "LunarCalendar.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"

namespace liteshell::modules {

// ============================================================================
// 3.4.2 Calendar & Clock Flyout Window (Phase 4B Redesign)
// - Self-contained 1900-2100 LunarCalendar + 24 Solar Terms + Holidays
// - Top Header Card: Full Gregorian + Weekday + Lunar Year/Month/Day detail,
//   live HH:mm:ss clock, quick "今" return button, and Collapse/Expand chevron
// - Smooth 180ms EaseOutExpo Collapse/Expand height & opacity animation
// - Smooth 200ms EaseOutCubic vertical dual-grid month transition + wheel/drag
// ============================================================================

enum class CalendarViewMode : uint8_t {
    MonthDays   = 0,
    YearMonths  = 1,
    DecadeYears = 2,
};

class CalendarFlyoutWindow : public Win32Window {
public:
    using VisibilityChangedCallback = std::function<void(bool visible, HMONITOR monitor)>;
    using BoundsChangedCallback = std::function<void(const RectI& bounds_px, HMONITOR monitor, uint32_t dpi)>;
    using CompanionContainsPointCallback = std::function<bool(PointI screen_pt)>;

    inline static constexpr float kFlyoutWidthDip = 360.0f;
    inline static constexpr float kCollapsedHeightDip = 88.0f;
    inline static constexpr float kExpandedHeightDip = 440.0f;
    inline static constexpr float kFlyoutHeightDip = kExpandedHeightDip;
    inline static constexpr float kScreenEdgeMarginDip = 12.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f;

    CalendarFlyoutWindow();
    ~CalendarFlyoutWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowFlyout(HMONITOR target_monitor, bool from_keyboard = false);
    void HideFlyout(bool notify_bus = true);
    void ToggleFlyout(HMONITOR target_monitor, const RECT& anchor_btn_rect, bool from_keyboard);

    [[nodiscard]] bool IsFlyoutVisible() const noexcept { return is_flyout_visible_; }
    [[nodiscard]] bool IsCollapsed() const noexcept { return is_collapsed_; }
    [[nodiscard]] CalendarViewMode GetViewMode() const noexcept { return view_mode_; }
    [[nodiscard]] HMONITOR GetActiveMonitor() const noexcept { return active_monitor_; }
    [[nodiscard]] RectI GetTargetBoundsPx() const noexcept { return target_bounds_px_; }
    [[nodiscard]] uint64_t GetLastDeactivateTickMs() const noexcept { return last_deactivate_tick_ms_; }
    [[nodiscard]] PointI GetLastDeactivateCursorPt() const noexcept { return last_deactivate_cursor_pt_; }

    void SetCollapsed(bool collapsed, bool animate = true);
    void ToggleCollapsed(bool animate = true);
    void SetViewMode(CalendarViewMode mode);
    void StepUpViewLevel();
    void StepBrowsedView(int32_t dir, bool animate = true);

    void SetFirstDayOfWeekMonday(bool monday_first);
    [[nodiscard]] bool IsFirstDayOfWeekMonday() const noexcept { return monday_first_; }

    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void RepositionOnActiveMonitor();
    void TrimResources();

    void SetVisibilityChangedCallback(VisibilityChangedCallback callback) {
        visibility_changed_cb_ = std::move(callback);
    }
    void SetBoundsChangedCallback(BoundsChangedCallback callback) {
        bounds_changed_cb_ = std::move(callback);
    }
    void SetCompanionContainsPointCallback(CompanionContainsPointCallback callback) {
        companion_contains_pt_cb_ = std::move(callback);
    }

    // Month & selection navigation
    void StepBrowsedMonth(int32_t delta_months, bool animate = true, float initial_offset_dip = 0.0f);
    void JumpToToday(bool animate = true);
    void SelectCellAtIndex(size_t cell_index);
    void MoveSelectionByDays(int32_t delta_days);

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class CalendarGridWidget;
    friend class CalendarGridWidget;

    struct CalendarCellData {
        int32_t year = 2026;
        int32_t month = 1;
        int32_t day = 1;
        bool is_current_month = true;
        bool is_today = false;
        bool is_selected = false;

        std::wstring day_number_text;
        std::wstring sub_label_text;
        bool highlight_sub_label = false;
        LunarCalendarDate lunar_info{};
    };

    using MonthGridArray = std::array<CalendarCellData, 42>;

    bool EnsureWindowAndSurface();
    void BuildWidgetTree();
    bool SyncClockAndCheckMidnightRollover();
    void BuildGridForMonth(int32_t year, int32_t month, MonthGridArray& out_cells) const;
    void RebuildAllGrids();
    void UpdateHeaderLabels();
    void UpdateNavigationButtonsState();
    void ApplyCollapseFrameGeometry(float progress, uint32_t dpi_override = 0);

    void ArmSecondAlignedClockTimer() noexcept;
    void DisarmClockTimer() noexcept;
    void ArmVSyncTimerIfNeeded() noexcept;
    void DisarmVSyncTimer() noexcept;
    void StartOutsideWatchTimer() noexcept;
    void StopOutsideWatchTimer() noexcept;

    void ResolveMonitorGeometry(
        HMONITOR target_monitor,
        RectI& out_mon_rect,
        RectI& out_work_rect,
        int32_t& out_expanded_taskbar_top,
        uint32_t& out_dpi,
        uint32_t dpi_override = 0) const noexcept;
    [[nodiscard]] RectI ComputeFlyoutBoundsForHeightDip(
        HMONITOR target_monitor,
        float desired_height_dip,
        uint32_t& out_dpi,
        uint32_t dpi_override = 0) const noexcept;
    [[nodiscard]] float GetTargetFlyoutHeightDip() const noexcept {
        return is_collapsed_ ? kCollapsedHeightDip : kExpandedHeightDip;
    }

    static void AddMonths(int32_t& year, int32_t& month, int32_t delta_months) noexcept;
    static void StepGregorianDaysUnclamped(int32_t& year, int32_t& month, int32_t& day, int32_t delta_days) noexcept;
    static void AddDays(int32_t& year, int32_t& month, int32_t& day, int32_t delta_days) noexcept;

    ShellHostContext ctx_{};
    SwapChainSurface surface_;
    WidgetHost widget_host_;

    bool is_flyout_visible_ = false;
    bool is_opening_ = false;
    bool is_repositioning_ = false;
    bool is_closing_anim_ = false;
    bool is_collapsed_ = false;
    bool auto_collapsed_for_height_ = false;
    float collapse_progress_ = 0.0f; // 0.0 = Expanded, 1.0 = Collapsed
    bool backdrop_active_ = false;
    bool monday_first_ = true;
    float corner_radius_dip_ = kCornerRadiusDip;
    HMONITOR active_monitor_ = nullptr;
    HWND observed_foreground_hwnd_ = nullptr;
    RectI target_bounds_px_{};

    RECT last_anchor_button_rect_{};
    uint64_t last_open_tick_ms_ = 0;
    uint64_t last_deactivate_tick_ms_ = 0;
    PointI last_deactivate_cursor_pt_{0, 0};
    HMONITOR last_deactivate_monitor_ = nullptr;

    bool clock_timer_armed_ = false;
    bool vsync_timer_armed_ = false;
    bool outside_watch_timer_active_ = false;
    bool outside_watch_mouse_was_down_ = false;

    // Real-time clock & Today anchor state
    SYSTEMTIME current_local_time_{};
    int32_t today_year_ = 2026;
    int32_t today_month_ = 1;
    int32_t today_day_ = 1;
    LunarCalendarDate today_lunar_info_{};

    // Browsed month & selected date state
    CalendarViewMode view_mode_ = CalendarViewMode::MonthDays;
    int32_t browsed_year_ = 2026;
    int32_t browsed_month_ = 1;
    int32_t selected_year_ = 2026;
    int32_t selected_month_ = 1;
    int32_t selected_day_ = 1;
    LunarCalendarDate selected_lunar_info_{};

    MonthGridArray cells_{};
    MonthGridArray outgoing_cells_{};
    MonthGridArray prev_preview_cells_{};
    MonthGridArray next_preview_cells_{};

    // Smooth vertical month slide state
    bool month_anim_active_ = false;
    int32_t month_anim_dir_ = 0;       // +1 = sliding up to next month, -1 = sliding down to prev month
    float month_anim_progress_ = 1.0f; // 0.0 -> 1.0

    // Embedded UI Controls
    std::shared_ptr<CalendarGridWidget> root_widget_;
    std::shared_ptr<ButtonControl> today_jump_btn_;
    std::shared_ptr<ButtonControl> collapse_btn_;
    std::shared_ptr<ButtonControl> prev_month_btn_;
    std::shared_ptr<ButtonControl> next_month_btn_;

    std::wstring header_primary_text_;
    std::wstring header_secondary_text_;
    std::wstring header_badge_text_;
    std::wstring almanac_primary_text_;
    std::wstring almanac_secondary_text_;
    std::wstring month_nav_title_text_;

    VisibilityChangedCallback visibility_changed_cb_;
    BoundsChangedCallback bounds_changed_cb_;
    CompanionContainsPointCallback companion_contains_pt_cb_;
};

} // namespace liteshell::modules
