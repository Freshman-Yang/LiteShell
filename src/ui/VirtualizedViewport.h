#pragma once

#include "os/pch.h"
#include "ui/Widget.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/MarqueeSelectionBox.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::ui {

enum class VirtualizedViewMode : uint8_t {
    List = 0, // Single-column fixed-height row list (Details View, Win+S, Win+V)
    Grid = 1, // Multi-column 2D grid (File Manager Medium/Large Icon Grid, Start Menu All Apps)
};

struct VisibleIndexRange {
    size_t first_index = 0;
    size_t end_index = 0; // Exclusive: [first_index, end_index)

    [[nodiscard]] constexpr size_t Count() const noexcept {
        return (end_index > first_index) ? (end_index - first_index) : 0;
    }

    [[nodiscard]] constexpr bool IsEmpty() const noexcept {
        return end_index <= first_index;
    }
};

// ============================================================================
// 4.1.3 VirtualizedViewport: 100K+ Item List/Grid Virtualizer & Edge Auto-Scroll
// ============================================================================

class VirtualizedViewport : public Widget {
public:
    using ItemPaintCallback = std::function<void(
        const PaintContext& ctx,
        size_t item_index,
        const RectF& item_local_rect_dip,
        WidgetStateFlags item_state)>;

    using ItemStateQueryCallback = std::function<WidgetStateFlags(size_t item_index)>;
    using ItemClickCallback = std::function<void(size_t item_index, const MouseEvent& event)>;
    using ItemDoubleClickCallback = std::function<void(size_t item_index, const MouseEvent& event)>;
    using ItemContextMenuCallback = std::function<void(std::optional<size_t> item_index, const MouseEvent& event)>;

    // Returns true if pressing & dragging at local_item_pos_dip on item_index should start an OLE Drag
    // instead of a Marquee Selection Box (implements conflict-free hit zone).
    using ItemDragHitTestCallback = std::function<bool(size_t item_index, PointF local_item_pos_dip)>;
    using OleDragStartCallback = std::function<void(size_t anchor_item_index, const MouseEvent& event)>;
    using MarqueeSelectionCallback = std::function<void(const RectF& document_rect_dip, MarqueeCombineMode mode)>;

    // Optional Recycled Widget Pool callbacks (when using pooled sub-widgets per visible slot)
    using ItemWidgetFactory = std::function<Widget::Ptr()>;
    using ItemWidgetBinder = std::function<void(Widget* widget, size_t item_index, WidgetStateFlags state)>;

    inline static constexpr float kEdgeAutoScrollZoneDip = 32.0f;       // 32 DIP top/bottom edge zone
    inline static constexpr float kMaxAutoScrollSpeedDipPerSec = 1400.0f;
    inline static constexpr float kScrollBarProximityZoneDip = 28.0f;
    inline static constexpr float kGridExpandedLabelOverflowDip = 168.0f;

    VirtualizedViewport();
    ~VirtualizedViewport() override = default;

    // ------------------------------------------------------------------------
    // Data Source & Layout Mode Configuration
    // ------------------------------------------------------------------------

    void SetItemCount(size_t count);
    [[nodiscard]] size_t GetItemCount() const noexcept { return item_count_; }

    void SetViewMode(VirtualizedViewMode mode);
    [[nodiscard]] VirtualizedViewMode GetViewMode() const noexcept { return view_mode_; }

    // For List mode: fixed row height and vertical gap in DIP.
    void SetListRowHeight(float row_height_dip, float row_gap_dip = 0.0f);
    [[nodiscard]] float GetListRowHeight() const noexcept { return list_row_height_dip_; }
    [[nodiscard]] float GetListRowGap() const noexcept { return list_row_gap_dip_; }
    [[nodiscard]] float GetListRowStep() const noexcept { return list_row_height_dip_ + list_row_gap_dip_; }

    // For Grid mode: cell dimensions and spacing.
    void SetGridCellParams(const GridParams& params);
    [[nodiscard]] const GridParams& GetGridCellParams() const noexcept { return grid_cell_params_; }

    // Optional sticky header height at the top of the viewport (e.g., Details View column header bar).
    void SetHeaderHeight(float header_height_dip);
    [[nodiscard]] float GetHeaderHeight() const noexcept { return header_height_dip_; }

    void SetOverscanRows(uint32_t overscan_rows) noexcept { overscan_rows_ = overscan_rows; }
    [[nodiscard]] uint32_t GetOverscanRows() const noexcept { return overscan_rows_; }

