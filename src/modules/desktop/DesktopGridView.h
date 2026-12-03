#pragma once

#include "os/pch.h"
#include "core/bus/IShellModule.h"
#include "core/text/PinyinMatcher.h"
#include "ui/Widget.h"
#include "ui/controls/MarqueeSelectionBox.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/InlineRenameController.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/OleDragDropEngine.h"
#include "DesktopStateStore.h"
#include "WallpaperRenderer.h"

namespace liteshell::modules::desktop {

struct DesktopCellVisualItem {
    shell_view::ShellNamespaceItem item;
    ResolvedDesktopItemPlacement placement;
    RectF cell_bounds_dip{};
    RectF drawn_bounds_dip{};
};

// ============================================================================
// 3.1.3 & 3.1.4 DesktopGridView: Per-Monitor Desktop Icon Grid Widget
// Supports Win11 Column-Major Grid, Ctrl+Wheel Zoom, Dual-Pass Shadowed Text,
// Hover Multi-Line Expansion, Pinyin Type-Ahead, F2 Inline Rename & OLE Drop
// ============================================================================

class DesktopGridView : public ui::Widget {
public:
    inline static constexpr UINT_PTR kSlowRenameTimerId = 0x4C534452u;     // 'LSDR'
    inline static constexpr UINT_PTR kDragPageFlipTimerId = 0x4C535046u;   // 'LSPF'

    using ViewMutationCallback = std::function<void()>;
    using ZoomTierStepCallback = std::function<void(int32_t wheel_step)>;
    using SortReassignCallback = std::function<void(shell_view::ShellSortField field, bool ascending)>;
    using ExclusiveActivateCallback = std::function<void(HMONITOR)>;

    DesktopGridView(
        const ShellHostContext& host_ctx,
        DesktopStateStore* state_store,
        WallpaperRenderer* wallpaper_renderer,
        shell_view::OleDragDropEngine* drag_drop_engine,
        HMONITOR monitor,
        std::wstring monitor_id);

    ~DesktopGridView() override;

    void AttachHostWindow(HWND hwnd);
    void HandleSlowRenameTimer();
    void HandleDragPageFlipTimer();
    void SetMonitorNeighborEdges(bool has_left_neighbor, bool has_right_neighbor) noexcept {
        has_neighbor_left_ = has_left_neighbor;
        has_neighbor_right_ = has_right_neighbor;
    }

    // ------------------------------------------------------------------------
    // Monitor Geometry & Grid Metrics
    // ------------------------------------------------------------------------

    void UpdateMonitorGeometry(
        HMONITOR monitor,
        ResolvedMonitorHardwareId hw_id,
        std::wstring gdi_device_name,
        const RectI& monitor_screen_rect_px,
        const RectI& work_area_screen_rect_px,
        uint32_t dpi,
        bool is_primary,
        bool is_portrait);

    void SyncViewMetricsForCapacity(
        const DesktopViewState& view_state,
        size_t expected_item_count = 0);

    [[nodiscard]] HMONITOR GetMonitor() const noexcept { return monitor_; }
    [[nodiscard]] const std::wstring& GetMonitorId() const noexcept { return monitor_id_; }
    [[nodiscard]] bool IsPrimaryMonitor() const noexcept { return is_primary_; }
    [[nodiscard]] bool IsPortraitMonitor() const noexcept { return is_portrait_; }
    [[nodiscard]] uint32_t GetDpi() const noexcept { return dpi_; }

    [[nodiscard]] MonitorGridCapacity GetGridCapacity() const noexcept;
    [[nodiscard]] const ui::GridMetrics& GetGridMetrics() const noexcept { return grid_metrics_; }
    [[nodiscard]] size_t GetPageCount() const noexcept { return page_count_; }
    [[nodiscard]] size_t GetCurrentPage() const noexcept { return current_page_; }
    void SetCurrentPage(size_t page_index);
    [[nodiscard]] static ui::GridParams MakeGridParamsForTier(shell_view::IconSizeTier tier) noexcept;
    [[nodiscard]] static ColorRgba ResolveDesktopIconLabelColor(
        bool system_uses_light_theme,
        float opacity = 1.0f) noexcept;

    // ------------------------------------------------------------------------
    // Data Binding, Selection & Inline Rename
    // ------------------------------------------------------------------------

    void SetMonitorItems(
        std::vector<DesktopCellVisualItem> items,
        const DesktopViewState& view_state);

