#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "ui/SmoothScrollController.h"
#include "ui/VirtualizedViewport.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/ScrollBarControl.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "modules/file_manager/FileListViewport.h"
#include "modules/file_manager/FileManagerStateStore.h"

namespace liteshell::modules::file_manager {

enum class RecycleBinSortColumn : uint8_t {
    Name = 0,
    OriginalLocation = 1,
    DateDeleted = 2,
    Size = 3,
    ItemType = 4,
};

struct RecycleBinItemEntry {
    uint64_t id_hash = 0;
    std::wstring meta_i_path;        // Full path to $Recycle.Bin\<SID>\$Ixxxxxx.ext
    std::wstring data_r_path;        // Full path to $Recycle.Bin\<SID>\$Rxxxxxx.ext
    std::wstring original_full_path; // Reconstructed original full path (e.g. "D:\Docs\Report.docx")
    std::wstring original_location;  // Parent directory (e.g. "D:\Docs")
    std::wstring display_name;       // Original filename (e.g. "Report.docx")
    std::wstring extension;          // Lowercase extension with dot
    std::wstring type_name;          // Cached SHGFI_TYPENAME description
    std::wstring formatted_date_deleted;
    std::wstring formatted_size;     // Empty for directories

    uint64_t original_size_bytes = 0;
    uint64_t deleted_time_100ns = 0; // FILETIME packed as uint64_t
    uint16_t highlight_start = 0;
    uint16_t highlight_length = 0;
    uint16_t highlight_start_2 = 0;
    uint16_t highlight_length_2 = 0;
    uint16_t highlight_start_3 = 0;
    uint16_t highlight_length_3 = 0;
    bool is_directory = false;
    bool is_shell_fallback_item = false; // True if populated via IShellFolder2::GetDetailsEx fallback
};

// ============================================================================
// 3.5.2 RecycleBinView: $Recycle.Bin\<SID>\$I* Streaming Binary Header Parser,
// 5-Column Virtualized List, Anti-Execution Double-Click Guard, Restore & Empty
// ============================================================================

class RecycleBinView : public ui::Widget {
public:
    using SelectionSummaryCallback = std::function<void(const ViewportSelectionSummary& summary)>;
    using SortChangedCallback = std::function<void(RecycleBinSortColumn column, bool ascending)>;

    inline static constexpr float kActionToolbarHeightDip = 40.0f;
    inline static constexpr float kHeaderBarHeightDip = 32.0f;
    inline static constexpr float kRowHeightDip = 30.0f;
    inline static constexpr float kColumnDividerHitRadiusDip = 4.0f;

    RecycleBinView();
    ~RecycleBinView() override;

    void Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        FileManagerStateStore* state_store,
        shell_view::IconExtractionPipeline* icon_pipeline,
        shell_view::FileOperationEngine* file_op_engine,
        shell_view::DesktopNamespaceModel* desktop_model);

    void Shutdown() noexcept;

    // ------------------------------------------------------------------------
    // $I* Binary Header Streaming Enumeration & Sorting
    // ------------------------------------------------------------------------

    void RefreshRecycleBinAsync();

    // Directly parses a $Recycle.Bin\<SID>\$I* binary metadata header file (Version 1 & Version 2).
    [[nodiscard]] static bool ParseRecycleBinDollarIFile(
        const std::filesystem::path& dollar_i_path,
        RecycleBinItemEntry& out_entry);

    // ------------------------------------------------------------------------
    // Restore, Permanent Delete & Empty Recycle Bin Operations
    // ------------------------------------------------------------------------

    void RestoreSelectedItemsAsync();
    void RestoreAllItemsAsync();
    void CutSelectedItemsToClipboard();
    void DeleteSelectedPermanentlyAsync();
    void EmptyRecycleBinAsync();

    void SelectAll();
    void ClearSelection();
    void InvertSelection();
    [[nodiscard]] bool HasAnyItems() const noexcept { return !all_items_.empty(); }
    [[nodiscard]] std::wstring GetDistinctOriginalDrives() const;
    [[nodiscard]] ViewportSelectionSummary ComputeSelectionSummary() const;