    // Menu/dropdown mode: trigger item click strictly on MouseUp when released on the pressed item,
    // without arming OLE drag or marquee selection on MouseDown.
    void SetClickOnMouseUpOnly(bool enabled) noexcept { click_on_mouse_up_only_ = enabled; }
    [[nodiscard]] bool IsClickOnMouseUpOnly() const noexcept { return click_on_mouse_up_only_; }

    // ------------------------------------------------------------------------
    // Scroll Offset, Coordinate Spaces & Visible Range Queries
    // ------------------------------------------------------------------------

    void ScrollToOffset(float scroll_y_dip, bool animate = false);
    void ScrollByDelta(float delta_y_dip, bool animate = false);
    void EnsureItemVisible(size_t item_index, bool animate = false);

    [[nodiscard]] float GetScrollOffsetY() const noexcept { return scroll_offset_y_dip_; }
    [[nodiscard]] float GetTotalDocumentHeight() const noexcept;
    [[nodiscard]] float GetMaxScrollOffsetY() const noexcept;
    [[nodiscard]] RectF GetViewportContentLocalRect() const noexcept;

    // Converts between Viewport Local DIP coordinates and Document Logical Space coordinates.
    [[nodiscard]] PointF ViewportLocalToDocument(PointF local_pt_dip) const noexcept;
    [[nodiscard]] PointF DocumentToViewportLocal(PointF doc_pt_dip) const noexcept;

    // Computes O(1) visible index range [first_index, end_index) including overscan buffer.
    [[nodiscard]] VisibleIndexRange ComputeVisibleIndexRange() const noexcept;
    [[nodiscard]] VisibleIndexRange ComputeVisibleIndexRangeAtOffset(
        float offset_y_dip,
        uint32_t leading_overscan_rows,
        uint32_t trailing_overscan_rows) const noexcept;

    // Computes O(1) item bounds in Document Space or Viewport Local Space.
    [[nodiscard]] RectF GetItemDocumentRect(size_t item_index) const noexcept;
    [[nodiscard]] RectF GetItemViewportLocalRect(size_t item_index) const noexcept;
    [[nodiscard]] RectF GetItemVisualDirtyRectLocal(size_t item_index) const noexcept;
    void InvalidateItemIndex(size_t item_index);
    void InvalidateItemPair(std::optional<size_t> old_index, std::optional<size_t> new_index);

