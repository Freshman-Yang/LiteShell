#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "ui/Widget.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/PopupMenuWindow.h"
#include "ui/controls/ScrollBarControl.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/InlineRenameController.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/PinnedItemsManager.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "shell_view/PortableDeviceManager.h"

namespace liteshell::modules::file_manager {

class FileManagerStateStore;

enum class SidebarItemKind : uint8_t {
    QuickAccessRoot = 0,
    QuickAccessFolder = 1,
    ThisPcRoot = 2,
    DriveVolume = 3,
    TreeDirectory = 4,
    RecycleBin = 5,
    LinuxRoot = 6,
    LinuxDistro = 7,
    CloudSyncRoot = 8,
    ThisPcNamespace = 9,
    PortableDevice = 10,
};

struct SidebarEntry {
    SidebarItemKind kind = SidebarItemKind::QuickAccessFolder;
    uint16_t depth = 0;              // 0 = root, 1 = QA item / Drive, 2..N = subfolder tree
    bool has_chevron = false;
    bool is_expanded = false;
    bool is_loading = false;
    bool is_hidden = false;
    bool needs_subfolder_probe = false;
    uint64_t parent_tree_key = 0;
    uint64_t parent_request_gen = 0;
    size_t child_index_in_parent = 0;
    std::string pinned_id;           // Non-empty for QuickAccessFolder from pinned.toml
    std::wstring display_name;
    std::wstring target_path;
    FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;
    wchar_t drive_letter = 0;        // e.g. L'C' for DriveVolume
    UINT drive_type = DRIVE_UNKNOWN; // DRIVE_FIXED / DRIVE_REMOVABLE / DRIVE_REMOTE
    size_t quick_access_index = 0;
    std::wstring namespace_clsid;    // Canonical "{...}" for ThisPcNamespace
    std::wstring portable_device_token; // Canonical token for PortableDevice
    shell_view::ThisPcNamespaceKind namespace_kind = shell_view::ThisPcNamespaceKind::CommandLaunch;
    std::wstring subtitle_text;      // Tooltip subtitle for ThisPcNamespace
    std::wstring open_exe_path;      // Executable path for CommandLaunch
    std::wstring open_arguments;     // Command-line args for CommandLaunch
    RectF row_rect_local{};
    RectF chevron_rect_local{};
    float text_left_local = 0.0f;
};

enum class SidebarOpenDisposition : uint8_t {
    CurrentTab = 0,
    NewBackgroundTab = 1, // Ctrl+Click or Middle-Click
    NewWindow = 2,        // Shift+Click
    NewForegroundTab = 3, // Context menu "Open in new tab" (open & switch)
};

// ============================================================================
// 3.5.1 NavigationSidebarView: Hierarchical 3-Root Sidebar
//   1. Quick Access (collapsible root -> pinned folders)
//   2. This PC (collapsible root -> local/removable/network drives -> lazy async folder tree)
//   3. Recycle Bin (root drop/navigation node)
// ============================================================================

class NavigationSidebarView : public ui::Widget {
public:
    using NavigateCallback = std::function<void(
        const std::wstring& target_path,
        SidebarOpenDisposition disposition)>;
    using BeforeEjectDriveCallback = std::function<void(wchar_t drive_letter)>;

    struct QuickAccessContextMenuParams {
        std::wstring target_path;
        std::wstring display_name;
        FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;
        HWND owner_hwnd = nullptr;
        shell_view::PinnedItemsManager* pinned_mgr = nullptr;
        shell_view::DesktopNamespaceModel* desktop_model = nullptr;
        shell_view::FileOperationEngine* file_op_engine = nullptr;
        core::ThreadPool* thread_pool = nullptr;
        core::RenderEngine* render_engine = nullptr;
        NavigateCallback on_navigate;
        std::function<void()> on_after_unpin;
    };

    [[nodiscard]] static std::wstring ResolveQuickAccessDisplayName(std::wstring_view path);
    [[nodiscard]] static FluentIconGlyph ResolveQuickAccessIconGlyph(std::wstring_view path);
    [[nodiscard]] static std::wstring ResolveEffectiveQuickAccessFolderPath(
        std::wstring_view target_path,
        shell_view::DesktopNamespaceModel* desktop_model);
    [[nodiscard]] static std::vector<ui::PopupMenuItem> BuildQuickAccessFolderContextMenuItems(
        const QuickAccessContextMenuParams& params);