    void OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement);
    void OpenPropertiesForSelectionOrBin();

    void SetOnSelectionSummaryChanged(SelectionSummaryCallback cb) {
        on_selection_summary_ = std::move(cb);
    }
    void SetOnSortChanged(SortChangedCallback cb) {
        on_sort_changed_ = std::move(cb);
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

    void SetEmbeddedActionToolbarVisible(bool visible);
    [[nodiscard]] bool IsEmbeddedActionToolbarVisible() const noexcept { return embedded_toolbar_visible_; }
    [[nodiscard]] RecycleBinSortColumn GetSortColumn() const noexcept { return sort_column_; }
    [[nodiscard]] bool IsSortAscending() const noexcept { return sort_ascending_; }
    void SetSortOrder(RecycleBinSortColumn column, bool ascending);

    // Instant in-memory search/filter over loaded Recycle Bin entries.
    void SetSearchQuery(std::wstring query);
    [[nodiscard]] const std::wstring& GetSearchQuery() const noexcept { return search_query_; }
    [[nodiscard]] bool HasActiveSearchQuery() const noexcept;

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

private:
    class RecycleBinInnerViewport;
    friend class RecycleBinInnerViewport;

    [[nodiscard]] float GetEffectiveToolbarHeightDip() const noexcept {
        return embedded_toolbar_visible_ ? kActionToolbarHeightDip : 0.0f;
    }
    [[nodiscard]] std::array<float, 5> GetColumnWidthsArray() const noexcept;
    [[nodiscard]] float GetTotalColumnsWidthDip() const noexcept;
    void SetColumnWidthByIndex(size_t col_index, float width_dip);
    [[nodiscard]] std::optional<size_t> HitTestHeaderDividerIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestHeaderColumnIndex(PointF local_pos_dip) const noexcept;

    [[nodiscard]] float GetCheckboxSlotWidthDip() const noexcept;
    [[nodiscard]] RectF GetHeaderSelectAllCheckboxRectDip() const noexcept;
    [[nodiscard]] bool HitTestHeaderSelectAllCheckbox(PointF local_pos_dip) const noexcept;
    [[nodiscard]] RectF GetRowCheckboxVisualRectDip(const RectF& item_local_rect_dip) const noexcept;
    [[nodiscard]] RectF GetRowCheckboxHitRectDip(const RectF& item_local_rect_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestRowCheckboxAtViewportPoint(PointF viewport_local_pos_dip) const noexcept;
    void HandleRowCheckboxClick(size_t display_index, const ui::MouseEvent& event);
    void ToggleSelectAllFromHeader();
    void UpdateHoveredRowCheckbox(PointF viewport_local_pos_dip);

    void RebuildVisibleItems();
    void SortEntriesInPlace();
    void UpdateToolbarButtonsState();
    void SyncHorizontalScrollBar();
    void LayoutViewportAndScrollBars();

    void PaintActionToolbar(const ui::PaintContext& ctx);
    void PaintColumnHeaderBar(const ui::PaintContext& ctx);
    void PaintRowItem(
        const ui::PaintContext& ctx,
        size_t display_index,
        const RectF& item_local_rect_dip,
        ui::WidgetStateFlags item_state);

    void HandleItemClick(size_t display_index, const ui::MouseEvent& event);
    void HandleItemDoubleClick(size_t display_index);
    void HandleItemContextMenu(
        std::optional<size_t> display_index,
        PointI screen_pt,
        const ui::PopupMenuPlacement* custom_placement = nullptr);
    void HandleMarqueeSelection(const RectF& document_rect_dip, ui::MarqueeCombineMode mode);
    void ExecuteBatchRestoreAsync(std::vector<RecycleBinItemEntry> items_to_restore);
    void OpenRecycleItemPropertiesSafeAsync(const RecycleBinItemEntry& entry);
    void ShowSafeRecycleItemPropertiesDialog(const RecycleBinItemEntry& entry);
    void NotifySelectionSummary();

    std::shared_ptr<std::atomic<bool>> alive_token_;
    core::ConfigCenter* config_center_ = nullptr;
    core::EventBus* event_bus_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    FileManagerStateStore* state_store_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    shell_view::FileOperationEngine* file_op_engine_ = nullptr;
    shell_view::DesktopNamespaceModel* desktop_model_ = nullptr;

    core::EventBus::ScopedSubscription recycle_state_sub_;
    core::EventBus::ScopedSubscription item_checkboxes_sub_;
    core::EventBus::ScopedSubscription tablet_posture_sub_;

    std::shared_ptr<ui::ButtonControl> btn_empty_recycle_bin_;
    std::shared_ptr<ui::ButtonControl> btn_restore_selected_;
    std::shared_ptr<ui::VirtualizedViewport> viewport_;
    std::shared_ptr<ui::ScrollBarControl> h_scrollbar_;

    std::shared_ptr<std::atomic<uint64_t>> scan_generation_token_;
    std::vector<RecycleBinItemEntry> all_items_;
    std::vector<RecycleBinItemEntry> items_;
    std::wstring search_query_;
    RecycleBinSortColumn sort_column_ = RecycleBinSortColumn::DateDeleted;
    bool sort_ascending_ = false; // Most recently deleted first by default

    FileManagerColumnsState columns_{};
    float horizontal_scroll_dip_ = 0.0f;
    ui::SmoothScrollController h_smooth_scroll_;

    std::unordered_set<uint64_t> selected_hashes_;
    std::unordered_set<uint64_t> marquee_base_hashes_;
    bool marquee_base_captured_ = false;
    std::optional<size_t> focused_index_;
    std::optional<size_t> anchor_index_;
    std::wstring type_ahead_buf_;
    uint64_t type_ahead_last_tick_ms_ = 0;

    std::optional<size_t> hovered_header_col_;
    std::optional<size_t> dragging_divider_col_;
    float divider_drag_start_x_dip_ = 0.0f;
    float divider_drag_start_width_dip_ = 0.0f;

    bool show_item_checkboxes_ = false;
    bool is_tablet_posture_ = false;
    bool hovered_header_checkbox_ = false;
    std::optional<size_t> hovered_checkbox_index_;

    bool embedded_toolbar_visible_ = true;
    SelectionSummaryCallback on_selection_summary_;
    SortChangedCallback on_sort_changed_;
    std::function<bool()> is_command_bar_visible_;
    std::function<bool()> is_nav_pane_visible_;
    std::function<void(bool)> on_toggle_command_bar_;
    std::function<void(bool)> on_toggle_nav_pane_;
};

} // namespace liteshell::modules::file_manager