    void SetShowItemCheckboxes(bool show);
    void SetTabletPosture(bool is_tablet);

    void RefreshCellGeometry();

    void ClearSelection();
    void SelectAll();
    void SelectItemByPath(std::wstring_view full_path, bool start_rename = false);
    [[nodiscard]] std::vector<std::wstring> GetSelectedPaths() const;
    [[nodiscard]] std::vector<const DesktopCellVisualItem*> GetSelectedVisualItems() const;
    [[nodiscard]] const std::vector<DesktopCellVisualItem>& GetVisualItems() const noexcept { return items_; }
    [[nodiscard]] bool IsMarqueeActive() const noexcept { return marquee_box_.IsActive(); }
    [[nodiscard]] RectF GetMarqueeRectDip() const noexcept { return marquee_box_.GetDocumentRect(); }
    [[nodiscard]] bool IsInternalDragActive() const noexcept { return in_internal_drag_; }
    [[nodiscard]] size_t GetActiveDragItemCount() const noexcept { return drag_file_count_; }
    [[nodiscard]] const std::vector<PointI>& GetDragSnapCells() const noexcept { return drag_snap_cells_; }

    // Returns true if any desktop icon, marquee selection box, drag ghost/snap preview, or inline rename
    // bounding box intersects clip_rect_dip (in local DIP coordinates).
    // Used by DesktopHostWindow to take the 0-D2D ::BitBlt fast path for pure wallpaper dirty rects.
    [[nodiscard]] bool HasForegroundContentInRect(const RectF& clip_rect_dip) const noexcept;

    // Diagnostics for partial dirty-rect culling & pinned icon texture lifecycle tests.
    [[nodiscard]] size_t GetLastPaintDrawnItemCount() const noexcept { return last_paint_drawn_item_count_; }
    [[nodiscard]] const std::unordered_set<uint64_t>& GetActivePinnedIconKeys() const noexcept {
        return active_pinned_icon_keys_;
    }

    bool BeginInlineRenameForPath(std::wstring_view target_path);
    bool BeginInlineRenameForSelected();
    void CancelInlineRenameIfActive();
    void ClearTransientInteractionStates();
    void RefreshDesktopAndIconsAsync();

    void SetOnViewMutation(ViewMutationCallback cb) { on_view_mutation_ = std::move(cb); }
    void SetOnZoomTierStep(ZoomTierStepCallback cb) { on_zoom_tier_step_ = std::move(cb); }
    void SetOnSortReassign(SortReassignCallback cb) { on_sort_reassign_ = std::move(cb); }
    void SetOnExclusiveActivate(ExclusiveActivateCallback cb) { on_exclusive_activate_ = std::move(cb); }

    // ------------------------------------------------------------------------
    // OLE Drag-and-Drop Callbacks Builder
    // ------------------------------------------------------------------------

    [[nodiscard]] shell_view::WindowDropTargetCallbacks BuildDropTargetCallbacks();

