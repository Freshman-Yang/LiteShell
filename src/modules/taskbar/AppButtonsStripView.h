#pragma once

#include "os/pch.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "TaskbarTooltipPopup.h"
#include "TaskbarUiaProvider.h"
#include "WindowTracker.h"

namespace liteshell::modules::taskbar {

// ============================================================================
// 3.2.2 AppButtonsStripView: Start Button + Center/Left App Icons Strip
// ============================================================================

class AppButtonsStripView : public ui::Widget {
public:
    using ThumbnailPeekCallback = std::function<void(
        const TaskbarAppGroup& group,
        const RectI& button_screen_rect,
        bool force_stick_open)>;

    using DismissThumbnailPeekCallback = std::function<void()>;

    using AppContextMenuCallback = std::function<void(
        const TaskbarAppGroup& group,
        const RectI& button_screen_rect,
        PointI screen_pt)>;

    using StartContextMenuCallback = std::function<void(
        const RectI& start_button_screen_rect,
        PointI screen_pt)>;

    using HoverTooltipCallback = std::function<void(const TaskbarHoverTooltipTarget& target)>;

    inline static constexpr float kHorizontalMarginDip = 6.0f;
    inline static constexpr float kStartButtonSizeDip = 40.0f;
    inline static constexpr float kStandardButtonWidthDip = 40.0f;
    inline static constexpr float kCompactButtonWidthDip = 36.0f;
    inline static constexpr float kButtonHeightDip = 40.0f;
    inline static constexpr float kStandardButtonGapDip = 4.0f;
    inline static constexpr float kCompactButtonGapDip = 2.0f;
    inline static constexpr float kAppIconSizeDip = 24.0f;
    inline static constexpr float kPillIdleWidthDip = 6.0f;
    inline static constexpr float kPillActiveWidthDip = 16.0f;
    inline static constexpr float kPillHeightDip = 3.0f;
    inline static constexpr float kStartIconSizeDip = 22.0f;
    inline static constexpr float kThumbnailHoverDelayMs = 400.0f;
    inline static constexpr float kThumbnailHotSwitchDelayMs = 120.0f;
    inline static constexpr float kHoverMovementResetThresholdDip = 3.0f;
    inline static constexpr float kStartDragHoverOpenMs = 400.0f;
    inline static constexpr float kAppDragHoverWakeMs = 500.0f;
    inline static constexpr uint64_t kLaunchDebounceWindowMs = 1200;

    AppButtonsStripView();
    ~AppButtonsStripView() override = default;

    void Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker,
        HMONITOR monitor,
        bool is_primary_monitor);

    void SetMonitor(HMONITOR monitor, bool is_primary_monitor) noexcept {
        monitor_ = monitor;
        is_primary_monitor_ = is_primary_monitor;
    }

    void SetCenterAligned(bool center_aligned);
    [[nodiscard]] bool IsCenterAligned() const noexcept { return center_aligned_; }

    void SetShowTaskViewButton(bool show_task_view_button);
    [[nodiscard]] bool IsTaskViewButtonShown() const noexcept { return show_task_view_button_; }

    // Updates the total width of the taskbar and the reserved right status area width
    // so centered alignment is computed relative to the taskbar while never overlapping the status area.
    void SetTaskbarLayoutMetrics(float total_taskbar_width_dip, float right_status_reserved_width_dip);

    // Returns the horizontal width required to show Start + optional TaskView + all current
    // app groups at standard 40 DIP button width without compacting or horizontal scrolling.
    [[nodiscard]] float GetDesiredStandardWidthDip() const noexcept;

    // Updates the displayed application groups for this monitor.
    void UpdateGroups(std::vector<TaskbarAppGroup> groups);
    void UpdateWindowTitleInPlace(HWND hwnd, std::wstring_view new_title) noexcept;
    [[nodiscard]] const std::vector<TaskbarAppGroup>& GetGroups() const noexcept { return groups_; }

    // Records Start Menu visibility changes to prevent button click anti-reentry flicker.
    void NotifyFlyoutVisibilityChanged(
        events::FlyoutKind kind,
        bool is_visible,
        uint64_t timestamp_ms) noexcept;

    // Executes Win+1~9/0 slot action.
    void ExecuteSlotAction(uint8_t slot_index, events::SlotModifier modifier);

    [[nodiscard]] bool NeedsInteractiveFrameTick() const noexcept;
    [[nodiscard]] bool HasIndeterminateProgress() const noexcept;
    [[nodiscard]] bool NeedsFrameTick() const noexcept;