    inline static constexpr float kRowHeightDip = 32.0f;
    inline static constexpr float kHorizontalPaddingDip = 6.0f;
    inline static constexpr float kTreeIndentStepDip = 14.0f;
    inline static constexpr float kChevronBoxSizeDip = 20.0f;
    inline static constexpr uint64_t kNavHoverDwellTagPrefix = 0x4E41560000000000ULL; // "NAV\0..."

    NavigationSidebarView();
    ~NavigationSidebarView() override;

    void Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        shell_view::PinnedItemsManager* pinned_mgr,
        shell_view::DesktopNamespaceModel* desktop_model,
        shell_view::FileOperationEngine* file_op_engine,
        shell_view::NativeContextMenuHost* context_menu_host,
        shell_view::IconExtractionPipeline* icon_pipeline = nullptr);

    void Shutdown() noexcept;

    // ------------------------------------------------------------------------
    // State Synchronization & Refresh
    // ------------------------------------------------------------------------

    void SetActivePath(std::wstring path);
    [[nodiscard]] const std::wstring& GetActivePath() const noexcept { return active_path_; }

    // Rebuilds Quick Access items, drives under "This PC", and refreshes any expanded tree nodes
    // asynchronously (strictly zero blocking I/O or GetDiskFreeSpaceExW on the UI thread).
    void RefreshSidebarEntries();

    // Rebuilds visible entries immediately from the in-memory drive label cache (zero disk I/O).
    void RefreshDriveLabelsFromCache() { RebuildVisibleEntries(); }

    // Synchronizes a directory's known subfolder existence from an already-enumerated main view snapshot
    // (zero extra I/O; refreshes expanded sidebar nodes on watcher updates).
    void SyncDirectoryHasSubfolders(
        std::wstring_view folder_path,
        bool has_subfolders,
        bool is_watcher_update);

    // Begins F2 inline rename if a Drive or TreeDirectory is active.
    bool BeginInlineRenameActiveItem();

    // ------------------------------------------------------------------------
    // OLE Drag-and-Drop Hit-Testing & 400ms Hover-Dwell Support
    // ------------------------------------------------------------------------

    [[nodiscard]] shell_view::DropTargetHitResult HitTestDropTarget(
        PointF window_pos_dip,
        std::span<const std::wstring> dragged_files = {}) const;
    void ClearDropIndicator() noexcept;
    bool CancelActiveReorder() noexcept;
    bool OpenPropertiesForActiveEntry();
    bool HandleHoverDwellTrigger(uint64_t hover_dwell_id);

    void SetOnNavigate(NavigateCallback callback) { on_navigate_ = std::move(callback); }
    void SetStateStore(FileManagerStateStore* state_store) noexcept { state_store_ = state_store; }
    void SetOnCloudNavVisibilityChanged(std::function<void()> callback) {
        on_cloud_nav_visibility_changed_ = std::move(callback);
    }
    void SetOnThisPcDriveVisibilityChanged(std::function<void()> callback) {
        on_this_pc_drive_visibility_changed_ = std::move(callback);
    }
    void RebuildForCloudVisibilityChange() { RebuildVisibleEntries(); }

    // Builds checkable menu items for navigation pane visibility (Quick Access +
    // detected OS-standard cloud sync roots) shared by sidebar background menu & command bar.
    [[nodiscard]] static std::vector<ui::PopupMenuItem> BuildNavPaneDisplayMenuItems(
        FileManagerStateStore* state_store,
        std::function<void()> on_changed);
    void SetOnBeforeEjectDrive(BeforeEjectDriveCallback callback) {
        on_before_eject_drive_ = std::move(callback);
    }
    void SetOnBeforeFormatDrive(BeforeEjectDriveCallback callback) {
        on_before_format_drive_ = std::move(callback);
    }
    void EjectRemovableDriveAsync(wchar_t drive_letter);

