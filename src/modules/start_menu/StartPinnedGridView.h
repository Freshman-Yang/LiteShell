#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/PinnedItemsManager.h"
#include "ui/Widget.h"
#include "ui/controls/InlineEditBox.h"

namespace liteshell::modules {

// ============================================================================
// 3.3.1 - 3.3.4 StartPinnedGridView:
// - 6x6 Flow-Compact Pinned Apps Grid (36 items per page, zero preset at boot)
// - Vertical Smooth Pagination & Right-Side Capsule Pagination Dots
// - Drag-and-Drop Reorder with Real-Time Flow Shift & 350ms Cross-Page Auto-Flip
// - Non-Destructive F2 Inline Rename (modifies pinned.toml display name only)
// - Pure Arrow-Key / PageUp / PageDown / Home / End / Enter / Shift+F10 Navigation
// ============================================================================

class StartPinnedGridView : public ui::Widget {
public:
    using ActivateItemCallback = std::function<void(const core::PinnedAppItem& item, bool force_admin)>;
    using ItemContextMenuCallback = std::function<void(size_t item_index, const core::PinnedAppItem& item, PointI screen_pt)>;
    using TabNavigationCallback = std::function<void(bool forward)>;
    using ArmOneShotTimerCallback = std::function<void(uint32_t delay_ms)>;
    using ExternalDragOutCallback = std::function<void(const core::PinnedAppItem& item)>;

    inline static constexpr int32_t kDefaultColumns = 6;
    inline static constexpr int32_t kDefaultRows = 6;
    inline static constexpr uint64_t kCrossPageHoverDelayMs = 350; // 350ms auto-page flip
    inline static constexpr uint64_t kTouchLongPressDelayMs = 500;
    inline static constexpr uint64_t kTouchDragHoldMinMs = 260;
    inline static constexpr float kHeaderHeightDip = 0.0f;
    inline static constexpr float kPaginationStripWidthDip = 24.0f;
    inline static constexpr float kEdgeFlipHotZoneDip = 28.0f;
    inline static constexpr float kIconSizeDip = 36.0f;
    inline static constexpr float kCellInsetHorizontalDip = 4.0f;
    inline static constexpr float kCellInsetVerticalDip = 3.0f;
    inline static constexpr float kIconLabelGapDip = 6.0f;
    inline static constexpr float kMinCellHeightDip = 64.0f;
    inline static constexpr float kDragThresholdDip = 4.0f;
    inline static constexpr float kDragSlotHysteresisFraction = 0.14f;
    inline static constexpr float kSlotSpringDecayRate = 22.0f;
    inline static constexpr float kSlotOffsetSnapEpsilonDip = 0.5f;

    StartPinnedGridView();
    ~StartPinnedGridView() override = default;

    void BindServices(
        shell_view::PinnedItemsManager* pinned_mgr,
        shell_view::IconExtractionPipeline* icon_pipeline,
        core::TextureResourcePool* texture_pool,
        core::EventBus* event_bus);

    // Updates grid dimensions from config.toml [start_menu] (locked 6x6 by default).
    void SetGridDimensions(int32_t columns, int32_t rows);
    [[nodiscard]] int32_t GetColumns() const noexcept { return columns_; }
    [[nodiscard]] int32_t GetRows() const noexcept { return rows_; }
    [[nodiscard]] size_t GetItemsPerPage() const noexcept {
        return static_cast<size_t>((std::max)(1, columns_) * (std::max)(1, rows_));
    }

    // Reloads items from PinnedItemsManager and clamps pagination & focus state.
    void RefreshItemsFromManager(bool request_textures_if_visible = false);
    void SetItems(std::vector<core::PinnedAppItem> items);
    [[nodiscard]] const std::vector<core::PinnedAppItem>& GetItems() const noexcept { return items_; }

    // Pagination control
    [[nodiscard]] size_t GetPageCount() const noexcept;
    [[nodiscard]] size_t GetCurrentPage() const noexcept { return current_page_; }
    void SetCurrentPage(size_t page_index, bool animate = true);

    // Focus & Selection management
    void SetFocusedItemIndex(std::optional<size_t> index, bool ensure_page_visible = true);
    [[nodiscard]] std::optional<size_t> GetFocusedItemIndex() const noexcept { return focused_index_; }
    void SetShowKeyboardFocusRing(bool show) noexcept;
    void FocusFirstItemOnCurrentPage();
    void FocusLastItemOnCurrentPage();
    void ClearRequestedIconTracking() noexcept { requested_icon_keys_.clear(); }
    void SetRecycleBinEmpty(bool is_empty);

