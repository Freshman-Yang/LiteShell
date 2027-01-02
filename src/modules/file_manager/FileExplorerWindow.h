#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "shell_view/OleDragDropEngine.h"
#include "modules/file_manager/AddressBreadcrumbBar.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "modules/file_manager/ExplorerCommandBar.h"
#include "modules/file_manager/FileListViewport.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "modules/file_manager/NavigationSidebarView.h"
#include "modules/file_manager/TabBarController.h"

namespace liteshell::modules::file_manager {

// Forward declarations for Part B components (plugged in during Step 14)
class ThisPcDrivesView;
class RecycleBinView;
class DualTrackSearchEngine;
class PreviewPaneHost;

// ============================================================================
// 3.5.1 FileExplorerWindow: Top-Level Borderless Tabbed File Explorer Window,
// Win11 Snap Layouts (WM_NCHITTEST), 5-Zone Splitter Container & Status Bar
// ============================================================================

class FileExplorerWindow : public os::Win32Window {
public:
    using OpenNewWindowCallback = std::function<void(
        std::wstring initial_path,
        std::optional<ExplorerTabState> transferred_tab)>;
    using WindowClosedCallback = std::function<void(FileExplorerWindow* closed_window)>;
    using DetachedTabDragUpdateWindowCallback = std::function<void(
        FileExplorerWindow* window,
        const TabDragPreviewInfo& info)>;
    using DetachedTabDragEndWindowCallback = std::function<void(
        FileExplorerWindow* window,
        size_t tab_index,
        PointI cursor_screen_px,
        float anchor_ratio_x,
        float anchor_ratio_y,
        bool cancelled)>;
    using SpecialPathViewRouterCallback = std::function<bool(
        FileExplorerWindow* window,
        const std::wstring& path)>;
    using PreviewTargetChangedCallback = std::function<void(
        const std::wstring& selected_file_path,
        bool preview_pane_open)>;
    using SearchQueryDispatchedCallback = std::function<void(
        const std::wstring& folder_path,
        const std::wstring& query,
        bool committed,
        bool preserve_view_anchor)>;
    using DeviceChangeCallback = std::function<void(WPARAM wparam, LPARAM lparam)>;
    using CustomViewRefreshCallback = std::function<bool(const ui::Widget::Ptr& active_custom_view)>;
    using CustomViewActionsMenuCallback = std::function<bool(
        const ui::Widget::Ptr& active_custom_view,
        const ui::PopupMenuPlacement& placement)>;
    using CustomViewActionCallback = std::function<bool(const ui::Widget::Ptr& active_custom_view)>;
    using CustomViewOleDropHitTestCallback = std::function<std::optional<shell_view::DropTargetHitResult>(
        const ui::Widget::Ptr& active_custom_view,
        PointF window_pos_dip,
        std::span<const std::wstring> dragged_files)>;
    using BlurBudgetStateChangedCallback = std::function<void()>;

    struct CustomViewCommandAdapter {
        std::function<void()> on_recycle_empty;
        std::function<void(bool selected_only)> on_recycle_restore;
        std::function<void()> on_recycle_cut;
        std::function<void()> on_recycle_delete;
        std::function<void()> on_recycle_select_all;
        std::function<void()> on_recycle_clear_selection;
        std::function<void()> on_recycle_invert_selection;
        std::function<std::pair<RecycleBinSortColumn, bool>()> get_recycle_sort;
        std::function<void(RecycleBinSortColumn column, bool ascending)> set_recycle_sort;
        std::function<bool()> has_any_recycle_items;
        std::function<std::wstring()> get_recycle_original_drives;
        std::function<bool()> can_rename_custom_selection;
        std::function<wchar_t()> get_selected_ejectable_drive_letter;
        std::function<wchar_t()> get_selected_formattable_drive_letter;
        std::function<bool(wchar_t drive_letter)> is_drive_ejectable;
        std::function<void(wchar_t drive_letter)> eject_drive;
        std::function<void(wchar_t drive_letter)> on_before_format_drive;
    };

