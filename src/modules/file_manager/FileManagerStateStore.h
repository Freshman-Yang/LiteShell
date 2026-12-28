#pragma once

#include "os/pch.h"
#include "core/config/ConfigCenter.h"
#include "shell_view/DesktopNamespaceModel.h"

namespace liteshell::modules::file_manager {

// ============================================================================
// 3.5.1 & 3.5.3 FileExplorerViewMode & filemgr_state.toml Schema
// ============================================================================

enum class FileExplorerViewMode : uint8_t {
    Details = 0,         // "details"
    SmallIcons = 1,      // "small_icons" (32 DIP)
    MediumIcons = 2,     // "medium_icons" (48 DIP)
    LargeIcons = 3,      // "large_icons" (96 DIP)
    ExtraLargeIcons = 4, // "extra_large_icons" (256 DIP)
};

[[nodiscard]] constexpr FileExplorerViewMode ParseFileExplorerViewMode(
    std::string_view mode_str) noexcept {
    if (mode_str == "small_icons") {
        return FileExplorerViewMode::SmallIcons;
    }
    if (mode_str == "medium_icons") {
        return FileExplorerViewMode::MediumIcons;
    }
    if (mode_str == "large_icons") {
        return FileExplorerViewMode::LargeIcons;
    }
    if (mode_str == "extra_large_icons") {
        return FileExplorerViewMode::ExtraLargeIcons;
    }
    return FileExplorerViewMode::Details;
}

[[nodiscard]] constexpr std::string_view ToFileExplorerViewModeString(
    FileExplorerViewMode mode) noexcept {
    switch (mode) {
        case FileExplorerViewMode::SmallIcons:
            return "small_icons";
        case FileExplorerViewMode::MediumIcons:
            return "medium_icons";
        case FileExplorerViewMode::LargeIcons:
            return "large_icons";
        case FileExplorerViewMode::ExtraLargeIcons:
            return "extra_large_icons";
        case FileExplorerViewMode::Details:
        default:
            return "details";
    }
}

struct FileManagerWindowState {
    int32_t pos_x = 160;
    int32_t pos_y = 100;
    float width_dip = 1120.0f;
    float height_dip = 720.0f;
    bool is_maximized = false;

    bool operator==(const FileManagerWindowState&) const noexcept = default;
};

struct FileManagerLayoutState {
    inline static constexpr float kDefaultNavSidebarWidthDip = 220.0f;
    inline static constexpr float kMinNavSidebarWidthDip = 140.0f;
    inline static constexpr float kMaxNavSidebarWidthDip = 480.0f;

    inline static constexpr float kDefaultPreviewPaneWidthDip = 300.0f;
    inline static constexpr float kMinPreviewPaneWidthDip = 180.0f;
    inline static constexpr float kMaxPreviewPaneWidthDip = 640.0f;

    float nav_sidebar_width_dip = kDefaultNavSidebarWidthDip;
    bool show_nav_pane = true;
    bool show_command_bar = true;
    bool show_nav_quick_access = true;
    bool show_nav_linux = true;
    bool show_nav_recycle_bin = true;
    bool show_this_pc_quick_access = true;
    bool preview_pane_open = false;
    float preview_pane_width_dip = kDefaultPreviewPaneWidthDip;
    FileExplorerViewMode view_mode = FileExplorerViewMode::Details;
    shell_view::ShellSortField sort_by = shell_view::ShellSortField::Name;
    bool sort_ascending = true;

    bool operator==(const FileManagerLayoutState&) const noexcept = default;
};

struct FileManagerColumnsState {
    inline static constexpr float kMinColumnWidthDip = 48.0f; // 48 DIP safety minimum
    inline static constexpr float kDefaultNameWidthDip = 340.0f;
    inline static constexpr float kDefaultLocationWidthDip = 240.0f;
    inline static constexpr float kDefaultDateWidthDip = 160.0f;
    inline static constexpr float kDefaultTypeWidthDip = 140.0f;
    inline static constexpr float kDefaultSizeWidthDip = 110.0f;
    inline static constexpr float kDefaultRecycleOrigLocWidthDip = 280.0f;
    inline static constexpr float kDefaultRecycleDateDelWidthDip = 160.0f;

