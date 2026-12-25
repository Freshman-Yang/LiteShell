#pragma once

#include "os/pch.h"
#include "ui/Widget.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/OleDragDropEngine.h"
#include "modules/file_manager/DirectoryEnumerator.h"

namespace liteshell::modules::file_manager {

// ============================================================================
// 3.5.1 NavigationHistoryEntry & ExplorerTabState
// Preserves (Path, ScrollOffsetY, SelectedItems, FocusedItem) across Back/Forward
// and supports zero-I/O tab transfer to a new window.
// ============================================================================

struct NavigationHistoryEntry {
    std::wstring path;
    float scroll_offset_y_dip = 0.0f;
    std::vector<std::wstring> selected_item_paths;
    std::wstring focused_item_path;
};

struct ExplorerTabState {
    uint64_t tab_id = 0;
    std::wstring current_path;
    std::wstring title;
    FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;

    float scroll_offset_y_dip = 0.0f;
    std::vector<std::wstring> selected_item_paths;
    std::wstring focused_item_path;
    std::wstring search_query;

    std::vector<NavigationHistoryEntry> back_stack;
    std::vector<NavigationHistoryEntry> forward_stack;

    // Cached directory snapshot for zero-I/O tab switching and "Move Tab to New Window"
    std::shared_ptr<const DirectorySnapshot> cached_snapshot;
};

struct TabDragPreviewInfo {
    FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;
    std::wstring title;
    PointI cursor_screen_px{};
    float anchor_ratio_x = 0.5f;
    float anchor_ratio_y = 0.5f;
};

struct ExternalTabMergePreview {
    size_t insert_index = 0;
    FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;
    std::wstring title;
};

// ============================================================================
// 3.5.1 TabBarController: Multi-Tab Bar, Horizontal Drag Reorder, Context Menu
// & Win11 Native Snap Layouts (WM_NCHITTEST HTMAXBUTTON / HTCAPTION)
// ============================================================================

class TabBarController : public ui::Widget {
public:
    using ActiveTabChangedCallback = std::function<void(
        const ExplorerTabState& active_tab,
        bool restore_viewport_anchor)>;
    using CaptureViewportStateCallback = std::function<void(ExplorerTabState& inout_tab_state)>;
    using MoveTabToNewWindowCallback = std::function<void(ExplorerTabState detached_tab)>;
    using DetachedTabDragUpdateCallback = std::function<void(const TabDragPreviewInfo& info)>;
    using DetachedTabDragEndCallback = std::function<void(
        size_t tab_index,
        PointI cursor_screen_px,
        float anchor_ratio_x,
        float anchor_ratio_y,
        bool cancelled)>;
    using LastTabClosedCallback = std::function<void()>;
    using WindowCommandCallback = std::function<void(uint32_t sys_command)>; // SC_MINIMIZE / SC_MAXIMIZE / SC_RESTORE / SC_CLOSE
    using EscapeToContentCallback = std::function<void()>;

    inline static constexpr float kTabBarHeightDip = 40.0f;
    inline static constexpr float kTabTopMarginDip = 7.0f;
    inline static constexpr float kTabLeftMarginDip = 10.0f;
    inline static constexpr float kTabMinWidthDip = 96.0f;
    inline static constexpr float kTabMaxWidthDip = 228.0f;
    inline static constexpr float kTabGapDip = 2.0f;
    inline static constexpr float kTabScrollButtonWidthDip = 24.0f;
    inline static constexpr float kTabScrollButtonHeightDip = 28.0f;
    inline static constexpr float kTabScrollButtonGapDip = 2.0f;
    inline static constexpr float kNewTabButtonWidthDip = 28.0f;
    inline static constexpr float kNewTabButtonHeightDip = 28.0f;
    inline static constexpr float kNewTabButtonGapDip = 4.0f;
    inline static constexpr float kMinDragSpaceDip = 48.0f;
    inline static constexpr float kTabCloseButtonSizeDip = 20.0f;
    inline static constexpr float kCaptionButtonWidthDip = 46.0f;