    inline static constexpr wchar_t kExplorerWindowClassName[] = L"LiteShell_FileExplorerWnd";
    inline static constexpr float kSplitterHitWidthDip = 6.0f; // 6 DIP splitter zone
    inline static constexpr float kStatusBarHeightDip = 28.0f;
    inline static constexpr UINT_PTR kSearchTrack2DebounceTimerId = 0x4C535344u; // 'LSSD'
    inline static constexpr UINT kSearchTrack2DebounceMs = 140u;
    inline static constexpr UINT kSearchTrack2BroadScopeDebounceMs = 320u;
    inline static constexpr UINT_PTR kSlowRenameTimerId = FileListViewport::kSlowRenameTimerId; // 'LSFR'

    FileExplorerWindow();
    ~FileExplorerWindow() noexcept override;

    // Creates and shows the top-level File Explorer window.
    // Either opens initial_path (and optionally selects select_items) or adopts transferred_tab.
    bool InitializeAndShow(
        const ShellHostContext& host_ctx,
        FileManagerStateStore* state_store,
        shell_view::OleDragDropEngine* drag_drop_engine,
        std::wstring initial_path = {},
        std::vector<std::wstring> select_items = {},
        std::optional<ExplorerTabState> transferred_tab = std::nullopt,
        std::optional<RectI> explicit_normal_bounds_px = std::nullopt,
        std::optional<bool> explicit_maximized = std::nullopt,
        HMONITOR preferred_monitor = nullptr);

    void CloseAndDestroy() noexcept;

    // ------------------------------------------------------------------------
    // External Navigation & /select Routing (RequestNavigateAndSelectEvent)
    // ------------------------------------------------------------------------

    void NavigateAndSelect(
        const std::wstring& folder_or_virtual_path,
        std::span<const std::wstring> select_item_paths = {},
        bool open_in_new_tab = true);

    void RefreshActiveView();
    void ApplyThemeAndMaterial();
    bool SetBlurSuppressedByOcclusion(bool suppressed, bool trim_dxgi = true);
    [[nodiscard]] bool IsBlurSuppressedByOcclusion() const noexcept {
        return blur_suppressed_by_occlusion_ || gdi_snapshot_frozen_;
    }
    [[nodiscard]] bool IsGdiSnapshotFrozen() const noexcept { return gdi_snapshot_frozen_; }
    [[nodiscard]] bool IsInSizeMoveLoop() const noexcept { return in_size_move_loop_; }
    void OnDeviceLostRecovered();

    // ------------------------------------------------------------------------
    // Part B Extension Hooks (Special Views, Dual-Track Search & Preview Pane)
    // ------------------------------------------------------------------------

    void SetCustomCenterViewWidget(const ui::Widget::Ptr& custom_view);
    [[nodiscard]] const ui::Widget::Ptr& GetCustomCenterViewWidget() const noexcept {
        return custom_center_view_;
    }

    void SetPreviewPaneWidget(const ui::Widget::Ptr& preview_widget);
    [[nodiscard]] const ui::Widget::Ptr& GetPreviewPaneWidget() const noexcept {
        return preview_pane_widget_;
    }

    void SetPreviewPaneOpen(bool open);
    [[nodiscard]] bool IsPreviewPaneOpen() const noexcept { return preview_pane_open_; }
    void SetShowCommandBar(bool show);
    [[nodiscard]] bool IsCommandBarVisible() const noexcept { return show_command_bar_; }
    void SetShowNavPane(bool show);
    [[nodiscard]] bool IsNavPaneVisible() const noexcept { return show_nav_pane_; }
    void SetShowThisPcQuickAccess(bool show, bool notify_listeners = true);
    [[nodiscard]] bool IsThisPcQuickAccessVisible() const noexcept {
        return show_this_pc_quick_access_;
    }
    void RefreshNavSidebarCloudVisibility();

