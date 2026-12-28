#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "ui/VirtualizedViewport.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/ScrollBarControl.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/InlineRenameController.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/PinnedItemsManager.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "modules/file_manager/NavigationSidebarView.h"

namespace liteshell::modules::file_manager {

struct ViewportSelectionSummary {
    size_t total_items = 0;
    size_t selected_count = 0;
    uint64_t selected_files_bytes = 0; // Strictly sums selected files only, 0 for folders
    std::wstring single_selected_path;
    bool single_selected_is_directory = false;
};

// ============================================================================
// 3.5.3 FileListViewport: 100K+ Virtualized Details (4-Column) & Icon Grid View,
// Sampled Top-32 Column Auto-Fit, Conflict-Free Marquee/Drag Zones & File Ops
// ============================================================================

enum class FileListDetailsColumnKind : uint8_t {
    Name = 0,
    CloudStatus,
    Location,
    Date,
    Type,
    Size,
};

class FileListViewport : public ui::Widget {
public:
    using NavigateFolderCallback = std::function<void(
        const std::wstring& folder_path,
        SidebarOpenDisposition disposition)>;
    using SelectionSummaryCallback = std::function<void(const ViewportSelectionSummary& summary)>;
    using SortChangedCallback = std::function<void(
        shell_view::ShellSortField sort_field,
        bool ascending)>;
    using ViewModeChangedCallback = std::function<void(FileExplorerViewMode new_mode)>;
    using RefreshRequestedCallback = std::function<void()>;
    using PreFileMutationCallback = std::function<void(std::span<const std::wstring> target_paths)>;
    using OutboundDragCompletedCallback = std::function<void(DWORD performed_effect)>;
    using CustomOleDragHandler = std::function<void(const std::vector<std::wstring>& drag_paths)>;

    inline static constexpr float kDetailsHeaderHeightDip = 32.0f;
    inline static constexpr float kDetailsRowHeightDip = 30.0f;
    inline static constexpr float kColumnDividerHitRadiusDip = 4.0f; // ±4 DIP
    inline static constexpr size_t kTopSampledAutoFitCandidates = 32; // Top-32 sampled auto-fit
    inline static constexpr UINT_PTR kSlowRenameTimerId = 0x4C534652u; // 'LSFR'

    FileListViewport();
    ~FileListViewport() override;

    void Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        FileManagerStateStore* state_store,
        shell_view::IconExtractionPipeline* icon_pipeline,
        shell_view::FileOperationEngine* file_op_engine,
        shell_view::NativeContextMenuHost* context_menu_host,
        shell_view::PinnedItemsManager* pinned_mgr,
        shell_view::DesktopNamespaceModel* desktop_model,
        core::BrushAndFontCache* brush_cache = nullptr);

    void Shutdown() noexcept;

    // ------------------------------------------------------------------------
    // Snapshot Binding, Anchor Restoration & /select Centered Highlighting
    // ------------------------------------------------------------------------

    void BindSnapshot(
        std::shared_ptr<const DirectorySnapshot> snapshot,
        bool preserve_or_restore_anchor = false,
        float target_scroll_y_dip = 0.0f,
        std::span<const std::wstring> select_paths = {},
        std::wstring_view focused_path = {},
        bool center_selected_item = false);

    [[nodiscard]] std::shared_ptr<const DirectorySnapshot> GetSnapshot() const noexcept {
        return snapshot_;
    }

    // Selects the specified paths and scrolls the viewport so the primary item is vertically centered.
    void SelectAndScrollToPaths(
        std::span<const std::wstring> target_paths,
        bool center_vertically = true);

    // Captures current scroll offset, selected paths, and focused path into out parameters.
    void CaptureViewportAnchor(
        float& out_scroll_y_dip,
        std::vector<std::wstring>& out_selected_paths,
        std::wstring& out_focused_path) const;

    // ------------------------------------------------------------------------
    // View Mode, Column Widths & Sampled Top-32 Column Auto-Fit
    // ------------------------------------------------------------------------

    void SetViewMode(FileExplorerViewMode mode, bool notify_callback = false);
    [[nodiscard]] FileExplorerViewMode GetViewMode() const noexcept { return view_mode_; }

    void SetColumnWidths(const FileManagerColumnsState& cols);
    [[nodiscard]] const FileManagerColumnsState& GetColumnWidths() const noexcept { return columns_; }