    // Widget overrides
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
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnChar(ui::CharEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    enum class SubfolderProbeState : uint8_t {
        Unknown = 0,
        HasSubfolders = 1,
        NoSubfolders = 2,
    };

    struct TreeChildFolder {
        std::wstring name;
        std::wstring full_path;
        SubfolderProbeState probe_state = SubfolderProbeState::Unknown;
        bool is_hidden = false;
        bool skip_auto_probe = false;
    };

    struct TreeNodeState {
        std::wstring path;
        bool is_expanded = false;
        bool is_loading = false;
        bool children_loaded = false;
        SubfolderProbeState probe_state = SubfolderProbeState::Unknown;
        bool probe_stale = false;
        uint64_t request_gen = 0;
        std::vector<TreeChildFolder> children;
    };

    struct QuickAccessGapHit {
        size_t insert_index = 0;
        float indicator_y_dip = 0.0f;
    };

    void RebuildVisibleEntries();
    void AppendExpandedSubtreeEntries(
        const std::wstring& parent_path,
        uint16_t child_depth,
        uint32_t max_recursion_guard = 32);
    void LayoutEntryRects();

    void ToggleEntryExpanded(size_t entry_index);
    void SetTreeNodeExpanded(const std::wstring& folder_path, bool expanded);
    void RequestTreeSubfoldersAsync(const std::wstring& folder_path, bool force_reload = false);
    void RequestDriveRootProbesAsync(bool force_reprobe = false);
    void ScheduleVisibleSubfolderProbes();
    [[nodiscard]] static bool ResolveHasChevron(
        const TreeNodeState* node,
        SubfolderProbeState child_hint = SubfolderProbeState::Unknown) noexcept;
    void PruneRemovedDriveTreeNodes(DWORD present_drive_mask);
    void RefreshParentTreeNodeOfPath(std::wstring_view child_path);

    [[nodiscard]] RectF GetEntryRowRectDip(size_t entry_index) const noexcept;
    [[nodiscard]] std::optional<QuickAccessGapHit> HitTestQuickAccessInsertGap(
        PointF local_pt,
        bool snap_nearest = false) const noexcept;
    void UpdateQuickAccessInsertIndicator(
        std::optional<size_t> index,
        float y_dip = 0.0f) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestEntryIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> ResolveKeyboardCursorIndex() const noexcept;
    void EnsureEntryVisible(size_t entry_index);
    [[nodiscard]] bool OpenPropertiesForEntry(size_t entry_index);
    [[nodiscard]] bool BeginInlineRenameForEntry(const SidebarEntry& entry);
    void ShowEntryContextMenu(size_t entry_index, PointI screen_pt);
    void ShowBackgroundContextMenu(PointI screen_pt);
    void DisconnectNetworkDriveAsync(wchar_t drive_letter);

    std::shared_ptr<std::atomic<bool>> alive_token_;
    core::ConfigCenter* config_center_ = nullptr;
    core::EventBus* event_bus_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    shell_view::PinnedItemsManager* pinned_mgr_ = nullptr;
    shell_view::DesktopNamespaceModel* desktop_model_ = nullptr;
    shell_view::FileOperationEngine* file_op_engine_ = nullptr;
    shell_view::NativeContextMenuHost* context_menu_host_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    FileManagerStateStore* state_store_ = nullptr;

    core::EventBus::ScopedSubscription pinned_changed_sub_;
    core::EventBus::ScopedSubscription recycle_bin_sub_;
    core::EventBus::ScopedSubscription view_options_sub_;

    bool quick_access_expanded_ = true;
    bool this_pc_expanded_ = true;
    bool linux_expanded_ = false;
    bool has_any_unprobed_entries_ = false;
    uint64_t drive_probe_gen_ = 0;
    uint64_t visible_probe_gen_ = 0;
    size_t active_visible_probe_batches_ = 0;
    std::unordered_set<uint64_t> in_flight_visible_probes_;
    std::unordered_map<uint64_t, TreeNodeState> tree_nodes_;

    std::vector<SidebarEntry> entries_;
    std::wstring active_path_;
    bool recycle_bin_empty_ = true;

    float scroll_offset_y_dip_ = 0.0f;
    float total_content_height_dip_ = 0.0f;
    std::shared_ptr<ui::ScrollBarControl> v_scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
    shell_view::InlineRenameController rename_controller_;

    std::optional<size_t> hovered_index_;
    bool hovered_chevron_ = false;
    std::optional<size_t> pressed_index_;
    bool pressed_on_chevron_ = false;
    std::optional<size_t> keyboard_focused_index_;
    std::wstring type_ahead_buf_;
    uint64_t type_ahead_last_tick_ms_ = 0;
    bool is_reordering_quick_access_ = false;
    size_t reorder_source_entry_index_ = 0;
    float press_down_local_y_dip_ = 0.0f;
    mutable std::optional<size_t> qa_insert_indicator_index_;
    mutable float qa_insert_indicator_y_dip_ = 0.0f;
    mutable bool drag_pin_cache_valid_ = false;
    mutable size_t drag_pin_cache_count_ = 0;
    mutable std::wstring drag_pin_cache_first_;
    mutable bool drag_pin_cache_result_ = false;

    NavigateCallback on_navigate_;
    std::function<void()> on_cloud_nav_visibility_changed_;
    std::function<void()> on_this_pc_drive_visibility_changed_;
    BeforeEjectDriveCallback on_before_eject_drive_;
    BeforeEjectDriveCallback on_before_format_drive_;
};

} // namespace liteshell::modules::file_manager