    float col_name_width_dip = kDefaultNameWidthDip;
    float col_location_width_dip = kDefaultLocationWidthDip;
    float col_date_width_dip = kDefaultDateWidthDip;
    float col_type_width_dip = kDefaultTypeWidthDip;
    float col_size_width_dip = kDefaultSizeWidthDip;
    float recycle_orig_loc_width_dip = kDefaultRecycleOrigLocWidthDip;
    float recycle_date_del_width_dip = kDefaultRecycleDateDelWidthDip;

    void ClampAll() noexcept {
        col_name_width_dip = (std::max)(kMinColumnWidthDip, col_name_width_dip);
        col_location_width_dip = (std::max)(kMinColumnWidthDip, col_location_width_dip);
        col_date_width_dip = (std::max)(kMinColumnWidthDip, col_date_width_dip);
        col_type_width_dip = (std::max)(kMinColumnWidthDip, col_type_width_dip);
        col_size_width_dip = (std::max)(kMinColumnWidthDip, col_size_width_dip);
        recycle_orig_loc_width_dip = (std::max)(kMinColumnWidthDip, recycle_orig_loc_width_dip);
        recycle_date_del_width_dip = (std::max)(kMinColumnWidthDip, recycle_date_del_width_dip);
    }

    bool operator==(const FileManagerColumnsState&) const noexcept = default;
};

struct FolderSortPreference {
    shell_view::ShellSortField sort_by = shell_view::ShellSortField::Name;
    bool sort_ascending = true;

    bool operator==(const FolderSortPreference&) const noexcept = default;
};

struct FolderSortOverrideEntry {
    std::wstring normalized_path;
    shell_view::ShellSortField sort_by = shell_view::ShellSortField::Name;
    bool sort_ascending = true;

    bool operator==(const FolderSortOverrideEntry&) const noexcept = default;
};

struct CloudNavVisibilityOverride {
    std::wstring normalized_path;
    bool visible = true;

    bool operator==(const CloudNavVisibilityOverride&) const noexcept = default;
};

struct ThisPcDriveVisibilityOverride {
    std::wstring normalized_path; // e.g. L"G:\\"
    bool visible = true;

    bool operator==(const ThisPcDriveVisibilityOverride&) const noexcept = default;
};

struct ThisPcNamespaceVisibilityOverride {
    std::wstring clsid; // Canonical uppercase "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}"
    bool visible = true;

    bool operator==(const ThisPcNamespaceVisibilityOverride&) const noexcept = default;
};

struct FileManagerPersistentState {
    inline static constexpr size_t kMaxFolderSortOverrides = 64;
    inline static constexpr size_t kMaxCloudNavOverrides = 32;
    inline static constexpr size_t kMaxThisPcDriveOverrides = 26;
    inline static constexpr size_t kMaxThisPcNamespaceOverrides = 32;

    FileManagerWindowState window;
    FileManagerLayoutState layout;
    FileManagerColumnsState columns;
    std::vector<FolderSortOverrideEntry> folder_sorts; // MRU-ordered per-folder sort overrides
    std::vector<CloudNavVisibilityOverride> cloud_nav_overrides; // Explicit per-sync-root nav visibility
    std::vector<ThisPcDriveVisibilityOverride> this_pc_drive_overrides; // Explicit per-virtual-FS drive visibility
    std::vector<ThisPcNamespaceVisibilityOverride> this_pc_namespace_overrides; // Explicit per-MyComputer\NameSpace visibility

    bool operator==(const FileManagerPersistentState&) const noexcept = default;
};

// ============================================================================
// FileManagerStateStore: Debounced Atomic Persistence for state/filemgr_state.toml
// ============================================================================

class FileManagerStateStore {
public:
    inline static constexpr uint64_t kDebounceIntervalMs = 500;

    FileManagerStateStore() = default;
    ~FileManagerStateStore();

    FileManagerStateStore(const FileManagerStateStore&) = delete;
    FileManagerStateStore& operator=(const FileManagerStateStore&) = delete;

    // Resolves state/filemgr_state.toml path from ConfigCenter (or fallback data root)
    // and loads existing state (or writes default state if missing).
    bool Initialize(
        core::ConfigCenter* config_center = nullptr,
        const std::filesystem::path& explicit_state_file_path = {});

    // Flushes any pending dirty state immediately and shuts down.
    void Shutdown() noexcept;

    [[nodiscard]] const std::filesystem::path& GetStateFilePath() const noexcept {
        return state_file_path_;
    }