    // O(1) item hit-testing in Document Space or Viewport Local Space.
    [[nodiscard]] std::optional<size_t> HitTestItemAtDocumentPoint(PointF doc_pt_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestItemAtViewportLocalPoint(PointF local_pt_dip) const noexcept;

    // Collects all item indices whose document bounds intersect the given Document Space rectangle.
    void QueryItemsIntersectingDocumentRect(
        const RectF& document_rect_dip,
        std::vector<size_t>& out_indices) const;

    // ------------------------------------------------------------------------
    // Edge Auto-Scroll (32 DIP Hot-Zone Linear Acceleration)
    // ------------------------------------------------------------------------

    // Computes linear auto-scroll velocity (in DIP/sec) when pointer is in top/bottom 32 DIP edge zone
    // or outside viewport bounds. Negative = scroll up, Positive = scroll down, 0 = no auto-scroll.
    [[nodiscard]] float ComputeEdgeAutoScrollVelocityDipPerSec(float pointer_local_y_dip) const noexcept;

    // Begins or updates external drag (e.g., OLE Drag Over) edge auto-scroll tracking.
    void UpdateExternalDragPointer(PointF local_pos_dip) noexcept;
    void StopEdgeAutoScroll() noexcept;
    [[nodiscard]] bool IsEdgeAutoScrolling() const noexcept {
        return std::abs(edge_auto_scroll_velocity_dip_per_sec_) > 0.5f;
    }

    // Advances edge auto-scroll on VSync tick (automatically updates document-anchored marquee!).
    bool TickEdgeAutoScroll(float delta_ms);

    // ------------------------------------------------------------------------
    // Callbacks, Recycled Pool & Embedded Controls
    // ------------------------------------------------------------------------

    void SetItemPaintCallback(ItemPaintCallback callback) { item_paint_cb_ = std::move(callback); }
    void SetItemStateQueryCallback(ItemStateQueryCallback callback) { item_state_cb_ = std::move(callback); }
    void SetItemClickCallback(ItemClickCallback callback) { item_click_cb_ = std::move(callback); }
    void SetItemDoubleClickCallback(ItemDoubleClickCallback callback) { item_dblclick_cb_ = std::move(callback); }
    void SetItemContextMenuCallback(ItemContextMenuCallback callback) { item_context_menu_cb_ = std::move(callback); }
    void SetItemDragHitTestCallback(ItemDragHitTestCallback callback) { item_drag_hittest_cb_ = std::move(callback); }
    void SetOleDragStartCallback(OleDragStartCallback callback) { ole_drag_start_cb_ = std::move(callback); }
    void SetMarqueeSelectionCallback(MarqueeSelectionCallback callback);

    void SetRecycledWidgetPool(ItemWidgetFactory factory, ItemWidgetBinder binder);

    void SetHoveredItemIndex(std::optional<size_t> index);
    [[nodiscard]] std::optional<size_t> GetHoveredItemIndex() const noexcept { return hovered_item_index_; }

    using ScrollTargetCallback = std::function<void(float target_offset_y_dip, float direction_sign)>;
    [[nodiscard]] ScrollBarControl* GetVerticalScrollBar() const noexcept { return v_scrollbar_.get(); }
    [[nodiscard]] bool IsSmoothScrolling() const noexcept { return smooth_scroll_.IsAnimating(); }
    [[nodiscard]] bool IsFastSmoothScrolling() const noexcept { return smooth_scroll_.IsFastScrolling(); }
    void SetOnSmoothScrollSettled(SmoothScrollController::SettledCallback cb) {
        smooth_scroll_.SetOnSettledCallback(std::move(cb));
    }
    void SetOnScrollTargetChanged(ScrollTargetCallback cb) {
        on_scroll_target_changed_cb_ = std::move(cb);
    }
    [[nodiscard]] MarqueeSelectionBox& GetMarqueeBox() noexcept { return marquee_box_; }
    [[nodiscard]] const MarqueeSelectionBox& GetMarqueeBox() const noexcept { return marquee_box_; }

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnPaintOverlay(const PaintContext& ctx) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;

    [[nodiscard]] virtual bool ShouldAllowItemHoverAtViewportPoint(PointF local_pt_dip) const noexcept {
        (void)local_pt_dip;
        return true;
    }
    void OnMouseDoubleClick(MouseEvent& event) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnMouseCaptureLost() override;

private:
    void ApplyScrollOffsetImmediate(float scroll_y_dip);
    void SyncScrollBarMetrics();
    void SyncRecycledWidgets();
    void StartOrStopEdgeAutoScrollLoop();

    size_t item_count_ = 0;
    VirtualizedViewMode view_mode_ = VirtualizedViewMode::List;

    float list_row_height_dip_ = 32.0f;
    float list_row_gap_dip_ = 2.0f;
    GridParams grid_cell_params_{};
    GridMetrics cached_grid_metrics_{};

    float header_height_dip_ = 0.0f;
    uint32_t overscan_rows_ = 2;
    float scroll_offset_y_dip_ = 0.0f;

    std::optional<size_t> hovered_item_index_;
    std::optional<size_t> pressed_item_index_;
    std::optional<size_t> middle_pressed_item_index_;
    bool pending_ole_drag_ = false;
    bool clicked_on_mouse_down_ = false;
    bool click_on_mouse_up_only_ = false;
    PointF press_down_local_pos_dip_{0.0f, 0.0f};
    PointF last_pointer_local_pos_dip_{0.0f, 0.0f};

    float edge_auto_scroll_velocity_dip_per_sec_ = 0.0f;
    float edge_auto_scroll_accum_dip_ = 0.0f;
    AnimationHandle auto_scroll_anim_handle_ = kInvalidAnimationHandle;
    SmoothScrollController smooth_scroll_;

    std::shared_ptr<ScrollBarControl> v_scrollbar_;
    MarqueeSelectionBox marquee_box_;

    ItemPaintCallback item_paint_cb_;
    ItemStateQueryCallback item_state_cb_;
    ItemClickCallback item_click_cb_;
    ItemDoubleClickCallback item_dblclick_cb_;
    ItemContextMenuCallback item_context_menu_cb_;
    ItemDragHitTestCallback item_drag_hittest_cb_;
    OleDragStartCallback ole_drag_start_cb_;
    MarqueeSelectionCallback marquee_selection_cb_;
    ScrollTargetCallback on_scroll_target_changed_cb_;

    ItemWidgetFactory widget_factory_;
    ItemWidgetBinder widget_binder_;
    std::vector<Widget::Ptr> recycled_pool_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::VirtualizedViewMode;
using ui::VirtualizedViewport;
using ui::VisibleIndexRange;
} // namespace liteshell