    // Advances drag-hover wake timers, thumbnail hover timers, and indeterminate progress animations.
    // Returns true if visual state changed and requires repainting.
    bool TickTimers(float delta_ms);

    // External OLE drag-and-drop hover integration (400ms Start Menu wake & 500ms App Window restore).
    void OnExternalDragOver(PointF window_pos_dip);
    void OnExternalDragLeave() noexcept;
    [[nodiscard]] bool IsExternalDragActive() const noexcept { return external_drag_active_; }

    // Screen-space geometry queries for flyout anchoring
    [[nodiscard]] RectI GetStartButtonScreenRect() const noexcept;
    [[nodiscard]] RectI GetTaskViewButtonScreenRect() const noexcept;
    [[nodiscard]] RectI GetAppButtonScreenRect(size_t index) const noexcept;
    [[nodiscard]] bool IsScreenPointOnPreviewableAppSlot(PointI screen_pt) const noexcept;
    void CollectUiaControls(
        std::vector<TaskbarUiaControlInfo>& out,
        uint32_t id_base) const;

    // Callbacks for Part B flyouts & context menus
    void SetThumbnailPeekCallback(ThumbnailPeekCallback cb) { thumbnail_peek_cb_ = std::move(cb); }
    void SetDismissThumbnailPeekCallback(DismissThumbnailPeekCallback cb) {
        dismiss_peek_cb_ = std::move(cb);
    }
    void SetAppContextMenuCallback(AppContextMenuCallback cb) {
        app_context_menu_cb_ = std::move(cb);
    }
    void SetStartContextMenuCallback(StartContextMenuCallback cb) {
        start_context_menu_cb_ = std::move(cb);
    }
    void SetHoverTooltipCallback(HoverTooltipCallback cb) {
        hover_tooltip_cb_ = std::move(cb);
    }
    void SetPeekFlyoutOpenState(
        bool open,
        std::string_view active_group_key = {}) {
        peek_flyout_open_ = open;
        if (open) {
            active_peek_group_key_.assign(active_group_key.data(), active_group_key.size());
        } else {
            active_peek_group_key_.clear();
            slot_hover_elapsed_ms_ = 0.0f;
            if (hovered_slot_index_.has_value()) {
                hover_preview_latched_for_slot_ = true;
            }
        }
    }
    void SetContextMenuOpenState(bool open) noexcept {
        if (context_menu_open_ && !open) {
            last_context_menu_dismiss_tick_ms_ = ::GetTickCount64();
        }
        context_menu_open_ = open;
        if (open) {
            slot_hover_elapsed_ms_ = 0.0f;
            hover_preview_latched_for_slot_ = true;
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }
    }

    [[nodiscard]] bool IsReordering() const noexcept { return is_reordering_; }
    [[nodiscard]] TaskbarHoverTooltipTarget QueryHoverTooltipTargetAt(PointF local_pos_dip) const;

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;

private:
    struct SlotVisualState {
        float pill_width_dip = 0.0f;
        float pill_target_dip = 0.0f;
        ui::AnimationHandle pill_anim_handle = ui::kInvalidAnimationHandle;
        float hover_progress = 0.0f;
        float launch_pulse_progress = 0.0f;
        uint64_t last_launch_tick_ms = 0;
        uint64_t cached_icon_key = 0;
        uint64_t cached_overlay_key = 0;
        bool cached_icon_is_unpinned_app = false;
    };

    void RecalculateButtonLayout();
    [[nodiscard]] RectF GetStartButtonLocalRect() const noexcept { return start_button_rect_dip_; }
    [[nodiscard]] RectF GetSlotViewportLocalRect(size_t index) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestAppSlot(PointF local_pos_dip) const noexcept;
    [[nodiscard]] bool HitTestStartButton(PointF local_pos_dip) const noexcept;
    [[nodiscard]] bool HitTestTaskViewButton(PointF local_pos_dip) const noexcept;

    void InvokeStartButtonLeftClick();
    void InvokeStartButtonRightClick(PointI screen_pt);
    void InvokeTaskViewButtonLeftClick();
    void InvokeAppSlotLeftClick(
        size_t index,
        ui::KeyModifiers modifiers,
        bool was_peek_open_for_slot = false);
    void InvokeAppSlotRightClick(size_t index, PointI screen_pt);
    void LaunchGroupNewInstance(const TaskbarAppGroup& group);
    [[nodiscard]] bool IsHoverSuppressedByContextMenu() const noexcept;

    ID2D1Bitmap1* ResolveGroupIconBitmap(
        const TaskbarAppGroup& group,
        SlotVisualState& vis_state,
        uint32_t dpi);
    ID2D1Bitmap1* ResolveGroupOverlayBitmap(
        const TaskbarAppGroup& group,
        SlotVisualState& vis_state);