    TabBarController();
    ~TabBarController() override = default;

    // ------------------------------------------------------------------------
    // Tab Lifecycle & Multi-Tab Operations
    // ------------------------------------------------------------------------

    uint64_t AddNewTab(
        std::wstring path,
        bool activate = true,
        std::shared_ptr<const DirectorySnapshot> preloaded_snapshot = nullptr);

    uint64_t AdoptTransferredTab(ExplorerTabState transferred_tab, bool activate = true);
    uint64_t AdoptTransferredTabAt(
        ExplorerTabState transferred_tab,
        size_t insert_index,
        bool activate = true);

    uint64_t DuplicateTab(size_t tab_index);
    bool CloseTabByIndex(size_t tab_index);
    bool CloseTabById(uint64_t tab_id);
    void CloseOtherTabs(size_t keep_index);
    void CloseTabsToRight(size_t base_index);
    [[nodiscard]] std::optional<ExplorerTabState> DetachTabByIndex(size_t tab_index);
    void MoveTabToNewWindow(size_t tab_index);

    bool ActivateTabByIndex(size_t tab_index);
    bool ActivateTabById(uint64_t tab_id);
    void CycleNextTab(bool forward = true);

    [[nodiscard]] size_t GetTabCount() const noexcept { return tabs_.size(); }
    [[nodiscard]] size_t GetActiveTabIndex() const noexcept { return active_index_; }
    [[nodiscard]] ExplorerTabState* GetActiveTab() noexcept;
    [[nodiscard]] const ExplorerTabState* GetActiveTab() const noexcept;
    [[nodiscard]] ExplorerTabState* FindTabById(uint64_t tab_id) noexcept;
    [[nodiscard]] const std::vector<ExplorerTabState>& GetTabs() const noexcept { return tabs_; }

    // ------------------------------------------------------------------------
    // Navigation History Stack (with Scroll Offset & Selection Anchor Snapshot)
    // ------------------------------------------------------------------------

    // Navigates the active tab to target_path, pushing current state onto back_stack.
    void NavigateActiveTabTo(
        std::wstring target_path,
        std::vector<std::wstring> initial_select_paths = {});

    [[nodiscard]] bool CanGoBack() const noexcept;
    [[nodiscard]] bool CanGoForward() const noexcept;
    [[nodiscard]] bool CanGoUp() const noexcept;

    bool GoBack();
    bool GoForward();
    bool GoUp();

    // Updates the active tab's cached DirectorySnapshot for zero-I/O tab switching.
    void UpdateActiveTabSnapshot(std::shared_ptr<const DirectorySnapshot> snapshot);

    // Clears cached snapshots on all inactive tabs (e.g., when global show_extensions/hidden toggles).
    void InvalidateInactiveTabSnapshots() noexcept;

    // Retreats any tab currently located on the specified drive letter back to "This PC"
    // and drops its cached snapshot so directory handles on that drive can be released.
    bool EvacuateTabsOnDrive(wchar_t drive_letter);

    // Retreats any tab currently located on the specified disconnected WPD portable device back to "This PC".
    bool EvacuateTabsOnPortableDevice(std::wstring_view device_token);

    // Refreshes tab titles (e.g., after background drive volume label cache finishes updating).
    void RefreshTabTitles();

    // ------------------------------------------------------------------------
    // Win11 WM_NCHITTEST & OLE Drag Hover-Dwell Support
    // ------------------------------------------------------------------------

    void SetWindowMaximizedState(bool is_maximized) noexcept;
    [[nodiscard]] bool IsWindowMaximized() const noexcept { return is_window_maximized_; }
    void SetMaximizeButtonNcState(bool hovered, bool pressed) noexcept;

    // Returns HTMAXBUTTON on Maximize button, HTCAPTION on empty non-tab space,
    // or HTCLIENT on all tab headers / interactive buttons.
    [[nodiscard]] LRESULT HitTestNonClientZone(PointF window_pos_dip) const noexcept;