    // Measures only visible rows + Top-32 visual-weight candidates (<0.3ms on 100K items).
    void AutoFitColumnWidthSampled(size_t column_index);

    // ------------------------------------------------------------------------
    // Selection, File Operations & Inline Rename
    // ------------------------------------------------------------------------

    void SelectAll();
    void ClearSelection();
    void InvertSelection();
    [[nodiscard]] std::vector<std::wstring> GetSelectedPaths() const;
    [[nodiscard]] ViewportSelectionSummary ComputeSelectionSummary() const;
    [[nodiscard]] bool IsMarqueeActive() const noexcept {
        return viewport_ != nullptr && viewport_->GetMarqueeBox().IsActive();
    }
    [[nodiscard]] ui::VirtualizedViewport* GetInnerViewport() const noexcept {
        return viewport_.get();
    }
    void NotifyHostPointerSessionEnded() noexcept;

    bool BeginInlineRenameFocusedItem();
    [[nodiscard]] bool IsInlineRenaming() const noexcept { return rename_controller_.IsRenaming(); }
    void OnInlineRenameFinishedFromKeyboard();
    void CancelSlowRenameTimer() noexcept;
    void HandleSlowRenameTimer();

    void CreateNewFolderInCurrentDirectory();
    void CreateNewFileInCurrentDirectory(std::wstring default_file_name);
    void LaunchNewShortcutWizardInCurrentDirectory();
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildNewItemMenuItems();
    void CopySelectedToClipboard(bool is_cut);
    void PasteFromClipboardIntoCurrentDirectory();
    void CopySelectedPathsAsQuotedText();
    void CopyCurrentFolderPathAsQuotedText();
    void DeleteSelectedItems(bool permanent);
    void ShowPropertiesForSelectedOrFolder();

    // ------------------------------------------------------------------------
    // Inbound OLE Drag-and-Drop Hit-Testing & Edge Auto-Scroll
    // ------------------------------------------------------------------------

    [[nodiscard]] shell_view::DropTargetHitResult HitTestOleDropTarget(
        PointF window_pos_dip,
        std::span<const std::wstring> dragged_files);

    void StopOleDragEdgeAutoScroll() noexcept;

    // Callbacks
    void SetOnNavigateFolder(NavigateFolderCallback cb) { on_navigate_folder_ = std::move(cb); }
    void SetOnMountDiskImage(NavigateFolderCallback cb) { on_mount_disk_image_ = std::move(cb); }
    void SetOnSelectionSummaryChanged(SelectionSummaryCallback cb) { on_selection_summary_ = std::move(cb); }
    void SetOnSortChanged(SortChangedCallback cb) { on_sort_changed_ = std::move(cb); }
    void SetOnViewModeChanged(ViewModeChangedCallback cb) { on_view_mode_changed_ = std::move(cb); }
    void SetOnRefreshRequested(RefreshRequestedCallback cb) { on_refresh_requested_ = std::move(cb); }
    void SetOnBeforeFileMutation(PreFileMutationCallback cb) { on_before_file_mutation_ = std::move(cb); }
    void SetOnOutboundDragCompleted(OutboundDragCompletedCallback cb) {
        on_outbound_drag_completed_ = std::move(cb);
    }
    void SetChromeVisibilityHooks(
        std::function<bool()> is_cmd_bar_visible,
        std::function<bool()> is_nav_pane_visible,
        std::function<void(bool)> on_toggle_cmd_bar,
        std::function<void(bool)> on_toggle_nav_pane) {
        is_command_bar_visible_ = std::move(is_cmd_bar_visible);
        is_nav_pane_visible_ = std::move(is_nav_pane_visible);
        on_toggle_command_bar_ = std::move(on_toggle_cmd_bar);
        on_toggle_nav_pane_ = std::move(on_toggle_nav_pane);
    }
    void NotifyBeforeFileMutation(std::span<const std::wstring> target_paths) {
        if (on_before_file_mutation_) {
            on_before_file_mutation_(target_paths);
        }
    }
    void SetCustomOleDragHandler(CustomOleDragHandler cb);

