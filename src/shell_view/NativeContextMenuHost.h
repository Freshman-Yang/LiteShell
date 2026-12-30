#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "ui/controls/PopupMenuWindow.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/PinnedItemsManager.h"

namespace liteshell::shell_view {

// ============================================================================
// 3.1.8 Custom D2D Shell Context Menu Controller (Stage 4 Rewrite)
// Replaces Win32 GDI HMENU / IContextMenu / TrackPopupMenuEx with unified
// frosted-glass ui::PopupMenuWindow and object-specific menus across Desktop
// and File Manager.
// ============================================================================

struct BackgroundViewMenuState {
    bool is_desktop_background = true;
    bool is_details_view = false;
    IconSizeTier icon_size_tier = IconSizeTier::Medium;
    bool auto_arrange_icons = false;
    bool align_icons_to_grid = true;
    bool show_desktop_icons = true;
    bool show_command_bar = true;
    bool show_nav_pane = true;
    ShellSortField sort_field = ShellSortField::Name;
    bool sort_ascending = true;
    bool is_cloud_sync_scope = false;
};

struct ContextMenuCallbacks {
    // True when invoked inside LiteShell File Manager (enables "Open in new tab" & current-tab nav)
    bool is_in_file_manager = false;
    // True when invoked on search results (enables "Open file/folder location")
    bool is_in_search_results = false;

    // 0 = CurrentTab, 1 = NewTab, 2 = NewWindow
    std::function<void(const std::wstring& folder_path, int open_disposition)> on_open_folder_in_host;

    // Invoked BEFORE rename/delete/cut so Preview Pane can release any file handle lock
    std::function<void(std::span<const std::wstring> target_paths)> on_before_file_mutation;

    // Invoked when "Rename" is chosen from the context menu -> triggers F2 inline rename
    std::function<void(const std::wstring& item_path)> on_request_inline_rename;

    // Background menu view/sort callbacks
    std::function<void()> on_select_details_view;
    std::function<void(IconSizeTier new_tier)> on_change_icon_size_tier;
    std::function<void(bool auto_arrange)> on_toggle_auto_arrange;
    std::function<void(bool align_to_grid)> on_toggle_align_to_grid;
    std::function<void(bool show_icons)> on_toggle_show_desktop_icons;
    std::function<void(bool show)> on_toggle_command_bar;
    std::function<void(bool show)> on_toggle_nav_pane;
    std::function<void(ShellSortField field, bool ascending)> on_change_sort;
    std::function<void()> on_refresh;

    // Invoked after "New -> Folder / File" creates a new item so caller can select & start F2 rename
    std::function<void(const std::wstring& created_path)> on_new_item_created;

    // Invoked after "Paste" / "Paste shortcut" completes so Desktop can assign grid cells near cursor
    std::function<void(const std::vector<std::wstring>& pasted_paths)> on_items_pasted;

    // Invoked when "Safe Eject" is chosen on a removable USB drive
    bool is_ejectable_drive = false;
    std::function<void(wchar_t drive_letter)> on_eject_drive;
};

class NativeContextMenuHost {
public:
    NativeContextMenuHost() = default;
    ~NativeContextMenuHost();

    NativeContextMenuHost(const NativeContextMenuHost&) = delete;
    NativeContextMenuHost& operator=(const NativeContextMenuHost&) = delete;

    bool Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        DesktopNamespaceModel* desktop_model = nullptr,
        PinnedItemsManager* pinned_manager = nullptr,
        FileOperationEngine* file_op_engine = nullptr,
        const ui::PopupMenuServices& popup_services = {});

    void Shutdown() noexcept;

    [[nodiscard]] PinnedItemsManager* GetPinnedManager() const noexcept { return pinned_manager_; }
    [[nodiscard]] core::RenderEngine* GetRenderEngine() const noexcept {
        return popup_services_.render_engine;
    }

    // Legacy message hook kept as no-op for caller source compatibility
    std::optional<LRESULT> HandleMenuMessage(
        HWND hwnd,
        UINT msg,
        WPARAM wparam,
        LPARAM lparam) noexcept;

    // Builds object-specific D2D menu items for 1 or N selected items (testable without opening window).
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildItemContextMenuItems(
        HWND owner_hwnd,
        PointI screen_pt,
        std::span<const std::wstring> selected_paths,
        const ContextMenuCallbacks& callbacks = {},
        bool shift_extended = false);

    // Builds D2D background menu items for Desktop or File Manager blank space (testable without opening window).
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildBackgroundContextMenuItems(
        HWND owner_hwnd,
        PointI screen_pt,
        const std::wstring& folder_path,
        const BackgroundViewMenuState& view_state,
        const ContextMenuCallbacks& callbacks = {});