    // Cross-window tab merge insertion hit-test & in-bar merged tab preview
    [[nodiscard]] std::optional<size_t> HitTestExternalTabInsertIndex(PointF window_pos_dip) const noexcept;
    void SetExternalMergePreview(std::optional<ExternalTabMergePreview> preview);
    void ClearExternalMergePreview() noexcept { SetExternalMergePreview(std::nullopt); }
    [[nodiscard]] bool CancelActiveTabDrag() noexcept;

    // Hit-tests tab headers as direct folder drop targets for ordinary directories
    // (moving/copying dropped files into the tab's directory).
    [[nodiscard]] shell_view::DropTargetHitResult HitTestOleDropTarget(PointF window_pos_dip);
    void ClearOleDragHover() noexcept;

    // Static Path Title & Icon Resolution
    void BindIconPipeline(shell_view::IconExtractionPipeline* icon_pipeline) noexcept {
        icon_pipeline_ = icon_pipeline;
    }
    [[nodiscard]] static bool TryDrawSystemPathIcon(
        const ui::PaintContext& ctx,
        shell_view::IconExtractionPipeline* icon_pipeline,
        ui::Widget* owner_widget,
        std::wstring_view target_path,
        const RectF& slot_rect_dip,
        float icon_size_dip,
        float opacity);
    [[nodiscard]] static std::wstring ResolvePathDisplayTitle(std::wstring_view path);
    [[nodiscard]] static FluentIconGlyph ResolvePathIconGlyph(std::wstring_view path);
    [[nodiscard]] static std::wstring ResolveParentPath(std::wstring_view path);

    // Callbacks
    void SetOnActiveTabChanged(ActiveTabChangedCallback cb) { on_active_tab_changed_ = std::move(cb); }
    void SetOnCaptureViewportState(CaptureViewportStateCallback cb) { on_capture_viewport_ = std::move(cb); }
    void SetOnMoveTabToNewWindow(MoveTabToNewWindowCallback cb) { on_move_to_new_window_ = std::move(cb); }
    void SetOnDetachedTabDragUpdate(DetachedTabDragUpdateCallback cb) { on_detached_drag_update_ = std::move(cb); }
    void SetOnDetachedTabDragEnd(DetachedTabDragEndCallback cb) { on_detached_drag_end_ = std::move(cb); }
    void SetOnLastTabClosed(LastTabClosedCallback cb) { on_last_tab_closed_ = std::move(cb); }
    void SetOnWindowCommand(WindowCommandCallback cb) { on_window_command_ = std::move(cb); }
    void SetOnEscapeToContent(EscapeToContentCallback cb) { on_escape_to_content_ = std::move(cb); }

    // Widget overrides
    [[nodiscard]] bool PreservesFocusOnMouseDown() const noexcept override { return true; }
    void Arrange(const RectF& final_rect_dip) override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseDoubleClick(ui::MouseEvent& event) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnFocusGained() override;
    void OnFocusLost() override;
    void OnKeyDown(ui::KeyEvent& event) override;

private:
    enum class FocusStopKind : uint8_t {
        Tab = 0,
        TabCloseButton = 1,
        NewTabButton = 2,
    };

    struct FocusStop {
        FocusStopKind kind = FocusStopKind::Tab;
        size_t tab_index = 0;
    };
    enum class CaptionButtonKind : uint8_t {
        None = 0,
        Minimize = 1,
        MaximizeRestore = 2,
        Close = 3,
    };

    enum class ScrollButtonKind : uint8_t {
        None = 0,
        Left = 1,
        Right = 2,
    };

    struct TabStripLayout {
        bool overflowing = false;
        float tab_w = kTabMaxWidthDip;
        float content_w = 0.0f;
        float viewport_left = kTabLeftMarginDip;
        float viewport_right = kTabLeftMarginDip;
        float scroll_offset_x = 0.0f;
        float max_scroll_x = 0.0f;
        bool can_scroll_left = false;
        bool can_scroll_right = false;
        RectF scroll_left_btn_rect{};
        RectF scroll_right_btn_rect{};
        RectF new_tab_btn_rect{};
    };