    [[nodiscard]] TabBarController* GetTabBar() const noexcept { return tab_bar_.get(); }
    void SetExternalTabMergePreview(std::optional<ExternalTabMergePreview> preview);
    [[nodiscard]] AddressBreadcrumbBar* GetAddressBar() const noexcept { return address_bar_.get(); }
    [[nodiscard]] ExplorerCommandBar* GetCommandBar() const noexcept { return command_bar_.get(); }
    [[nodiscard]] NavigationSidebarView* GetSidebar() const noexcept { return nav_sidebar_.get(); }
    [[nodiscard]] FileListViewport* GetFileListViewport() const noexcept { return file_list_viewport_.get(); }
    [[nodiscard]] DirectoryEnumerator* GetDirectoryEnumerator() noexcept { return &enumerator_; }
    void SyncCommandBarState();
    void MountDiskImageAsync(
        const std::wstring& image_path,
        SidebarOpenDisposition disposition = SidebarOpenDisposition::CurrentTab);

    // Callbacks for FileManagerModule & Part B components
    void SetOnOpenNewWindow(OpenNewWindowCallback cb) { on_open_new_window_ = std::move(cb); }
    void SetOnWindowClosed(WindowClosedCallback cb) { on_window_closed_ = std::move(cb); }
    void SetOnDetachedTabDragUpdate(DetachedTabDragUpdateWindowCallback cb) {
        on_detached_tab_drag_update_ = std::move(cb);
    }
    void SetOnDetachedTabDragEnd(DetachedTabDragEndWindowCallback cb) {
        on_detached_tab_drag_end_ = std::move(cb);
    }
    void SetSpecialPathViewRouter(SpecialPathViewRouterCallback cb) { special_view_router_ = std::move(cb); }
    void SetOnPreviewTargetChanged(PreviewTargetChangedCallback cb) { on_preview_target_changed_ = std::move(cb); }
    void SetOnSearchQueryDispatched(SearchQueryDispatchedCallback cb) { on_search_dispatched_ = std::move(cb); }
    void SetOnSearchCacheInvalidate(std::function<void()> cb) {
        on_search_cache_invalidate_ = std::move(cb);
    }
    void SetOnSearchSortOverrideChanged(
        std::function<void(std::optional<std::pair<shell_view::ShellSortField, bool>>)> cb) {
        on_search_sort_override_changed_ = std::move(cb);
    }
    void OnSearchSnapshotDelivered(
        std::shared_ptr<const DirectorySnapshot> search_snap,
        bool is_complete);
    void SetOnDeviceChange(DeviceChangeCallback cb) { on_device_change_ = std::move(cb); }
    void SetCustomViewRefreshCallback(CustomViewRefreshCallback cb) {
        on_custom_view_refresh_ = std::move(cb);
    }
    void SetCustomViewActionsMenuCallback(CustomViewActionsMenuCallback cb) {
        on_custom_view_actions_menu_ = std::move(cb);
    }
    void SetCustomViewPropertiesCallback(CustomViewActionCallback cb) {
        on_custom_view_properties_ = std::move(cb);
    }
    void SetCustomViewRenameCallback(CustomViewActionCallback cb) {
        on_custom_view_rename_ = std::move(cb);
    }
    void SetCustomViewOleDropHitTestCallback(CustomViewOleDropHitTestCallback cb) {
        on_custom_view_ole_drop_hit_test_ = std::move(cb);
    }
    void SetCustomViewCommandAdapter(CustomViewCommandAdapter adapter) {
        custom_cmd_adapter_ = std::move(adapter);
    }
    void SetOnBlurBudgetStateChanged(BlurBudgetStateChangedCallback cb) {
        on_blur_budget_state_changed_ = std::move(cb);
    }
    void SetOnShowThisPcQuickAccessChanged(std::function<void(bool)> cb) {
        on_show_this_pc_quick_access_changed_ = std::move(cb);
    }
    void SetOnCloudNavVisibilityChanged(std::function<void()> cb) {
        on_cloud_nav_visibility_changed_ = std::move(cb);
    }
    void SetOnThisPcDriveVisibilityChanged(std::function<void()> cb) {
        on_this_pc_drive_visibility_changed_ = std::move(cb);
    }
    void UpdateStatusSummaryFromCustomView(const ViewportSelectionSummary& summary) {
        UpdateStatusBarSummary(summary);
    }

