#pragma once

#include "os/pch.h"
#include "os/system/DriveStorageUtils.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "ui/Widget.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ScrollBarControl.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/InlineRenameController.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "shell_view/PortableDeviceManager.h"
#include "modules/file_manager/FileListViewport.h"
#include "modules/file_manager/NavigationSidebarView.h"

namespace liteshell::modules::file_manager {

class FileManagerStateStore;

enum class DriveBitLockerState : uint8_t {
    Unencrypted = 0,
    Unlocked = 1,  // BitLocker On / Encrypting (unlocked & protected)
    Suspended = 2, // BitLocker Suspended / Waiting for activation
    Locked = 3,    // Shows lock badge; double-click launches native BitLocker unlock UI
};

struct QuickFolderTileEntry {
    std::wstring display_title;
    std::wstring target_path;
    std::wstring icon_path;      // Resolved physical path for native shell icon & tooltip
    std::wstring subtitle_path;  // Parent path when leaf matches title/known name, else full path
    FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;
    ColorRgba icon_color_dark{ColorRgba::FromHex("#4CC2FF")};
    ColorRgba icon_color_light{ColorRgba::FromHex("#0078D4")};
    RectF card_rect_local{};
};

struct DriveTileEntry {
    wchar_t drive_letter = L'C';
    std::wstring root_path;        // e.g. L"C:\\"
    std::wstring display_title;    // e.g. L"Local Disk (C:)"
    std::wstring volume_label;
    std::wstring file_system_name; // e.g. L"NTFS", L"exFAT"
    std::wstring capacity_text;    // e.g. L"可用空间 128.4 GB，共 512.0 GB"

    UINT drive_type = DRIVE_FIXED; // DRIVE_FIXED / DRIVE_REMOVABLE / DRIVE_REMOTE / DRIVE_CDROM
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    float used_ratio = 0.0f;       // [0.0, 1.0]

    bool capacity_ready = false;
    bool is_offline_or_timeout = false;
    bool is_low_space_danger = false; // True when free space < 10%
    bool is_removable_ejectable = false;
    bool is_virtual_disk = false;      // Mounted VHD/VHDX or virtual ISO
    bool is_read_only_volume = false;  // DRIVE_CDROM or FILE_READ_ONLY_VOLUME
    os::DriveMediaKind media_kind = os::DriveMediaKind::FixedLocal;
    DriveBitLockerState bitlocker_state = DriveBitLockerState::Unencrypted;

    // Drive-letterless MyComputer\NameSpace virtual entry metadata
    bool is_namespace_entry = false;
    shell_view::ThisPcNamespaceKind namespace_kind = shell_view::ThisPcNamespaceKind::CommandLaunch;
    std::wstring namespace_clsid;
    std::wstring open_exe_path;
    std::wstring open_arguments;

    // Standard WPD (MTP / PTP) portable device entry metadata
    bool is_portable_device = false;
    std::wstring portable_device_token;
    uint32_t portable_device_type = 0;

    RectF card_rect_local{};
    RectF eject_btn_rect_local{};
};

// ============================================================================
// 3.5.2 ThisPcDrivesView: "This PC" Grouped Capacity Tiles, Async Non-Blocking
// Space Query, BitLocker Unlock Bridge, USB Hotplug & Safe Eject with
// Internal Handle Yield + Restart Manager Occupation Diagnostics
// ============================================================================

class ThisPcDrivesView : public ui::Widget {
public:
    using NavigateDriveCallback = std::function<void(
        const std::wstring& drive_root_path,
        SidebarOpenDisposition disposition)>;
    using SelectionSummaryCallback = std::function<void(const ViewportSelectionSummary& summary)>;
    using PrepareDriveEjectCallback = std::function<void(wchar_t drive_letter)>;

    inline static constexpr float kSectionHeaderHeightDip = 34.0f;
    inline static constexpr float kQuickFolderTileWidthDip = 232.0f;
    inline static constexpr float kQuickFolderTileHeightDip = 64.0f;
    inline static constexpr float kTileWidthDip = 276.0f;
    inline static constexpr float kTileHeightDip = 84.0f;
    inline static constexpr float kTileGapDip = 12.0f;
    inline static constexpr float kContentPaddingDip = 24.0f;
    inline static constexpr float kLowSpaceWarningThreshold = 0.10f; // Free space < 10% -> Danger red
    inline static constexpr uint32_t kDriveSpaceTimeoutMs = 1500;    // Offline network drive guard

    ThisPcDrivesView();
    ~ThisPcDrivesView() override;

    void Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        shell_view::IconExtractionPipeline* icon_pipeline,
        shell_view::NativeContextMenuHost* context_menu_host,
        shell_view::FileOperationEngine* file_op_engine = nullptr,
        shell_view::PinnedItemsManager* pinned_mgr = nullptr,
        shell_view::DesktopNamespaceModel* desktop_model = nullptr);

    void Shutdown() noexcept;

