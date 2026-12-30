#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ScrollBarControl.h"

#include <deque>
#include <functional>
#include <unordered_map>
#include <vector>

namespace liteshell::modules {

// ============================================================================
// Lightweight Notification Center Flyout Window (Docked Above Calendar)
// - Native Win11-style dual-card companion docked cleanly above CalendarFlyoutWindow
// - Adaptive height: clean 144 DIP headerless card when empty, smoothly grows to fit items
//   capped to available work area above Calendar (high-DPI / Surface Pro friendly)
// - Session-scoped in-memory history (max 50), ordered newest-to-oldest,
//   unified interactive capsule scrollbar, top-right icon+label DND toggle,
//   single/middle-click dismiss, per-app mute, and Clear All
// - Zero GPU surface residency when hidden (SuspendSurfaceResources)
// ============================================================================

class NotificationCenterWindow : public Win32Window {
public:
    inline static constexpr float kPanelWidthDip = 360.0f;
    inline static constexpr float kCalendarGapDip = 10.0f;
    inline static constexpr float kScreenTopMarginDip = 12.0f;
    inline static constexpr float kTopActionHeightDip = 36.0f;
    inline static constexpr float kEmptyHeightDip = 144.0f;
    inline static constexpr float kMaxPanelHeightDip = 460.0f;
    inline static constexpr size_t kMaxHistoryItems = 50;

    NotificationCenterWindow();
    ~NotificationCenterWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ApplyConfig(const FlyoutsConfig& cfg);

    // History management (newest at front -> oldest at back)
    void RecordNotification(const ShowNotificationToastEvent& event);
    void RemoveByWinRtId(uint32_t winrt_id);
    void RemoveByToastEvent(const ShowNotificationToastEvent& event);
    void RemoveAllFromApp(std::wstring_view app_id, std::wstring_view app_name);
    void ClearAll();

    // Docked lifecycle synchronized with CalendarFlyoutWindow
    void ShowDockedAbove(
        const RectI& calendar_bounds_px,
        HMONITOR monitor,
        uint32_t dpi,
        HWND anchor_calendar_hwnd = nullptr);
    void RepositionAbove(const RectI& calendar_bounds_px, HMONITOR monitor, uint32_t dpi);
    void HidePanel() noexcept;

    [[nodiscard]] bool IsPanelVisible() const noexcept { return is_visible_; }
    [[nodiscard]] bool ContainsScreenPoint(PointI pt) const noexcept;
    [[nodiscard]] uint32_t GetTotalCount() const noexcept { return static_cast<uint32_t>(items_.size()); }
    [[nodiscard]] uint32_t GetUnreadCount() const noexcept;
    [[nodiscard]] bool IsDoNotDisturb() const noexcept { return do_not_disturb_; }
    void SetDoNotDisturb(bool enabled);
    void SetDoNotDisturbScheduleEnabled(bool enabled);
    void ReevaluateDoNotDisturbSchedule();
    void OnMonitorOcclusionChanged(HMONITOR monitor, OcclusionState state);
    void OnDisplayTopologyChanged(const std::vector<MonitorDescriptor>& monitors);
    void OnDisplayConfigChanged();

    void SetRequestCloseAllCallback(std::function<void()> cb) {
        request_close_all_cb_ = std::move(cb);
    }
    void SetDndStateChangedCallback(std::function<void(bool)> cb) {
        dnd_state_changed_cb_ = std::move(cb);
    }

    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void TrimResources();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    enum class HitZone : uint8_t {
        None = 0,
        DndButton = 1,
        ClearAllButton = 2,
        ItemBody = 3,
        ItemMuteButton = 4,
        ItemCloseButton = 5,
    };

    struct HistoryItem {
        uint64_t history_id = 0;
        ShowNotificationToastEvent data;
        uint64_t created_filetime = 0;
        bool is_unread = false;
        float height_dip = 68.0f;
        float y_content_dip = 0.0f;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon_bitmap;

        // Cached rects in window-local DIPs during layout/render
        RectF card_rect{};
        RectF mute_btn_rect{};
        RectF close_btn_rect{};
    };

    bool EnsureWindowAndSurface();
    void RecalculateContentMetrics();
    [[nodiscard]] RectI ComputeDockedBounds(
        const RectI& calendar_bounds_px,
        HMONITOR monitor,
        uint32_t dpi,
        float& out_viewport_h_dip) const noexcept;
    void ApplyDockedGeometry();
    void SyncDockedZOrder(bool include_show_flag = false) noexcept;
    void RenderFrame();