    // Permanently locks process working directory to %SystemRoot%\System32.
    static void LockProcessWorkingDirectoryToSystem32() noexcept;
    [[nodiscard]] static int32_t GetOpenWindowCount() noexcept {
        return s_open_explorer_windows_.load(std::memory_order_acquire);
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class ExplorerRootWidget;
    friend class ExplorerRootWidget;

    enum class ActiveSplitterDrag : uint8_t {
        None = 0,
        LeftNavSplitter = 1,
        RightPreviewSplitter = 2,
    };

    void BuildUiTree();
    void ArrangeFiveZones();
    void RenderFrame();
    void ReleaseFrozenGdiSnapshot() noexcept;
    void PaintFrozenGdiSnapshot(HDC hdc) const noexcept;
    void ClearGdiRedirectionBitmap() noexcept;
    [[nodiscard]] bool IsGlassBackdropActive() const noexcept;

    void OnActiveTabSwitched(const ExplorerTabState& active_tab, bool restore_viewport_anchor);
    void HandleNavigationRequest(const std::wstring& target_path, SidebarOpenDisposition disposition);
    void HandleAddressBarSubmit(const std::wstring& target_path);
    void ApplyFolderSortOrder(shell_view::ShellSortField field, bool ascending);
    void ApplySearchRelevanceOrder();
    void OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement);
    void ShowPropertiesForActiveView();
    void UpdateStatusBarSummary(const ViewportSelectionSummary& summary);
    void SaveWindowGeometryToStateStore();
    void CancelSearchTrack2DebounceTimer() noexcept;
    void EnsureBreadcrumbOverlayTopmost();
    [[nodiscard]] bool IsPreviewEffectivelyVisible() const noexcept;

    [[nodiscard]] LRESULT PerformNcHitTest(POINT screen_pt) const noexcept;
    [[nodiscard]] bool HandleWindowAcceleratorKey(uint32_t vk, ui::KeyModifiers mods);
    void FocusActiveCenterView(bool from_keyboard);
    void CycleMajorPaneFocus(bool forward);

    void RegisterWindowOleDropTarget();
    [[nodiscard]] shell_view::DropTargetHitResult HitTestWindowOleDrop(
        PointI screen_pt,
        std::span<const std::wstring> dragged_files);

    inline static std::atomic<int32_t> s_open_explorer_windows_{0};
    std::shared_ptr<std::atomic<bool>> alive_token_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<uint64_t> address_submit_token_{0};
    bool is_closed_ = false;
    bool counted_open_window_ = false;
    uint64_t state_dirty_listener_id_ = 0;
    core::EventBus::ScopedSubscription view_options_sub_;
    core::EventBus::ScopedSubscription item_checkboxes_sub_;
    core::EventBus::ScopedSubscription desktop_changed_sub_;
    core::EventBus::ScopedSubscription assoc_changed_sub_;
    core::EventBus::ScopedSubscription icon_changed_sub_;
    core::EventBus::ScopedSubscription drive_topology_sub_;
    core::EventBus::ScopedSubscription drive_label_sub_;
    core::EventBus::ScopedSubscription namespace_changed_sub_;
    core::EventBus::ScopedSubscription portable_devices_changed_sub_;

    ShellHostContext host_ctx_{};
    FileManagerStateStore* state_store_ = nullptr;
    shell_view::OleDragDropEngine* drag_drop_engine_ = nullptr;

    core::SwapChainSurface surface_;
    DirectoryEnumerator enumerator_;
    ui::WidgetHost widget_host_;

    std::shared_ptr<ExplorerRootWidget> root_widget_;
    std::shared_ptr<TabBarController> tab_bar_;
    std::shared_ptr<AddressBreadcrumbBar> address_bar_;
    std::shared_ptr<ExplorerCommandBar> command_bar_;
    std::shared_ptr<NavigationSidebarView> nav_sidebar_;
    std::shared_ptr<FileListViewport> file_list_viewport_;
    ui::Widget::Ptr custom_center_view_;
    ui::Widget::Ptr preview_pane_widget_;