    struct CachedBookPageGeometry {
        float width_dip = 0.0f;
        float height_dip = 0.0f;
        float step_dip = 0.0f;
        float stroke_dip = 0.0f;
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> border_geometry;
    };

    [[nodiscard]] ID2D1PathGeometry* ResolveBookPageBorderGeometry(
        ID2D1Factory* d2d_factory,
        float width_dip,
        float height_dip,
        float step_dip,
        float stroke_dip);

    void DrawStartButton(const ui::PaintContext& ctx);
    void DrawTaskViewButton(const ui::PaintContext& ctx);
    void DrawAppSlotButton(
        const ui::PaintContext& ctx,
        size_t index,
        const TaskbarAppGroup& group,
        const RectF& btn_rect_dip);
    void DrawOverflowIndicators(const ui::PaintContext& ctx);
    void InvalidateSlotByIndex(size_t index) noexcept;
    void InvalidateSlotByKey(const std::string& group_key) noexcept;

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    HMONITOR monitor_ = nullptr;
    bool is_primary_monitor_ = true;

    bool center_aligned_ = true;
    bool show_task_view_button_ = true;
    float total_taskbar_width_dip_ = 0.0f;
    float right_status_reserved_width_dip_ = 160.0f;

    std::vector<TaskbarAppGroup> groups_;
    std::unordered_map<std::string, SlotVisualState> visual_states_;

    // Computed layout geometry in local DIP coordinates
    RectF start_button_rect_dip_{};
    RectF task_view_button_rect_dip_{};
    RectF app_strip_clip_rect_dip_{};
    float slot_width_dip_ = kStandardButtonWidthDip;
    float slot_gap_dip_ = kStandardButtonGapDip;
    float total_slots_content_width_dip_ = 0.0f;
    float max_scroll_offset_x_dip_ = 0.0f;
    float scroll_offset_x_dip_ = 0.0f;
    ui::SmoothScrollController smooth_scroll_;

    // Hover & Press state
    bool start_hovered_ = false;
    bool start_pressed_ = false;
    bool right_pressed_start_ = false;
    bool task_view_hovered_ = false;
    bool task_view_pressed_ = false;
    std::optional<size_t> hovered_slot_index_;
    std::optional<size_t> pressed_slot_index_;
    std::optional<size_t> right_pressed_slot_index_;
    PointF press_down_pos_dip_{};

    // Drag-to-reorder state
    bool is_reordering_ = false;
    size_t reorder_source_index_ = 0;
    size_t reorder_current_index_ = 0;
    float reorder_drag_offset_x_dip_ = 0.0f;

    // Hover preview timer & anti-reentry state
    float thumbnail_hover_delay_ms_ = kThumbnailHoverDelayMs;
    float slot_hover_elapsed_ms_ = 0.0f;
    PointF last_hover_move_pos_dip_{-10000.0f, -10000.0f};
    bool hover_preview_latched_for_slot_ = false;
    bool peek_flyout_open_ = false;
    std::string active_peek_group_key_;
    bool peek_was_open_for_pressed_slot_ = false;
    bool context_menu_open_ = false;
    uint64_t last_context_menu_dismiss_tick_ms_ = 0;
    uint64_t last_right_click_tick_ms_ = 0;
    bool start_menu_visible_ = false;
    uint64_t last_start_menu_dismiss_tick_ms_ = 0;
    bool task_view_visible_ = false;

    // External OLE drag-hover state (400ms Start Menu wake / 500ms Window restore)
    bool external_drag_active_ = false;
    bool external_drag_on_start_ = false;
    std::optional<size_t> external_drag_slot_index_;
    float external_drag_hover_ms_ = 0.0f;
    bool external_drag_triggered_ = false;

    // Indeterminate progress animation phase [0..1) and last painted physical pixel bucket
    float indeterminate_phase_ = 0.0f;
    int32_t last_indeterminate_seg_px_ = -1;

    // Cached factory-level union border geometries (standard 40 DIP & compact 36 DIP slots)
    std::array<CachedBookPageGeometry, 2> book_page_geometries_{};
    size_t next_book_geom_slot_ = 0;

    ThumbnailPeekCallback thumbnail_peek_cb_;
    DismissThumbnailPeekCallback dismiss_peek_cb_;
    AppContextMenuCallback app_context_menu_cb_;
    StartContextMenuCallback start_context_menu_cb_;
    HoverTooltipCallback hover_tooltip_cb_;
};

} // namespace liteshell::modules::taskbar