    // Non-destructive F2 inline rename
    bool BeginInlineRename(size_t item_index);
    void CommitInlineRename();
    void CancelInlineRename();
    [[nodiscard]] bool IsInlineRenaming() const noexcept { return renaming_index_.has_value(); }

    // Drag-and-drop & cross-page hover timer tick (invoked via one-shot 350ms host timer)
    [[nodiscard]] bool IsDraggingItem() const noexcept {
        return is_dragging_item_ || is_external_dragging_ || is_ole_reorder_dragging_;
    }
    bool TickCrossPageDragHover();
    void CancelActiveDrag(bool animate = true);

    // Touch gesture coordination (swipe page / long-press menu / long-press drag)
    void SetActivePointerIsTouch(bool is_touch) noexcept { active_pointer_is_touch_ = is_touch; }
    bool OnTouchLongPressTimerFired();
    bool HandleContextMenuKeyOrGesture(PointI screen_pt, bool from_keyboard);

    // External file/shortcut OLE drag-and-drop onto the 6x6 grid
    void OnExternalDragOver(PointF local_pos_dip);
    void OnExternalDragLeave();
    [[nodiscard]] std::optional<size_t> ConsumeExternalDropSlot(PointF local_pos_dip);
    size_t PinDroppedPaths(
        std::span<const std::wstring> dropped_paths,
        std::optional<size_t> insert_at_slot = std::nullopt);

    // Seamless reorder when an outbound pinned-item OLE drag re-enters Start Menu
    void OnOutboundReorderDragOver(PointF local_pos_dip, std::string_view source_item_id);
    void OnOutboundReorderDragLeave();
    [[nodiscard]] bool CommitOutboundReorderDrop(PointF local_pos_dip, std::string_view source_item_id);

    // Callbacks
    void SetOnActivateItem(ActivateItemCallback callback) { on_activate_item_ = std::move(callback); }
    void SetOnItemContextMenu(ItemContextMenuCallback callback) { on_context_menu_ = std::move(callback); }
    void SetOnTabNavigateOut(TabNavigationCallback callback) { on_tab_navigate_out_ = std::move(callback); }
    void SetOnNavigateUp(std::function<void()> callback) { on_navigate_up_ = std::move(callback); }
    void SetOnArmCrossPageTimer(ArmOneShotTimerCallback callback) { on_arm_cross_page_timer_ = std::move(callback); }
    void SetOnArmTouchHoldTimer(ArmOneShotTimerCallback callback) { on_arm_touch_hold_timer_ = std::move(callback); }
    void SetOnStartExternalDragOut(ExternalDragOutCallback callback) { on_start_external_drag_out_ = std::move(callback); }

    // Geometry queries in local DIP coordinates
    [[nodiscard]] RectF GetHeaderRectLocal() const noexcept;
    [[nodiscard]] RectF GetGridViewportRectLocal() const noexcept;
    [[nodiscard]] RectF GetPaginationStripRectLocal() const noexcept;
    [[nodiscard]] RectF GetItemCellRectLocal(size_t item_index) const noexcept;
    [[nodiscard]] PointI GetItemCellScreenCenter(size_t item_index) const noexcept;