    // ------------------------------------------------------------------------
    // Thread-Safe State Snapshot Accessors & Mutators
    // ------------------------------------------------------------------------

    [[nodiscard]] FileManagerPersistentState GetState() const;
    [[nodiscard]] FileManagerWindowState GetWindowState() const;
    [[nodiscard]] FileManagerLayoutState GetLayoutState() const;
    [[nodiscard]] FileManagerColumnsState GetColumnsState() const;
    [[nodiscard]] FolderSortPreference GetSortOrderForFolder(std::wstring_view folder_path) const;
    [[nodiscard]] std::optional<bool> GetCloudRootNavVisibilityOverride(
        std::wstring_view root_path) const;
    [[nodiscard]] bool IsCloudRootVisibleInNavPane(
        std::wstring_view root_path,
        bool system_default_visible) const;
    [[nodiscard]] std::optional<bool> GetVirtualDriveThisPcVisibilityOverride(
        wchar_t drive_letter) const;
    [[nodiscard]] bool IsVirtualDriveVisibleInThisPc(wchar_t drive_letter) const;
    [[nodiscard]] std::optional<bool> GetThisPcNamespaceVisibilityOverride(
        std::wstring_view clsid) const;
    [[nodiscard]] bool IsThisPcNamespaceVisible(std::wstring_view clsid) const;

    void UpdateWindowState(const FileManagerWindowState& window_state);
    void UpdateLayoutState(const FileManagerLayoutState& layout_state);
    void UpdateColumnsState(const FileManagerColumnsState& columns_state);

    void SetNavSidebarWidthDip(float width_dip);
    void SetShowNavPane(bool show);
    void SetShowCommandBar(bool show);
    void SetShowNavQuickAccess(bool show);
    void SetShowNavLinux(bool show);
    void SetShowNavRecycleBin(bool show);
    void SetShowThisPcQuickAccess(bool show);
    void SetPreviewPaneOpen(bool open);
    void SetPreviewPaneWidthDip(float width_dip);
    void SetViewMode(FileExplorerViewMode mode);
    void SetSortOrder(shell_view::ShellSortField sort_by, bool ascending);
    void SetSortOrderForFolder(
        std::wstring_view folder_path,
        shell_view::ShellSortField sort_by,
        bool ascending);
    void SetCloudRootNavVisibility(std::wstring_view root_path, bool visible);
    void SetVirtualDriveThisPcVisibility(wchar_t drive_letter, bool visible);
    void SetThisPcNamespaceVisibility(std::wstring_view clsid, bool visible);
    void SetDetailsColumnWidths(
        float name_dip,
        float date_dip,
        float type_dip,
        float size_dip);
    void SetSearchLocationColumnWidth(float location_dip);
    void SetRecycleBinColumnWidths(
        float orig_loc_dip,
        float date_del_dip);

    // Checks if debounce window has elapsed and writes atomically to disk if dirty.
    bool FlushIfDue();

    // Immediately writes state to state/filemgr_state.toml if dirty (or unconditionally if force == true).
    bool FlushNow(bool force = false) noexcept;

    [[nodiscard]] bool IsDirty() const noexcept {
        return dirty_.load(std::memory_order_acquire);
    }

    // Registers/unregisters a notification invoked whenever state is marked dirty
    // (used by FileExplorerWindow to arm a one-shot 500ms debounce timer without 60Hz idle polling).
    using DirtyScheduledCallback = std::function<void()>;
    uint64_t AddDirtyListener(DirtyScheduledCallback callback);
    void RemoveDirtyListener(uint64_t listener_id) noexcept;

    // Static Serialization / Parsing Helpers
    [[nodiscard]] static std::string SerializeToToml(const FileManagerPersistentState& state);
    [[nodiscard]] static bool ParseFromToml(
        std::string_view utf8_toml,
        FileManagerPersistentState& out_state);

private:
    void MarkDirtyLocked() noexcept;
    void NotifyDirtyListeners() const;

    std::filesystem::path state_file_path_;
    mutable std::shared_mutex mutex_;
    FileManagerPersistentState state_{};

    mutable std::mutex listener_mutex_;
    uint64_t next_listener_id_{1};
    std::vector<std::pair<uint64_t, DirtyScheduledCallback>> dirty_listeners_;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> dirty_{false};
    std::atomic<uint64_t> last_mutation_tick_ms_{0};
};

} // namespace liteshell::modules::file_manager