    // Bottom Status Bar controls
    std::shared_ptr<ui::ButtonControl> btn_status_details_view_;
    std::shared_ptr<ui::ButtonControl> btn_status_grid_view_;
    std::shared_ptr<ui::ButtonControl> btn_status_preview_pane_;
    std::wstring status_bar_left_text_;
    ViewportSelectionSummary latest_selection_summary_{};

    // Five-Zone Splitter Geometry (in window DIP coordinates)
    float nav_sidebar_width_dip_ = FileManagerLayoutState::kDefaultNavSidebarWidthDip;
    float preview_pane_width_dip_ = FileManagerLayoutState::kDefaultPreviewPaneWidthDip;
    bool show_nav_pane_ = true;
    bool show_command_bar_ = true;
    bool show_this_pc_quick_access_ = true;
    bool preview_pane_open_ = false;
    bool last_effective_preview_visible_ = false;
    DWORD last_clipboard_seq_ = 0;
    RectF left_splitter_rect_dip_{};
    RectF right_splitter_rect_dip_{};
    RectF center_zone_rect_dip_{};
    RectF preview_zone_rect_dip_{};
    RectF status_bar_rect_dip_{};

    ActiveSplitterDrag active_splitter_drag_ = ActiveSplitterDrag::None;
    float splitter_drag_start_x_dip_ = 0.0f;
    float splitter_drag_start_width_dip_ = 0.0f;
    bool tracking_nc_mouse_leave_ = false;
    bool nc_max_btn_pressed_ = false;

    // Pending anchor restoration when switching tabs or navigating back/forward
    bool pending_restore_anchor_ = false;
    float pending_scroll_y_dip_ = 0.0f;
    bool backdrop_active_ = false;
    bool blur_suppressed_by_occlusion_ = false;
    bool gdi_snapshot_frozen_ = false;
    bool dirty_while_frozen_ = false;
    bool in_size_move_loop_ = false;
    HBITMAP frozen_gdi_bitmap_ = nullptr;
    int32_t frozen_gdi_width_px_ = 0;
    int32_t frozen_gdi_height_px_ = 0;
    COLORREF frozen_gdi_fallback_color_ = RGB(25, 25, 25);
    std::vector<std::wstring> pending_select_paths_;
    std::wstring pending_focused_path_;
    bool pending_center_selection_ = false;
    bool pending_directory_transition_ = false;
    bool search_track2_debounce_armed_ = false;
    bool active_search_in_progress_ = false;
    bool desktop_refresh_coalesce_pending_ = false;
    std::weak_ptr<ui::Widget> last_focused_before_deactivate_;
    std::atomic<uint64_t> search_sort_generation_{0};

    OpenNewWindowCallback on_open_new_window_;
    WindowClosedCallback on_window_closed_;
    DetachedTabDragUpdateWindowCallback on_detached_tab_drag_update_;
    DetachedTabDragEndWindowCallback on_detached_tab_drag_end_;
    SpecialPathViewRouterCallback special_view_router_;
    PreviewTargetChangedCallback on_preview_target_changed_;
    SearchQueryDispatchedCallback on_search_dispatched_;
    std::function<void()> on_search_cache_invalidate_;
    std::function<void(std::optional<std::pair<shell_view::ShellSortField, bool>>)>
        on_search_sort_override_changed_;
    DeviceChangeCallback on_device_change_;
    CustomViewRefreshCallback on_custom_view_refresh_;
    CustomViewActionsMenuCallback on_custom_view_actions_menu_;
    CustomViewActionCallback on_custom_view_properties_;
    CustomViewActionCallback on_custom_view_rename_;
    CustomViewOleDropHitTestCallback on_custom_view_ole_drop_hit_test_;
    BlurBudgetStateChangedCallback on_blur_budget_state_changed_;
    std::function<void(bool)> on_show_this_pc_quick_access_changed_;
    std::function<void()> on_cloud_nav_visibility_changed_;
    std::function<void()> on_this_pc_drive_visibility_changed_;
    CustomViewCommandAdapter custom_cmd_adapter_;
};

} // namespace liteshell::modules::file_manager