    // Shows object-specific D2D context menu for 1 or N selected items (non-blocking).
    bool ShowItemContextMenu(
        HWND owner_hwnd,
        PointI screen_pt,
        std::span<const std::wstring> selected_paths,
        const ContextMenuCallbacks& callbacks = {},
        bool shift_extended = false);

    // Shows D2D background context menu for Desktop or File Manager blank space (non-blocking).
    bool ShowBackgroundContextMenu(
        HWND owner_hwnd,
        PointI screen_pt,
        const std::wstring& folder_path,
        const BackgroundViewMenuState& view_state,
        const ContextMenuCallbacks& callbacks = {});

    // Builds the shared "New" ("新建") submenu items (Folder, Shortcut, Text Document,
    // plus dynamically discovered HKCR ShellNew templates with native file-type icons).
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildNewSubmenuItems(
        HWND owner_hwnd,
        const std::wstring& folder_path,
        std::function<void(const std::wstring& created_path)> on_new_item_created = {});

    // Built-in Windows 11 native archive compression commands backed by zipfldr.dll COM handlers.
    enum class BuiltinArchiveFormat : uint8_t {
        Zip = 0,
        SevenZip = 1,
        Tar = 2,
        AdditionalOptions = 3,
    };

    // Launches the native Windows Format Drive dialog (SHFormatDrive) on a background STA thread.
    static void InvokeFormatDriveDialog(
        core::ThreadPool* thread_pool,
        HWND owner_hwnd,
        wchar_t drive_letter);

    // Returns true for archive extensions natively extractable via Windows zipfldr.dll
    // (.zip, and on Windows 11 24H2+ .7z, .tar, .tgz, .tar.gz, .tbz2, .tar.bz2, .txz, .tar.xz,
    // .tzst, .tar.zst, .rar, .gz, .bz2, .xz, .zst).
    [[nodiscard]] static bool IsExtractableArchivePath(std::wstring_view path) noexcept;

    // Delegates archive compression to Windows native zipfldr.dll COM handlers
    // on the persistent STA message-pumping thread (shows native progress dialog / wizard).
    static void CompressPathsToArchiveAsync(
        core::ThreadPool* thread_pool,
        std::vector<std::wstring> paths,
        BuiltinArchiveFormat format);

    // Delegates "Extract all" to Windows native zipfldr.dll IContextMenu ("extract" verb)
    // on the persistent STA message-pumping thread (shows native extraction wizard & progress UI).
    static void ExtractArchiveToSubfolderAsync(
        core::ThreadPool* thread_pool,
        std::wstring archive_path);

    // Builds the Windows 11 "Compress to >" ("压缩为 >") submenu backed by native zipfldr.dll
    // COM handlers (ZIP / 7z / TAR / Additional options).
    // Returns std::nullopt when selected paths have no common physical parent directory.
    [[nodiscard]] static std::optional<ui::PopupMenuItem> BuildCompressToSubmenuItem(
        std::span<const std::wstring> selected_paths,
        core::ThreadPool* thread_pool);

    // Builds the "Extract all" ("全部解压缩") item backed by native zipfldr.dll COM handlers.
    [[nodiscard]] static std::optional<ui::PopupMenuItem> BuildExtractAllMenuItem(
        const std::wstring& archive_path,
        core::ThreadPool* thread_pool);

    // Launches Windows Terminal (wt.exe) or PowerShell in the specified working directory.
    static void LaunchTerminalInDirectory(
        std::wstring directory_path,
        bool run_as_admin = false);

    // Queries clipboard CF_HDROP file paths without locking clipboard after return.
    [[nodiscard]] static std::vector<std::wstring> ReadClipboardDropPaths(HWND owner_hwnd = nullptr);

    // Checks if a path is a remote UNC path or mapped network drive.
    [[nodiscard]] static bool IsNetworkUncPath(std::wstring_view path) noexcept;

    // Builds the shared "Send to" ("发送到") cascading submenu item for 1 or N selected paths.
    // Filters out virtual shell nodes and drive roots; returns std::nullopt if no targets apply.
    [[nodiscard]] static std::optional<ui::PopupMenuItem> BuildSendToSubmenuItem(
        std::span<const std::wstring> selected_paths,
        HWND owner_hwnd,
        core::ThreadPool* thread_pool,
        FileOperationEngine* file_op_engine,
        DesktopNamespaceModel* desktop_model = nullptr,
        core::RenderEngine* render_engine = nullptr);

private:
    core::ConfigCenter* config_center_{nullptr};
    core::EventBus* event_bus_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    DesktopNamespaceModel* desktop_model_{nullptr};
    PinnedItemsManager* pinned_manager_{nullptr};
    FileOperationEngine* file_op_engine_{nullptr};
    ui::PopupMenuServices popup_services_{};
};

} // namespace liteshell::shell_view