    // ------------------------------------------------------------------------
    // Drive Discovery, Hotplug & Non-Blocking Capacity Queries
    // ------------------------------------------------------------------------

    // Immediately populates logical drive skeletons and dispatches per-drive asynchronous
    // capacity/BitLocker queries with independent timeout protection on the MTA pool.
    void RefreshDrivesAsync();
    void RefreshNamespaceEntriesFromCache();
    void RefreshPortableDevicesFromCache();
    void RefreshQuickFolders();
    void SetShowQuickAccessSection(bool show);

    // Lightweight startup warmup of local DRIVE_FIXED labels, capacity, and BitLocker status
    // (zero GPU allocation; never touches remote or optical drives).
    static void WarmUpLocalDrivesCacheAsync(core::ThreadPool* thread_pool);
    [[nodiscard]] bool IsQuickAccessSectionVisible() const noexcept {
        return show_quick_access_section_;
    }

    // Handles WM_DEVICECHANGE (DBT_DEVICEARRIVAL / DBT_DEVICEREMOVECOMPLETE) for USB hotplug.
    void OnDeviceChange(WPARAM wparam, LPARAM lparam);

    [[nodiscard]] const std::vector<DriveTileEntry>& GetDrives() const noexcept { return drives_; }
    [[nodiscard]] const std::vector<QuickFolderTileEntry>& GetQuickFolders() const noexcept { return quick_folders_; }
    [[nodiscard]] ViewportSelectionSummary ComputeSelectionSummary() const;
    [[nodiscard]] bool CanRenameSelectedDrive() const noexcept;
    [[nodiscard]] wchar_t GetSelectedEjectableDriveLetter() const noexcept;
    [[nodiscard]] wchar_t GetSelectedFormattableDriveLetter() const noexcept;
    [[nodiscard]] bool IsDriveEjectable(wchar_t drive_letter) const noexcept;