    // ------------------------------------------------------------------------
    // Widget Overrides
    // ------------------------------------------------------------------------

    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseDoubleClick(ui::MouseEvent& event) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnChar(ui::CharEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

    // Handles WM_CONTEXTMENU (including touch long-press & Shift+F10 / VK_APPS).
    bool HandleContextMenuMessage(PointI screen_pt, bool from_keyboard);

private:
    struct DragInsertTarget {
        int64_t insert_slot = -1;
        PointI visual_cell{0, 0};
        bool after_cell = false;
        bool operator==(const DragInsertTarget& other) const noexcept = default;
    };

    struct DragHoverResolution {
        int32_t drop_into_item_idx = -1;
        shell_view::DropEntityKind drop_into_kind = shell_view::DropEntityKind::None;
        std::wstring drop_into_target_path;
        std::wstring drop_into_display_name;
        bool blocked_virtual_target = false;
        std::optional<DragInsertTarget> insert_target;
    };

    enum class PaginationHitKind : uint8_t {
        None = 0,
        CapsuleBackground,
        PrevArrow,
        NextArrow,
        Dot,
    };

    struct PaginationHitResult {
        PaginationHitKind kind = PaginationHitKind::None;
        size_t page_index = 0;
        bool operator==(const PaginationHitResult&) const noexcept = default;
    };

    struct PaginationBarLayout {
        RectF capsule_rect_dip{};
        RectF prev_button_rect_dip{};
        RectF next_button_rect_dip{};
        RectF dots_strip_rect_dip{};
        size_t start_page = 0;
        size_t visible_dot_count = 0;
        float dots_start_x = 0.0f;
        float dot_spacing_dip = 14.0f;
        bool has_more_before = false;
        bool has_more_after = false;
    };

    [[nodiscard]] size_t GetItemPage(PointI grid_pos) const noexcept;
    [[nodiscard]] bool IsItemOnCurrentPage(const DesktopCellVisualItem& vis) const noexcept;
    [[nodiscard]] PointI HitTestGridCellCoordOnPage(
        PointF local_pt_dip,
        bool clamp_to_grid,
        size_t page) const noexcept;
    void RebuildPageAndHashIndices() noexcept;
    void UpdatePageCountAndClampCurrentPage() noexcept;
    void CleanupTransientStateOnPageChange(bool commit_rename) noexcept;
    void EnsureGridPosPageVisible(PointI grid_pos);
    void EnsureItemHashPageVisible(uint64_t item_hash);
    [[nodiscard]] int32_t FindFirstItemIndexOnPage(size_t page) const noexcept;
    [[nodiscard]] const std::vector<size_t>& GetPageItemIndices(size_t page) const noexcept;
    [[nodiscard]] size_t GetEffectiveDragPageCount() const noexcept;
    [[nodiscard]] PaginationBarLayout ComputePaginationBarLayout() const noexcept;
    [[nodiscard]] PaginationHitResult HitTestPaginationBar(PointF local_pt_dip) const noexcept;
    void PaintPaginationBar(const ui::PaintContext& ctx) const;
    void UpdateDragCrossPageHover(PointF local_pt_dip);
    void ResetDragCrossPageHover() noexcept;
    void PrewarmAdjacentPageIconTextures();
    bool HandlePaginationBarClick(PointF local_pt_dip);

    [[nodiscard]] int32_t HitTestItemAtLocalPoint(PointF local_pt_dip) const noexcept;
    [[nodiscard]] int32_t HitTestItemCellAtLocalPoint(PointF local_pt_dip) const noexcept;
    [[nodiscard]] DragHoverResolution ResolveDragInteraction(
        PointF local_pt_dip,
        std::span<const std::wstring> dragged_files,
        const std::unordered_set<uint64_t>* moving_hashes,
        bool all_desktop_items,
        bool any_virtual_dragged) const;
    [[nodiscard]] RectF ComputeDragInsertIndicatorRectDip(
        const DragInsertTarget& target) const noexcept;
    void ClearDragVisualState(bool invalidate_dirty_rects = false) noexcept;
    [[nodiscard]] RectF ComputeItemCellRectDip(
        PointI grid_pos,
        PointF free_offset_dip) const noexcept;
    [[nodiscard]] std::optional<PointI> LookupCurrentOrRememberedGridPos(
        const shell_view::ShellNamespaceItem& item) const;
    [[nodiscard]] std::vector<PointI> ComputeRelativeTargetCells(
        std::span<const shell_view::ShellNamespaceItem> moving_items,
        uint64_t anchor_hash,
        PointI anchor_target_cell) const;
    void RelocateDesktopItemsToAnchorCell(
        std::span<const shell_view::ShellNamespaceItem> moving_items,
        uint64_t anchor_hash,
        PointI anchor_target_cell,
        PointF drop_local_dip);
    void CancelSlowRenameTimer() noexcept;
    [[nodiscard]] bool IsPointOnItemLabel(
        const DesktopCellVisualItem& visual_item,
        PointF local_pt_dip) const;
    [[nodiscard]] bool CanArmSlowRenameOnMouseDown(
        const ui::MouseEvent& event,
        uint64_t hit_hash,
        uint64_t now_tick_ms) const noexcept;
    void ArmOrTriggerSlowRenameOnMouseUp(uint64_t target_hash, uint64_t down_tick_ms);

    void PaintSingleDesktopItem(
        const ui::PaintContext& ctx,
        DesktopCellVisualItem& visual_item,
        bool show_shortcut_arrow);
    void PaintDragGhostPreview(const ui::PaintContext& ctx);
    void PaintDragInsertIndicator(const ui::PaintContext& ctx) const;
    void PaintMarqueeOverlay(const ui::PaintContext& ctx) const;
    void RefreshShortcutDropTargetsAsync();

    void UpdateMarqueeSelection(const RectF& marquee_rect_dip, ui::MarqueeCombineMode mode);
    void StartOutboundDragDrop();

    [[nodiscard]] static RectF GetItemCheckboxVisualRectDip(const RectF& cell_bounds_dip) noexcept;
    [[nodiscard]] static RectF GetItemCheckboxHitRectDip(const RectF& cell_bounds_dip) noexcept;
    [[nodiscard]] int32_t HitTestItemCheckboxAtLocalPoint(PointF local_pt_dip) const noexcept;
    void HandleItemCheckboxClick(int32_t hit_idx, const ui::MouseEvent& event);

    void NavigateFocusByArrow(uint32_t virtual_key, bool extend_selection);
    void NavigateFocusHomeOrEnd(bool to_end, bool extend_selection);
    void PerformTypeAheadMatch(wchar_t ch);

    void OpenSelectedItems();
    void DeleteSelectedItems(bool permanent);
    void ShowPropertiesForSelected();
    void CopyOrCutSelectedToClipboard(bool is_cut);
    void PasteFromClipboardAt(std::optional<PointI> target_grid_cell = std::nullopt);
    void CreateNewFolderOnDesktop(std::optional<PointI> target_grid_cell = std::nullopt);

    void ShowContextMenuForSelectionOrBackground(PointI screen_pt, std::optional<PointI> clicked_cell);
    [[nodiscard]] shell_view::ContextMenuCallbacks BuildContextMenuCallbacks(
        std::optional<PointI> target_cell);

    [[nodiscard]] std::optional<shell_view::InlineRenameTarget> BuildRenameTarget(
        const DesktopCellVisualItem& visual_item) const;
    [[nodiscard]] std::optional<shell_view::InlineRenameTarget> ResolveAdjacentRenameTarget(
        const std::wstring& current_path,
        int32_t direction_delta);

    [[nodiscard]] PointF ScreenPxToLocalDip(PointI screen_pt) const noexcept;
    [[nodiscard]] PointI LocalDipToScreenPx(PointF local_pt_dip) const noexcept;

    [[nodiscard]] RectF ComputeEffectiveWorkAreaLocalDip() const noexcept;
    [[nodiscard]] RectF ClampFreeCellRectToWorkAreaDip(const RectF& rect_dip) const noexcept;
    [[nodiscard]] RectF ComputeVisualItemPaintEnvelopeDip(
        const DesktopCellVisualItem& visual_item,
        bool is_elevated) const noexcept;
    void InvalidateItemByHash(uint64_t item_hash) noexcept;
    void InvalidateItemsByHashes(std::span<const uint64_t> item_hashes) noexcept;
    [[nodiscard]] uint64_t ComputeItemPinnedIconKey(
        const shell_view::ShellNamespaceItem& item,
        shell_view::IconSizeTier tier,
        uint32_t dpi,
        bool show_shortcut_arrow) const noexcept;
    void ReconcilePinnedIconTextures();
    void ReleaseAllPinnedIconTextures() noexcept;

    ShellHostContext ctx_{};
    DesktopStateStore* state_store_{nullptr};
    WallpaperRenderer* wallpaper_renderer_{nullptr};
    shell_view::OleDragDropEngine* drag_drop_engine_{nullptr};

    HWND hwnd_{nullptr};
    HMONITOR monitor_{nullptr};
    std::wstring monitor_id_;
    std::wstring hardware_instance_id_;
    std::wstring gdi_device_name_;
    RectI monitor_screen_rect_px_{};
    RectI work_area_screen_rect_px_{};
    RectF work_area_local_dip_{};
    uint32_t dpi_{kDefaultSystemDpi};
    bool is_primary_{false};
    bool is_portrait_{false};

    DesktopViewState view_state_{};
    ui::GridParams grid_params_{};
    ui::GridMetrics grid_metrics_{};
    std::vector<DesktopCellVisualItem> items_;
    std::vector<std::vector<size_t>> page_item_indices_;
    std::unordered_map<uint64_t, size_t> item_index_by_hash_;

    // Horizontal multi-page overflow pagination state (active only when page_count_ > 1)
    size_t current_page_{0};
    size_t page_count_{1};
    bool pagination_bar_reserved_{false};
    bool has_neighbor_left_{false};
    bool has_neighbor_right_{false};
    bool drag_virtual_page_active_{false};
    PaginationHitResult hovered_pagination_hit_{};
    float page_wheel_accum_{0.0f};
    uint64_t last_page_wheel_tick_ms_{0};
    std::optional<size_t> drag_hover_target_page_;
    uint64_t drag_hover_page_start_ms_{0};
    bool drag_page_flip_timer_running_{false};
    std::shared_ptr<std::atomic<uint64_t>> page_icon_cancel_gen_{
        std::make_shared<std::atomic<uint64_t>>(1)};
    size_t last_reconciled_page_{static_cast<size_t>(-1)};
    shell_view::IconSizeTier last_reconciled_tier_{shell_view::IconSizeTier::Medium};
    uint32_t last_reconciled_dpi_{0};

    // Selection & Focus state
    std::unordered_set<uint64_t> selected_hashes_;
    std::unordered_set<uint64_t> marquee_base_selection_;
    uint64_t focused_hash_{0};
    uint64_t selection_anchor_hash_{0};
    uint64_t hovered_hash_{0};
    bool show_item_checkboxes_{false};
    bool is_tablet_posture_{false};
    uint64_t hovered_checkbox_hash_{0};

    // Mouse / Drag / Marquee tracking
    ui::MarqueeSelectionBox marquee_box_;
    bool left_click_on_already_selected_{false};
    uint64_t pending_single_select_hash_{0};
    uint64_t pending_ctrl_deselect_hash_{0};
    uint64_t drag_anchor_hash_{0};
    bool drag_armed_{false};
    bool in_internal_drag_{false};
    bool drag_has_virtual_selected_{false};
    PointF drag_start_local_dip_{0.0f, 0.0f};
    PointF drag_item_grab_offset_dip_{0.0f, 0.0f};
    bool right_button_down_{false};
    PointF right_down_local_dip_{0.0f, 0.0f};

    // Slow double-click (click-pause-click) inline rename tracking
    std::optional<LONG> last_focus_gain_msg_time_;
    std::optional<LONG> last_rename_end_msg_time_;
    uint64_t last_selected_click_hash_{0};
    uint64_t last_selected_click_tick_ms_{0};
    uint64_t pending_slow_rename_hash_{0};
    uint64_t pending_slow_rename_down_tick_ms_{0};
    uint64_t armed_slow_rename_hash_{0};
    bool slow_rename_timer_running_{false};

    struct CachedShortcutDropInfo {
        uint64_t last_write_time_100ns = 0;
        shell_view::DropEntityKind drop_kind = shell_view::DropEntityKind::FolderOrBlankBackground;
        std::wstring resolved_target;
    };

    // Inbound / Internal Drag-and-Drop visual feedback state
    uint64_t drop_highlight_hash_{0};
    std::optional<DragInsertTarget> drag_insert_target_;
    std::optional<PointI> drag_snap_cell_;
    std::vector<PointI> drag_snap_cells_;
    PointF drag_cursor_local_dip_{0.0f, 0.0f};
    size_t drag_file_count_{0};
    uint64_t drag_lead_item_hash_{0};
    std::wstring drag_lead_label_;

    // Cached OLE drag classification computed once per drag session (O(1) on DragOver)
    bool ole_drag_cache_valid_{false};
    bool ole_drag_all_desktop_{false};
    bool ole_drag_any_virtual_{false};
    size_t ole_drag_cached_count_{0};
    std::wstring ole_drag_cached_first_path_;

    std::unordered_map<uint64_t, CachedShortcutDropInfo> shortcut_drop_cache_;
    std::unordered_set<uint64_t> active_pinned_icon_keys_;
    std::unordered_set<uint64_t> active_pinned_type_keys_;
    size_t last_paint_drawn_item_count_{0};
    bool in_paint_pass_{false};

    // Inline rename controller & pending new-item rename
    std::unique_ptr<shell_view::InlineRenameController> rename_controller_;
    std::wstring pending_rename_created_path_;

    // Type-ahead (Pinyin + ASCII prefix) buffer
    std::wstring type_ahead_buffer_;
    uint64_t last_type_ahead_tick_ms_{0};

    ViewMutationCallback on_view_mutation_;
    ZoomTierStepCallback on_zoom_tier_step_;
    SortReassignCallback on_sort_reassign_;
    ExclusiveActivateCallback on_exclusive_activate_;
};

} // namespace liteshell::modules::desktop