    [[nodiscard]] size_t GetEffectiveVisualSlotCount() const noexcept;
    [[nodiscard]] TabStripLayout ComputeTabStripLayoutForCount(size_t slot_count) const noexcept;
    [[nodiscard]] TabStripLayout ComputeTabStripLayout() const noexcept;
    [[nodiscard]] RectF GetTabSlotRectLocal(size_t index, const TabStripLayout& layout) const noexcept;
    [[nodiscard]] RectF GetTabCloseButtonRectLocal(const RectF& tab_rect) const noexcept;
    [[nodiscard]] bool IsTabCloseButtonInteractive(
        const RectF& close_rc,
        const TabStripLayout& layout) const noexcept;
    [[nodiscard]] RectF GetCaptionButtonRectLocal(CaptionButtonKind kind) const noexcept;

    [[nodiscard]] std::optional<size_t> HitTestTabIndex(
        PointF local_pos_dip,
        const TabStripLayout& layout) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestTabIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] ScrollButtonKind HitTestScrollButton(
        PointF local_pos_dip,
        const TabStripLayout& layout) const noexcept;
    [[nodiscard]] CaptionButtonKind HitTestCaptionButton(PointF local_pos_dip) const noexcept;

    void ClampScrollOffset() noexcept;
    void EnsureTabVisible(size_t index) noexcept;
    void ScrollStripByDip(float delta_x_dip) noexcept;
    void RefreshHoverFromPoint(PointF local_pos_dip) noexcept;
    void EnsureValidFocusStop() noexcept;
    [[nodiscard]] std::optional<FocusStop> ResolveEffectiveFocusStop() const noexcept;

    void ShowTabContextMenu(size_t tab_index, PointI screen_pt);
    void CaptureCurrentTabViewportState();
    void NotifyActiveTabChanged(bool restore_viewport_anchor);

    std::vector<ExplorerTabState> tabs_;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    size_t active_index_ = 0;
    uint64_t next_tab_id_ = 1;

    bool is_window_maximized_ = false;
    float scroll_offset_x_dip_ = 0.0f;
    bool pending_ensure_active_visible_ = false;
    std::optional<size_t> hovered_tab_index_;
    std::optional<size_t> ole_drop_tab_index_;
    std::optional<size_t> hovered_close_tab_index_;
    ScrollButtonKind hovered_scroll_btn_ = ScrollButtonKind::None;
    ScrollButtonKind pressed_scroll_btn_ = ScrollButtonKind::None;
    bool is_new_tab_hovered_ = false;
    bool is_new_tab_pressed_ = false;
    CaptionButtonKind hovered_caption_btn_ = CaptionButtonKind::None;
    CaptionButtonKind pressed_caption_btn_ = CaptionButtonKind::None;
    std::optional<FocusStop> focused_stop_;

    // Horizontal tab drag-reorder & detached tear-off state
    bool is_tab_press_armed_ = false;
    bool is_dragging_tab_ = false;
    bool is_detached_tab_drag_ = false;
    size_t dragged_tab_index_ = 0;
    PointF drag_press_local_pos_dip_{};
    float drag_press_local_x_dip_ = 0.0f;
    float drag_tab_offset_x_dip_ = 0.0f;
    float drag_tab_offset_y_dip_ = 0.0f;
    float drag_initial_tab_width_dip_ = kTabMaxWidthDip;
    float drag_initial_tab_height_dip_ = kTabBarHeightDip - kTabTopMarginDip;
    float current_drag_local_x_dip_ = 0.0f;
    std::optional<ExternalTabMergePreview> external_merge_preview_;

    ActiveTabChangedCallback on_active_tab_changed_;
    CaptureViewportStateCallback on_capture_viewport_;
    MoveTabToNewWindowCallback on_move_to_new_window_;
    DetachedTabDragUpdateCallback on_detached_drag_update_;
    DetachedTabDragEndCallback on_detached_drag_end_;
    LastTabClosedCallback on_last_tab_closed_;
    WindowCommandCallback on_window_command_;
    EscapeToContentCallback on_escape_to_content_;
};

} // namespace liteshell::modules::file_manager