    void OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement);
    void OpenPropertiesForSelectionOrThisPc();
    bool BeginInlineRenameSelectedDrive();
    void ClearSelection();

    // ------------------------------------------------------------------------
    // Safe Eject Pipeline (Internal Handle Yield + CM_Request_Device_EjectW +
    // Kernel-PnP 225 / Restart Manager Process Occupation Diagnostics)
    // ------------------------------------------------------------------------

    struct DriveEjectVetoInfo {
        uint64_t eject_start_ft = 0; // UTC FILETIME recorded right before CM_Request_Device_EjectW
        std::wstring target_device_instance_id;
        std::wstring disk_device_instance_id;
        uint32_t veto_type = 0; // PNP_VETO_TYPE
        std::wstring veto_name;
    };

    void EjectDriveSafelyAsync(wchar_t drive_letter);
    void DisconnectNetworkDriveAsync(wchar_t drive_letter);

    // Diagnoses processes blocking safe eject using Kernel-PnP Event ID 225,
    // Restart Manager fallback, and human-readable PnP veto names.
    [[nodiscard]] static std::vector<std::wstring> DiagnoseDriveEjectBlockers(
        wchar_t drive_letter,
        const DriveEjectVetoInfo& veto_info);

    // Queries Windows Restart Manager API (RmStartSession -> RmRegisterResources -> RmGetList)
    // to identify third-party processes holding open handles on the specified drive.
    [[nodiscard]] static std::vector<std::wstring> DiagnoseLockingProcessesWithRestartManager(
        wchar_t drive_letter);

    // Formats capacity text ("可用空间 XX GB，共 XX GB" / "XX GB free of XX GB").
    [[nodiscard]] static std::wstring FormatCapacitySummaryText(
        uint64_t free_bytes,
        uint64_t total_bytes);

    // Inbound OLE Drop Target Hit-Testing (dropping files onto a drive card copies/moves to drive root)
    [[nodiscard]] shell_view::DropTargetHitResult HitTestOleDropTarget(PointF window_pos_dip);
    void ClearOleDragHover() noexcept;

    // Callbacks
    void SetOnNavigateDrive(NavigateDriveCallback cb) { on_navigate_drive_ = std::move(cb); }
    void SetOnSelectionSummaryChanged(SelectionSummaryCallback cb) { on_selection_summary_ = std::move(cb); }
    void SetOnPrepareDriveEject(PrepareDriveEjectCallback cb) { on_prepare_eject_ = std::move(cb); }
    void SetOnBeforeFormatDrive(PrepareDriveEjectCallback cb) { on_before_format_drive_ = std::move(cb); }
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
    void SetQuickAccessVisibilityHooks(
        std::function<bool()> is_quick_access_visible,
        std::function<void(bool)> on_toggle_quick_access) {
        is_quick_access_section_visible_ = std::move(is_quick_access_visible);
        on_toggle_quick_access_section_ = std::move(on_toggle_quick_access);
    }
    void SetStateStore(FileManagerStateStore* state_store) noexcept { state_store_ = state_store; }
    void SetOnThisPcDriveVisibilityChanged(std::function<void()> cb) {
        on_this_pc_drive_visibility_changed_ = std::move(cb);
    }

    // Builds checkable menu items for This PC visibility (Quick access + mounted virtual
    // filesystem drives) shared by This PC background context menu & Command Bar -> View.
    [[nodiscard]] static std::vector<ui::PopupMenuItem> BuildThisPcDisplayMenuItems(
        FileManagerStateStore* state_store,
        std::function<void(bool)> on_toggle_quick_access,
        std::function<void()> on_drive_visibility_changed);

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseDoubleClick(ui::MouseEvent& event) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnChar(ui::CharEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    [[nodiscard]] bool HasVisibleQuickFolders() const noexcept {
        return show_quick_access_section_ && !quick_folders_.empty();
    }
    [[nodiscard]] bool HasExpandedQuickFolders() const noexcept {
        return HasVisibleQuickFolders() && folders_section_expanded_;
    }
    void PopulateQuickFolders();
    void PrefetchVisibleIcons();
    void LayoutDriveCards();
    void EnsureSelectionVisible();
    [[nodiscard]] std::optional<size_t> HitTestQuickFolderIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestCardIndex(PointF local_pos_dip) const noexcept;
    [[nodiscard]] bool HitTestCardEjectButton(size_t card_index, PointF local_pos_dip) const noexcept;

    void ActivateDriveAtIndex(size_t index, SidebarOpenDisposition disposition);
    bool BeginInlineRenameDrive(size_t index);
    void ShowQuickFolderContextMenu(
        size_t index,
        PointI screen_pt,
        const ui::PopupMenuPlacement* custom_placement = nullptr);
    void ShowQuickAccessHeaderContextMenu(PointI screen_pt);
    void ShowDriveContextMenu(
        size_t index,
        PointI screen_pt,
        const ui::PopupMenuPlacement* custom_placement = nullptr);
    void ShowBackgroundContextMenu(
        PointI screen_pt,
        const ui::PopupMenuPlacement* custom_placement = nullptr);
    void LaunchBitLockerUnlockUi(wchar_t drive_letter);
    void NotifySelectionSummary();

    std::shared_ptr<std::atomic<bool>> alive_token_;
    std::shared_ptr<std::atomic<uint64_t>> refresh_gen_token_;
    core::ConfigCenter* config_center_ = nullptr;
    core::EventBus* event_bus_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    shell_view::NativeContextMenuHost* context_menu_host_ = nullptr;
    shell_view::FileOperationEngine* file_op_engine_ = nullptr;
    shell_view::PinnedItemsManager* pinned_mgr_ = nullptr;
    shell_view::DesktopNamespaceModel* desktop_model_ = nullptr;
    FileManagerStateStore* state_store_ = nullptr;
    shell_view::InlineRenameController rename_controller_;
    core::EventBus::ScopedSubscription drive_label_sub_;
    core::EventBus::ScopedSubscription pinned_changed_sub_;
    core::EventBus::ScopedSubscription namespace_changed_sub_;
    core::EventBus::ScopedSubscription portable_devices_changed_sub_;

    std::atomic<uint64_t> refresh_generation_{0};
    std::vector<QuickFolderTileEntry> quick_folders_;
    std::vector<DriveTileEntry> drives_;

    bool show_quick_access_section_ = true;
    bool folders_section_expanded_ = true;
    bool drives_section_expanded_ = true;
    bool hovered_folders_header_ = false;
    bool hovered_drives_header_ = false;
    RectF folders_header_rect_doc_{};
    RectF drives_header_rect_doc_{};

    std::optional<size_t> selected_quick_folder_index_;
    std::optional<size_t> hovered_quick_folder_index_;
    std::optional<size_t> selected_index_;
    std::optional<size_t> hovered_index_;
    bool right_pressed_ = false;
    bool right_pressed_folders_header_ = false;
    std::optional<size_t> right_pressed_quick_folder_index_;
    std::optional<size_t> right_pressed_card_index_;
    std::optional<size_t> hovered_eject_index_;

    float scroll_offset_y_dip_ = 0.0f;
    float total_content_height_dip_ = 0.0f;
    std::shared_ptr<ui::ScrollBarControl> v_scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
    std::wstring type_ahead_buf_;
    uint64_t type_ahead_last_tick_ms_ = 0;

    NavigateDriveCallback on_navigate_drive_;
    SelectionSummaryCallback on_selection_summary_;
    PrepareDriveEjectCallback on_prepare_eject_;
    PrepareDriveEjectCallback on_before_format_drive_;
    std::function<bool()> is_command_bar_visible_;
    std::function<bool()> is_nav_pane_visible_;
    std::function<void(bool)> on_toggle_command_bar_;
    std::function<void(bool)> on_toggle_nav_pane_;
    std::function<bool()> is_quick_access_section_visible_;
    std::function<void(bool)> on_toggle_quick_access_section_;
    std::function<void()> on_this_pc_drive_visibility_changed_;
};

} // namespace liteshell::modules::file_manager