    void ToggleDoNotDisturb();
    void EvaluateDoNotDisturbRules(bool force_publish = false);
    void RefreshDuplicatingDisplayState() noexcept;
    void SeedFullscreenOcclusionFromMonitors() noexcept;
    [[nodiscard]] bool HasFullscreenMonitor() const noexcept;
    void SyncDisplayConfigWnfSubscription() noexcept;
    void UnsubscribeDisplayConfigWnf() noexcept;
    void UpdateScheduleTimer(uint32_t delay_ms) noexcept;
    void StopScheduleTimer() noexcept;
    static void CALLBACK OnScheduleTimerCallback(
        PTP_CALLBACK_INSTANCE instance,
        PVOID context,
        PTP_TIMER timer) noexcept;
    static LONG NTAPI OnDisplayConfigWnfCallback(
        uint64_t state_name,
        uint32_t change_stamp,
        void* type_id,
        void* callback_context,
        const void* buffer,
        uint32_t length) noexcept;
    void MarkAllRead() noexcept;
    void PublishStateIfChanged(bool force = false);
    void ActivateItem(size_t index);
    void DismissItem(size_t index);
    void MuteAppFromItem(size_t index);

    [[nodiscard]] float MeasureItemHeightDip(const ShowNotificationToastEvent& ev) const noexcept;
    [[nodiscard]] std::wstring FormatRelativeTime(uint64_t created_ft) const;
    ID2D1Bitmap1* EnsureItemIconBitmap(HistoryItem& item);

    [[nodiscard]] bool HasScrollbar() const noexcept {
        return !items_.empty() &&
               total_content_height_dip_ > viewport_height_dip_ + 1.0f &&
               viewport_height_dip_ > 24.0f;
    }
    [[nodiscard]] RectF GetScrollbarTrackRect(float panel_w_dip, float panel_h_dip) const noexcept;
    [[nodiscard]] PointF ClientPxToDip(PointI client_px) const noexcept;
    [[nodiscard]] std::pair<HitZone, int32_t> HitTestDip(PointF dip_pt) const noexcept;
    void UpdateHoverFromDip(PointF dip_pt);
    void UpdateTooltipForHover() noexcept;
    void DismissTooltip() noexcept;
    void PaintHoverTooltip(ID2D1DeviceContext* dc, BrushAndFontCache* brushes, const SizeF& size_dip) const;
    void ClampScrollOffset() noexcept;
    void UpdateHoverFromCursor();

    ShellHostContext ctx_{};
    SwapChainSurface surface_;

    bool initialized_ = false;
    bool is_visible_ = false;
    bool is_repositioning_ = false;
    bool hidden_for_insufficient_space_ = false;
    bool backdrop_active_ = false;
    bool tracking_mouse_leave_ = false;
    bool do_not_disturb_ = false;
    bool manual_do_not_disturb_ = false;
    bool dnd_schedule_enabled_ = false;
    int32_t dnd_schedule_start_hour_ = 22;
    int32_t dnd_schedule_end_hour_ = 7;
    bool dnd_when_duplicating_ = true;
    bool dnd_when_fullscreen_ = true;
    bool dnd_after_feature_update_ = true;
    bool duplicating_display_active_ = false;
    bool duplicating_suppressed_ = false;
    bool fullscreen_suppressed_ = false;
    bool post_feature_update_active_ = false;
    bool post_update_suppressed_ = false;
    std::optional<int64_t> last_schedule_period_key_;
    std::optional<bool> schedule_manual_override_;
    std::unordered_map<HMONITOR, OcclusionState> monitor_occlusion_;
    std::shared_ptr<std::atomic<bool>> alive_token_{std::make_shared<std::atomic<bool>>(true)};
    PTP_TIMER schedule_timer_ = nullptr;
    void* display_config_wnf_sub_ = nullptr;
    std::function<void(bool)> dnd_state_changed_cb_;
    bool has_published_state_ = false;
    bool last_published_dnd_ = false;
    uint32_t last_published_unread_ = 0;
    uint32_t last_published_total_ = 0;
    float corner_radius_dip_ = 8.0f;

    HMONITOR active_monitor_ = nullptr;
    uint32_t active_dpi_ = 96;
    HWND anchor_calendar_hwnd_ = nullptr;
    RectI anchor_calendar_bounds_px_{};

    uint64_t next_history_id_ = 1;
    std::deque<HistoryItem> items_;

    float total_content_height_dip_ = 0.0f;
    float viewport_height_dip_ = 0.0f;
    float scroll_offset_dip_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::WidgetHost anim_host_;
    ui::Widget::Ptr anim_owner_;
    ui::SmoothScrollController smooth_scroll_;
    bool in_wheel_dispatch_ = false;
    bool wheel_frame0_changed_ = false;

    // Header button cached rects (DIP)
    RectF dnd_btn_rect_{};
    RectF clear_btn_rect_{};

    HitZone hovered_zone_ = HitZone::None;
    int32_t hovered_item_index_ = -1;
    HitZone pressed_zone_ = HitZone::None;
    int32_t pressed_item_index_ = -1;

    // Lightweight one-shot hover tooltip (zero idle wakeups)
    bool tooltip_timer_armed_ = false;
    bool tooltip_visible_ = false;
    HitZone tooltip_zone_ = HitZone::None;
    int32_t tooltip_item_index_ = -1;
    HitZone tooltip_suppressed_zone_ = HitZone::None;
    int32_t tooltip_suppressed_item_index_ = -1;
    std::wstring tooltip_text_;
    RectF tooltip_anchor_rect_{};

    std::function<void()> request_close_all_cb_;
};

} // namespace liteshell::modules