    // Widget overrides
    [[nodiscard]] bool WantsDirectTouchPointer(PointF local_pos_dip) const noexcept override;
    void Arrange(const RectF& final_rect_dip) override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
    void OnPaint(const PaintContext& ctx) override;
    void OnPaintOverlay(const PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnChar(ui::CharEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    enum class CrossPageHoverKind : uint8_t {
        None = 0,
        PrevPageEdge,
        NextPageEdge,
        SpecificDot,
    };

    [[nodiscard]] std::optional<size_t> HitTestItemAtLocalPoint(PointF local_pos_dip, bool allow_clamped_for_drag = false) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestPaginationDotAtLocalPoint(PointF local_pos_dip) const noexcept;
    [[nodiscard]] ID2D1Bitmap1* ResolveOrRequestItemIcon(const PaintContext& ctx, const core::PinnedAppItem& item);

    [[nodiscard]] PointF ComputeSlotBasePosDip(size_t item_index) const noexcept;
    [[nodiscard]] RectF GetSlotBaseRectLocal(size_t item_index) const noexcept;
    [[nodiscard]] std::optional<size_t> ResolveDragTargetSlot(
        PointF local_pos_dip,
        bool use_dragged_card_center) const noexcept;
    void UpdateInlineEditBounds();
    void EvaluateCrossPageHoverZone(PointF local_pos_dip);
    void ResetCrossPageHoverZone() noexcept;
    void UpdateDragReorderState(PointF local_pos_dip, bool use_dragged_card_center);
    void RecomputeDragTargetOffsets();
    [[nodiscard]] bool HasPendingSlotOffsetMotion() const noexcept;
    bool AdvanceSlotOffsetsToNow();
    void EnsureSlotOffsetDriverRunning();
    void StopSlotOffsetDriver() noexcept;
    void ResetSlotOffsets(bool animate);
    [[nodiscard]] std::optional<size_t> HitTestInsertionSlotOnPage(PointF local_pos_dip) const noexcept;

    void PaintHeader(const PaintContext& ctx);
    void PaintEmptyState(const PaintContext& ctx, const RectF& grid_rect);
    void PaintGridCell(
        const PaintContext& ctx,
        size_t item_index,
        const RectF& cell_rect_dip,
        bool is_dragged_ghost);
    void PaintPaginationDots(const PaintContext& ctx);

    shell_view::PinnedItemsManager* pinned_mgr_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    core::TextureResourcePool* texture_pool_ = nullptr;
    core::EventBus* event_bus_ = nullptr;

    int32_t columns_ = kDefaultColumns;
    int32_t configured_rows_ = kDefaultRows;
    int32_t rows_ = kDefaultRows;
    std::vector<core::PinnedAppItem> items_;

    size_t current_page_ = 0;
    float page_scroll_offset_dip_ = 0.0f; // In units of grid viewport height * page
    ui::AnimationHandle page_anim_handle_ = ui::kInvalidAnimationHandle;

    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    std::optional<size_t> right_pressed_index_;
    std::optional<size_t> focused_index_;
    std::optional<size_t> hovered_dot_page_;

    // Drag-and-drop reorder & 350ms cross-page hover state
    bool drag_armed_ = false;
    bool is_dragging_item_ = false;
    size_t drag_source_index_ = 0;
    size_t drag_target_index_ = 0;
    PointF drag_press_pos_dip_{0.0f, 0.0f};
    PointF drag_current_pos_dip_{0.0f, 0.0f};
    PointF drag_grab_offset_dip_{0.0f, 0.0f};
    std::vector<PointF> slot_visual_offsets_dip_;
    std::vector<PointF> slot_target_offsets_dip_;
    std::vector<PointI> slot_last_painted_px_;
    ui::AnimationHandle slot_shift_anim_handle_ = ui::kInvalidAnimationHandle;
    std::chrono::steady_clock::time_point slot_anim_last_tick_{};
    bool slot_anim_clock_valid_ = false;

    CrossPageHoverKind cross_page_hover_kind_ = CrossPageHoverKind::None;
    size_t cross_page_hover_dot_target_ = 0;
    uint64_t cross_page_hover_start_ms_ = 0;

    // External OLE drag-and-drop state
    bool is_external_dragging_ = false;
    bool is_ole_reorder_dragging_ = false;
    std::optional<size_t> external_drop_slot_index_;

    // Touch gesture state
    bool active_pointer_is_touch_ = false;
    bool touch_swiped_page_ = false;
    bool touch_context_menu_fired_ = false;
    uint64_t touch_down_tick_ms_ = 0;

    // Paint & Focus tracking
    bool in_paint_pass_ = false;
    bool show_keyboard_focus_ring_ = false;
    bool recycle_bin_empty_ = true;
    std::unordered_set<uint64_t> requested_icon_keys_;

    // Non-destructive F2 inline rename child control
    std::shared_ptr<ui::InlineEditBox> inline_edit_;
    std::optional<size_t> renaming_index_;
    bool suppress_blur_commit_ = false;

    ActivateItemCallback on_activate_item_;
    ItemContextMenuCallback on_context_menu_;
    TabNavigationCallback on_tab_navigate_out_;
    std::function<void()> on_navigate_up_;
    ArmOneShotTimerCallback on_arm_cross_page_timer_;
    ArmOneShotTimerCallback on_arm_touch_hold_timer_;
    ExternalDragOutCallback on_start_external_drag_out_;
};

} // namespace liteshell::modules