    void OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement);
    void CancelPendingIconRequests() noexcept;

    // Widget overrides
    [[nodiscard]] ui::Widget* HitTest(PointF window_pos_dip) override;
    [[nodiscard]] ui::CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnPaintOverlay(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseDoubleClick(ui::MouseEvent& event) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnChar(ui::CharEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

    [[nodiscard]] bool IsFocusedItemSelected() const noexcept;

    [[nodiscard]] float GetDetailsContentRightEdgeDip() const noexcept;
    [[nodiscard]] bool IsPointInDetailsRightBlankZone(PointF local_pos_dip) const noexcept;
    void HandleBlankAreaContextMenu(const ui::MouseEvent& event);

private:
    class FileListInnerViewport;
    friend class FileListInnerViewport;

    [[nodiscard]] bool IsPointOnEntryLabel(
        size_t display_index,
        PointF viewport_local_pos_dip) const;
    [[nodiscard]] bool CanArmSlowRenameOnMouseDown(
        const ui::MouseEvent& event,
        uint64_t hit_hash,
        uint64_t now_tick_ms) const noexcept;
    void ApplyPostRenameSnapshotUpdate(
        const std::wstring& old_path,
        const std::wstring& new_full_path,
        const std::wstring& fallback_new_raw_name);
    void ApplyPostBatchRenameSnapshotUpdate(
        const std::vector<std::pair<std::wstring, std::wstring>>& renamed_pairs);

    [[nodiscard]] bool HasCloudStatusColumn() const noexcept {
        return snapshot_ != nullptr && snapshot_->is_cloud_sync_scope;
    }
    [[nodiscard]] bool HasLocationColumn() const noexcept {
        return snapshot_ != nullptr && snapshot_->is_search_result;
    }
    [[nodiscard]] size_t GetActiveColumnCount() const noexcept {
        return 4u + (HasCloudStatusColumn() ? 1u : 0u) + (HasLocationColumn() ? 1u : 0u);
    }
    [[nodiscard]] std::array<FileListDetailsColumnKind, 6> GetActiveColumns() const noexcept;
    [[nodiscard]] float GetTotalColumnsWidthDip() const noexcept;
    [[nodiscard]] std::array<float, 6> GetColumnWidthsArray() const noexcept;
    void SetColumnWidthByIndex(size_t col_index, float width_dip);
    [[nodiscard]] std::optional<size_t> HitTestHeaderDividerIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestHeaderColumnIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] std::wstring GetTooltipTextAtViewportPoint(PointF viewport_local_pos_dip) const;

    [[nodiscard]] float GetDetailsCheckboxSlotWidthDip() const noexcept;
    [[nodiscard]] float GetDetailsIconLeftOffsetDip() const noexcept;
    [[nodiscard]] float GetDetailsTextLeftOffsetDip() const noexcept;
    [[nodiscard]] RectF GetHeaderSelectAllCheckboxRectDip() const noexcept;
    [[nodiscard]] bool HitTestHeaderSelectAllCheckbox(PointF local_pos_dip) const noexcept;
    [[nodiscard]] RectF GetItemCheckboxVisualRectDip(const RectF& item_local_rect_dip) const noexcept;
    [[nodiscard]] RectF GetItemCheckboxHitRectDip(const RectF& item_local_rect_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestItemCheckboxAtViewportPoint(PointF viewport_local_pos_dip) const noexcept;
    void HandleItemCheckboxClick(size_t display_index, const ui::MouseEvent& event);
    void ToggleSelectAllFromHeader();
    void UpdateHoveredItemCheckbox(PointF viewport_local_pos_dip);
    void InvalidateDetailsHeaderRect();
    void InvalidateViewportItemPair(std::optional<size_t> old_index, std::optional<size_t> new_index);
    void InvalidateHeaderCheckboxIfStateChanged(
        size_t prev_selected_count,
        size_t new_selected_count,
        size_t total_visible);
    void SetDropHighlightedIndex(std::optional<size_t> next_highlight);

    void SyncViewportModeAndMetrics();
    void SyncHorizontalScrollBar();
    void LayoutViewportAndScrollBars();
    void CommitInlineRenameIfActive();

    void PaintDetailsHeaderBar(const ui::PaintContext& ctx);
    void PaintListOrGridItem(
        const ui::PaintContext& ctx,
        size_t display_index,
        const RectF& item_local_rect_dip,
        ui::WidgetStateFlags item_state);

    [[nodiscard]] bool ShouldStartOleDragOnItem(
        size_t display_index,
        PointF local_item_pos_dip) const;

    void HandleItemClick(size_t display_index, const ui::MouseEvent& event);
    void HandleItemDoubleClick(size_t display_index, const ui::MouseEvent& event);
    void HandleItemContextMenu(
        std::optional<size_t> display_index,
        const ui::MouseEvent& event,
        const ui::PopupMenuPlacement* custom_placement = nullptr);
    [[nodiscard]] shell_view::ContextMenuCallbacks BuildViewportContextMenuCallbacks();
    void HandleMarqueeSelection(const RectF& document_rect_dip, ui::MarqueeCombineMode mode);
    void StartOutboundOleDrag(size_t anchor_display_index);

    void ActivateEntryAtIndex(size_t display_index, SidebarOpenDisposition disposition);
    void RequestRestrictedFolderAccessAsync();
    [[nodiscard]] RectF ComputeInlineRenameEditBoundsLocal(size_t display_index) const noexcept;
    void NotifySelectionChanged();
    void InvalidateSelectionSummaryCache() noexcept {
        selection_summary_cache_valid_ = false;
        shift_range_active_ = false;
    }
    void RequestCoalescedIconRepaint();
    [[nodiscard]] bool IsStorageTilesView() const noexcept {
        return snapshot_ != nullptr && snapshot_->is_portable_device_root;
    }
    [[nodiscard]] bool IsEffectiveDetailsView() const noexcept {
        return !IsStorageTilesView() && view_mode_ == FileExplorerViewMode::Details;
    }
    [[nodiscard]] ui::GridParams GetActiveGridParams() const noexcept;
    void PaintStorageTileItem(
        const ui::PaintContext& ctx,
        const DirectoryEntry& entry,
        ID2D1Bitmap1* icon_bmp,
        const RectF& item_local_rect_dip,
        ui::WidgetStateFlags item_state);
    [[nodiscard]] uint32_t ResolveCurrentDpi() const noexcept;
    [[nodiscard]] shell_view::IconExtractionRequest BuildIconExtractionRequest(
        const DirectoryEntry& entry,
        uint32_t dpi) const;
    void PrefetchIconsForScrollTarget(float target_offset_y_dip, float direction_sign);

    std::shared_ptr<std::atomic<bool>> alive_token_;
    core::ConfigCenter* config_center_ = nullptr;
    core::EventBus* event_bus_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    core::BrushAndFontCache* brush_cache_ = nullptr;
    FileManagerStateStore* state_store_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    shell_view::FileOperationEngine* file_op_engine_ = nullptr;
    shell_view::NativeContextMenuHost* context_menu_host_ = nullptr;
    shell_view::PinnedItemsManager* pinned_mgr_ = nullptr;
    shell_view::DesktopNamespaceModel* desktop_model_ = nullptr;

    std::shared_ptr<ui::VirtualizedViewport> viewport_;
    std::shared_ptr<ui::ScrollBarControl> h_scrollbar_;
    std::shared_ptr<ui::ButtonControl> btn_request_admin_;
    shell_view::InlineRenameController rename_controller_;

    std::shared_ptr<const DirectorySnapshot> snapshot_;
    FileExplorerViewMode view_mode_ = FileExplorerViewMode::Details;
    FileManagerColumnsState columns_{};
    float horizontal_scroll_dip_ = 0.0f;
    ui::SmoothScrollController h_smooth_scroll_;

    // Selection state keyed by deterministic id_hash (survives incremental refresh & re-sorting!)
    std::unordered_set<uint64_t> selected_id_hashes_;
    std::unordered_set<uint64_t> marquee_base_selected_hashes_;
    std::vector<size_t> last_marquee_hit_indices_;
    bool marquee_base_captured_ = false;
    bool selection_summary_cache_valid_ = false;
    uint64_t cached_selected_files_bytes_ = 0;
    bool shift_range_active_ = false;
    size_t shift_range_anchor_ = 0;
    size_t shift_range_lo_ = 0;
    size_t shift_range_hi_ = 0;
    bool icon_repaint_queued_ = false;
    bool deferred_icon_fetch_during_scroll_ = false;

    // Scoped icon extraction cancellation token (bumped on directory/view-mode/large-scroll jump)
    std::shared_ptr<std::atomic<uint64_t>> icon_cancel_gen_ = std::make_shared<std::atomic<uint64_t>>(1);
    float last_icon_window_scroll_y_dip_ = 0.0f;
    float last_prefetch_target_y_dip_ = -1.0f;
    bool suppress_scroll_prefetch_ = false;
    uint32_t last_paint_dpi_ = 96u;

    // Per-viewport hot icon key cache (eliminates per-cell wstring alloc & path analysis at 180Hz)
    struct CachedIconKeySlot {
        uint64_t primary_key = 0;
        uint64_t fallback_type_key = 0;
        bool pure_shared_type = false;
    };
    uint64_t icon_key_cache_snap_gen_ = 0;
    FileExplorerViewMode icon_key_cache_view_mode_ = FileExplorerViewMode::Details;
    bool icon_key_cache_storage_tiles_ = false;
    uint32_t icon_key_cache_dpi_ = 0;
    std::unordered_map<uint64_t, CachedIconKeySlot> icon_key_cache_;
    IDWriteTextFormat* frame_grid_label_format_ = nullptr;

    // Cached OLE drag source hashes for O(1) self-drop checking on DragOver
    bool ole_drag_hashes_valid_ = false;
    size_t ole_drag_cached_count_ = 0;
    std::wstring ole_drag_cached_first_path_;
    std::unordered_set<uint64_t> ole_drag_source_hashes_;
    struct CachedShortcutDropTarget {
        shell_view::DropEntityKind kind = shell_view::DropEntityKind::None;
        std::wstring resolved_target;
    };

    std::optional<size_t> focused_display_index_;
    std::optional<size_t> selection_anchor_index_;
    std::optional<size_t> drop_highlighted_index_;
    std::wstring type_ahead_buf_;
    uint64_t type_ahead_last_tick_ms_ = 0;
    std::unordered_map<uint64_t, CachedShortcutDropTarget> shortcut_drop_cache_;
    std::wstring pending_auto_rename_created_path_;
    std::vector<std::wstring> pending_batch_rename_paths_;
    bool suppress_next_tab_rename_advance_ = false;

    // Desktop-consistent slow-click inline rename state (armed only on an already single-selected item)
    std::optional<LONG> last_focus_gain_msg_time_;
    std::optional<LONG> last_rename_end_msg_time_;
    uint64_t last_selected_click_hash_ = 0;
    uint64_t last_selected_click_down_tick_ms_ = 0;
    uint64_t last_mouse_down_tick_ms_ = 0;
    uint64_t pending_slow_rename_hash_ = 0;
    uint64_t pending_slow_rename_down_tick_ms_ = 0;
    uint64_t armed_slow_rename_hash_ = 0;
    float armed_slow_rename_scroll_y_dip_ = 0.0f;
    float armed_slow_rename_scroll_x_dip_ = 0.0f;
    bool slow_rename_timer_running_ = false;

    // Column header interaction state
    float col_status_width_dip_ = 58.0f;
    std::optional<size_t> hovered_header_col_;
    std::optional<size_t> hovered_divider_col_;
    std::optional<size_t> dragging_divider_col_;
    float divider_drag_start_x_dip_ = 0.0f;
    float divider_drag_start_width_dip_ = 0.0f;
    float ctrl_wheel_accum_ = 0.0f;

    // Item checkbox & tablet-posture state
    bool show_item_checkboxes_ = false;
    bool is_tablet_posture_ = false;
    bool hovered_header_checkbox_ = false;
    std::optional<size_t> hovered_checkbox_index_;
    core::EventBus::ScopedSubscription item_checkboxes_sub_;
    core::EventBus::ScopedSubscription tablet_posture_sub_;

    NavigateFolderCallback on_navigate_folder_;
    NavigateFolderCallback on_mount_disk_image_;
    SelectionSummaryCallback on_selection_summary_;
    SortChangedCallback on_sort_changed_;
    ViewModeChangedCallback on_view_mode_changed_;
    RefreshRequestedCallback on_refresh_requested_;
    PreFileMutationCallback on_before_file_mutation_;
    OutboundDragCompletedCallback on_outbound_drag_completed_;
    std::function<bool()> is_command_bar_visible_;
    std::function<bool()> is_nav_pane_visible_;
    std::function<void(bool)> on_toggle_command_bar_;
    std::function<void(bool)> on_toggle_nav_pane_;
};

} // namespace liteshell::modules::file_manager
