#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "shell_view/CloudSyncRootManager.h"
#include "shell_view/DesktopNamespaceModel.h"

namespace liteshell::modules::file_manager {

// ============================================================================
// 3.5.3 ContiguousStringArena: Slab-Allocated Wide String Pool (Zero Fragmentation)
// Pointers and std::wstring_view instances into allocated slabs never invalidate
// during the lifetime of the arena, and every stored string is null-terminated
// so .data() can be passed directly to Win32 APIs such as StrCmpLogicalW.
// ============================================================================

class ContiguousStringArena {
public:
    inline static constexpr size_t kDefaultSlabChars = 65536; // 128 KB per slab
    inline static constexpr size_t kMinSlabChars = 512;       // 1 KB compact initial slab

    ContiguousStringArena() = default;
    explicit ContiguousStringArena(size_t initial_slab_chars) noexcept;
    ~ContiguousStringArena() = default;

    ContiguousStringArena(const ContiguousStringArena&) = delete;
    ContiguousStringArena& operator=(const ContiguousStringArena&) = delete;
    ContiguousStringArena(ContiguousStringArena&&) noexcept = default;
    ContiguousStringArena& operator=(ContiguousStringArena&&) noexcept = default;

    // Appends text + trailing L'\0' into the current slab (or allocates a new slab)
    // and returns a stable, null-terminated std::wstring_view.
    [[nodiscard]] std::wstring_view Allocate(std::wstring_view text);

    void Clear() noexcept;

    [[nodiscard]] size_t GetTotalAllocatedChars() const noexcept { return total_chars_; }
    [[nodiscard]] size_t GetSlabCount() const noexcept { return slabs_.size(); }

private:
    struct Slab {
        std::unique_ptr<wchar_t[]> buffer;
        size_t capacity = 0;
        size_t used = 0;
    };

    std::vector<Slab> slabs_;
    size_t total_chars_ = 0;
    size_t initial_slab_chars_ = kDefaultSlabChars;
};

// ============================================================================
// 3.5.3 DirectoryEntry & DirectorySnapshot
// ============================================================================

enum class EnumerationStatus : uint8_t {
    Ok = 0,
    Empty = 1,
    AccessDenied = 2,
    NetworkAuthRequired = 3,
    PathNotFound = 4,
    IoError = 5,
    Cancelled = 6,
    InvalidArchive = 7,
    NotADirectory = 8,
};

struct DirectoryEntry {
    uint64_t id_hash = 0;                 // Normalized path hash (HashNormalizedPathFnv1a64)
    std::wstring_view full_path;          // Null-terminated view into ContiguousStringArena
    std::wstring_view raw_name;           // Null-terminated on-disk filename (e.g. "File10.txt")
    std::wstring_view display_name;       // UI display name (respecting show_file_extensions & NeverShowExt)
    std::wstring_view extension;          // Lowercase extension with dot (e.g. ".txt"), empty for folders
    std::wstring_view type_name;          // Process-cached SHGFI_TYPENAME description
    std::wstring_view formatted_date;       // Pre-formatted "YYYY/MM/DD HH:MM" (LastWriteTime) in arena
    std::wstring_view formatted_added_date; // Pre-formatted max(CreationTime, LastWriteTime) (aliases formatted_date when equal)
    std::wstring_view formatted_size;       // Pre-formatted size ("1.2 MB"), STRICTLY EMPTY L"" for folders!
    std::wstring_view parent_location;      // Relative parent folder path for search results (empty = current folder)

    uint64_t file_size = 0;               // 0 for directories
    uint64_t storage_free_bytes = 0;      // Free bytes for portable device storage volumes
    uint64_t storage_total_bytes = 0;     // Total capacity bytes for portable device storage volumes
    uint64_t last_write_time_100ns = 0;   // FILETIME packed as uint64_t
    uint64_t added_time_100ns = 0;        // max(CreationTime, LastWriteTime) packed as uint64_t
    uint32_t file_attributes = 0;
    shell_view::ShellItemKind kind = shell_view::ShellItemKind::File;

    uint16_t visual_name_weight = 0;      // CJK=2, ASCII=1 weight for Top-32 sampled column auto-fit
    uint16_t highlight_start = 0;         // Primary search match highlight start index in display_name
    uint16_t highlight_length = 0;        // Primary search match highlight char count in display_name
    uint16_t highlight_start_2 = 0;       // Secondary non-adjacent token highlight start
    uint16_t highlight_length_2 = 0;      // Secondary non-adjacent token highlight length
    uint16_t highlight_start_3 = 0;       // Tertiary non-adjacent token highlight start
    uint16_t highlight_length_3 = 0;      // Tertiary non-adjacent token highlight length
    bool is_directory = false;
    bool is_storage_volume = false;       // True for WPD device-root storage volumes (rendered as capacity cards)
    bool is_removable_storage = false;    // True for removable SD/card storage on a WPD device
    bool is_hidden = false;               // FILE_ATTRIBUTE_HIDDEN (renders at 50% opacity)
    bool is_reparse_point = false;        // Name-surrogate reparse point (symlink / junction)
    bool is_cloud_placeholder = false;    // OneDrive/iCloud recall-on-access placeholder
    shell_view::CloudSyncState cloud_sync_state = shell_view::CloudSyncState::None;
    bool is_archive = false;              // .zip / .7z / .rar (open externally, never zipfldr)
    bool is_shortcut = false;             // .lnk / .url
    bool is_executable = false;           // .exe / .bat / .cmd / .msi
    bool is_public_desktop = false;       // True when sourced from Public\Desktop
    bool is_virtual_node = false;         // True for virtual desktop shell nodes (This PC, Recycle Bin, User's Files, Network)
};

struct DirectorySnapshot {
    uint64_t generation_id = 0;
    std::wstring folder_path;
    EnumerationStatus status = EnumerationStatus::Ok;
    int32_t win32_error_code = 0;
    bool is_partial_progressive = false;        // True when slow network share (>100ms) flushes first screen
    bool is_incremental_watcher_update = false; // True when triggered by ReadDirectoryChangesW
    bool is_search_result = false;              // True when produced by DualTrackSearchEngine
    bool search_in_progress = false;            // True while Track 2 recursive BFS is still running
    bool search_results_truncated = false;      // True when Track 2 hit kMaxRecursiveMatches cap
    bool search_using_relevance_order = false;  // True when ordered by SearchMatchRank rather than column sort
    bool is_downloads_root = false;             // True when folder_path matches FOLDERID_Downloads root
    bool is_zip_archive_view = false;           // True when browsing inside a .zip archive
    bool is_portable_device_view = false;       // True when browsing a WPD (MTP/PTP) portable device
    bool is_portable_device_root = false;       // True at WPD device root (listing storages)
    bool is_read_only_volume = false;           // True for DRIVE_CDROM or FILE_READ_ONLY_VOLUME
    bool is_cloud_sync_scope = false;           // True when browsing inside a Cloud Filter sync root
    std::wstring cloud_sync_provider_name;      // Display name of active sync root (e.g. "OneDrive - Personal")

    // Optional pin keeping the root ContiguousStringArena alive across zero-copy re-sorts
    // so entries' std::wstring_view pointers never dangle and const snapshots are never mutated.
    std::shared_ptr<const DirectorySnapshot> backing_arena_owner;

    ContiguousStringArena string_arena;
    std::vector<DirectoryEntry> entries;
    std::vector<uint32_t> sorted_indices; // Indirection array ordered by active sort field & direction

    shell_view::ShellSortField sort_field = shell_view::ShellSortField::Name;
    bool sort_ascending = true;

    [[nodiscard]] size_t GetVisibleCount() const noexcept {
        return sorted_indices.size();
    }

    [[nodiscard]] const DirectoryEntry& GetSortedEntry(size_t display_index) const noexcept {
        return entries[sorted_indices[display_index]];
    }
};

// ============================================================================
// 3.5.3 DirectoryEnumerator: FindFirstFileExW Large-Fetch Scanner,
// Ext->TypeName Process Cache, Parallel StrCmpLogicalW Sorter & Watcher
// ============================================================================

class DirectoryEnumerator {
public:
    using SnapshotReadyCallback = std::function<void(std::shared_ptr<const DirectorySnapshot> snapshot)>;

    inline static constexpr uint32_t kProgressiveNetworkTimeoutMs = 100; // >100ms progressive flush
    inline static constexpr uint32_t kWatcherDebounceWindowMs = 100;     // 100ms debounce

    DirectoryEnumerator();
    ~DirectoryEnumerator();

    DirectoryEnumerator(const DirectoryEnumerator&) = delete;
    DirectoryEnumerator& operator=(const DirectoryEnumerator&) = delete;

    bool Initialize(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        core::ConfigCenter* config_center,
        shell_view::DesktopNamespaceModel* desktop_model = nullptr);

    void Shutdown() noexcept;

    void SetSnapshotReadyCallback(SnapshotReadyCallback callback);

    // ------------------------------------------------------------------------
    // Non-Blocking Directory Enumeration & Asynchronous Re-Sorting
    // ------------------------------------------------------------------------

    // Cancels any in-flight scan, starts a new FindFirstFileExW (FindExInfoBasic |
    // FIND_FIRST_EX_LARGE_FETCH) enumeration on the MTA thread pool, and attaches
    // the ReadDirectoryChangesW incremental watcher.
    void NavigateAndEnumerateAsync(
        std::wstring folder_path,
        shell_view::ShellSortField sort_field,
        bool sort_ascending,
        HWND auth_owner_hwnd = nullptr);

    // Re-enumerates the currently watched directory (preserving viewport anchor when incremental == true).
    void RefreshCurrentDirectoryAsync(bool incremental_watcher_update = false);

    // Sorts the active snapshot on the background thread pool and delivers an updated snapshot
    // with the new sorted_indices array without re-reading the disk.
    void ResortCurrentSnapshotAsync(
        shell_view::ShellSortField sort_field,
        bool sort_ascending);

    // Adopts an already-enumerated snapshot (for zero-I/O tab switch / "Move Tab to New Window")
    // and arms the background ReadDirectoryChangesW watcher without re-enumerating the disk.
    void AdoptCachedSnapshotAndWatch(std::shared_ptr<const DirectorySnapshot> cached_snapshot);

    // Cancels any active enumeration and stops the directory watcher.
    void StopWatchingAndCancel() noexcept;

    [[nodiscard]] std::shared_ptr<const DirectorySnapshot> GetCurrentSnapshot() const;
    [[nodiscard]] std::wstring GetCurrentFolderPath() const;

    // ------------------------------------------------------------------------
    // Asynchronous Subfolder Enumeration (for Breadcrumb '>' Chevron Popup)
    // ------------------------------------------------------------------------

    using SubfolderListCallback = std::function<void(
        const std::wstring& parent_path,
        std::vector<std::pair<std::wstring, std::wstring>> name_and_paths)>;

    // Enumerates immediate child directories asynchronously on the MTA thread pool with timeout guard.
    void EnumerateSubfoldersAsync(
        std::wstring parent_folder_path,
        SubfolderListCallback on_complete,
        uint32_t timeout_ms = 1500,
        size_t max_subfolders = 512);

    // ------------------------------------------------------------------------
    // Process-Wide Ext -> TypeName Cache & Deep-Water File System Helpers
    // ------------------------------------------------------------------------

    // Normalizes directory path (strips \\?\ prefix, trims trailing slash for non-root, normalizes "C:" -> "C:\").
    [[nodiscard]] static std::wstring NormalizeDirectoryPath(std::wstring_view raw_path);

    // Resolves the normalized FOLDERID_Downloads root path (short-TTL cached to avoid repeated registry lookups).
    [[nodiscard]] static std::wstring GetKnownDownloadsPath();

    // Returns true iff raw_path refers to the user's Downloads root folder itself (not its subfolders).
    [[nodiscard]] static bool IsDownloadsRootPath(std::wstring_view raw_path);

    // Returns true when folders should be grouped ahead of files for the given location and sort field.
    [[nodiscard]] static bool ShouldSortFoldersFirst(
        std::wstring_view folder_path,
        shell_view::ShellSortField sort_field);

    // O(1) process-wide memory cache lookup via SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES (zero disk I/O).
    [[nodiscard]] static std::wstring_view GetCachedExtensionTypeName(
        std::wstring_view lowercase_extension_with_dot,
        bool is_directory = false);

    // O(1) pure in-memory drive display label lookup ("Local Disk (C:)").
    // Never invokes GetVolumeInformationW or GetDiskFreeSpaceExW on the calling UI thread.
    [[nodiscard]] static std::wstring GetCachedDriveDisplayLabel(
        wchar_t drive_letter,
        UINT drive_type = DRIVE_UNKNOWN);

    static void UpdateCachedDriveLabel(
        wchar_t drive_letter,
        std::wstring_view raw_volume_name);

    static void InvalidateCachedDriveLabel(wchar_t drive_letter = 0);

    // Asynchronously refreshes local volume labels on the MTA thread pool (skipping offline remote drives).
    static void RefreshDriveLabelsAsync(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        std::function<void()> on_updated = nullptr);

    // WSL / Linux Namespace (Plan 9 Network Provider, zero VM wakeup)
    struct WslDistroInfo {
        std::wstring name;      // e.g. L"Ubuntu"
        std::wstring root_path; // e.g. L"\\\\wsl.localhost\\Ubuntu"

        bool operator==(const WslDistroInfo& other) const noexcept {
            return name == other.name && root_path == other.root_path;
        }
    };

    // Fast registry check (respects System.IsPinnedToNameSpaceTree == 0 opt-out).
    [[nodiscard]] static bool IsWslLinuxNamespaceRegistered() noexcept;

    // Enumerates installed WSL distros via native WNetOpenEnumW("Plan 9 Network Provider")
    // without waking up stopped WSL2 VMs. Must be called off the UI thread.
    [[nodiscard]] static std::vector<WslDistroInfo> EnumerateWslDistros();

    // O(1) in-memory read of the last enumerated WSL distros (zero I/O on UI thread).
    [[nodiscard]] static std::vector<WslDistroInfo> GetCachedWslDistros();

    // Asynchronously refreshes cached WSL distros on the MTA thread pool.
    static void RefreshWslDistrosAsync(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        std::function<void()> on_updated = nullptr);

    // Formats file size ("1.25 MB", "512 B"). Strictly returns empty L"" for directories.
    [[nodiscard]] static std::wstring FormatFileSizeForDisplay(
        uint64_t size_bytes,
        bool is_directory);

    // Formats FILETIME (100ns intervals since 1601) into "YYYY/MM/DD HH:MM".
    [[nodiscard]] static std::wstring FormatFileTimeForDisplay(uint64_t filetime_100ns);

    // Computes visual character length weight (CJK/wide char = 2, ASCII = 1) for Top-32 sampled column auto-fit.
    [[nodiscard]] static constexpr uint16_t ComputeVisualLengthWeight(std::wstring_view text) noexcept {
        uint32_t weight = 0;
        for (wchar_t ch : text) {
            weight += (static_cast<uint16_t>(ch) > 0x007Fu) ? 2u : 1u;
        }
        return static_cast<uint16_t>((std::min)(weight, static_cast<uint32_t>(0xFFFFu)));
    }

    // Deep-Water Guard 1: Cloud placeholder check (OneDrive / iCloud recall-on-data-access or offline).
    [[nodiscard]] static constexpr bool IsCloudPlaceholderAttributes(uint32_t file_attributes) noexcept {
        constexpr uint32_t kRecallOnDataAccess = 0x00400000u; // FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
        constexpr uint32_t kRecallOnOpen       = 0x00040000u; // FILE_ATTRIBUTE_RECALL_ON_OPEN
        return (file_attributes & (FILE_ATTRIBUTE_OFFLINE | kRecallOnDataAccess | kRecallOnOpen)) != 0;
    }

    // Distinguishes true name-surrogate links (symlinks / junctions, bit 29 = 0x20000000)
    // from non-surrogate reparse points such as OneDrive Cloud Filter folders (IO_REPARSE_TAG_CLOUD*).
    [[nodiscard]] static constexpr bool IsNameSurrogateReparsePoint(
        uint32_t file_attributes,
        uint32_t reparse_tag) noexcept {
        if ((file_attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            return false;
        }
        return (reparse_tag == 0) || ((reparse_tag & 0x20000000u) != 0);
    }

    // Deep-Water Guard 2: Archive file check (.zip / .7z / .rar -> never enter zipfldr.dll).
    [[nodiscard]] static bool IsArchiveExtension(std::wstring_view lowercase_ext) noexcept;

    // Sorts an index array [0..entries.size()-1] using optional Folders-First + StrCmpLogicalW natural order.
    static void SortEntryIndices(
        std::span<const DirectoryEntry> entries,
        std::vector<uint32_t>& inout_indices,
        shell_view::ShellSortField sort_field,
        bool ascending,
        bool folders_first = true);

private:
    struct AsyncLifetimeState {
        std::atomic<bool> alive{true};
        std::atomic<uint64_t> active_request_token{0};
        std::mutex task_mutex;
        std::condition_variable task_cv;
        uint32_t active_tasks{0};
    };

    void ExecuteScanOnMta(
        std::shared_ptr<AsyncLifetimeState> lifetime,
        uint64_t request_token,
        std::wstring folder_path,
        shell_view::ShellSortField sort_field,
        bool sort_ascending,
        bool is_incremental_update,
        HWND auth_owner_hwnd,
        bool allow_interactive_auth = true);

    void DispatchUncHostScanAsync(
        std::shared_ptr<std::atomic<bool>> alive,
        std::shared_ptr<AsyncLifetimeState> lifetime,
        uint64_t request_token,
        std::wstring canonical_host,
        shell_view::ShellSortField sort_field,
        bool sort_ascending,
        bool is_incremental_update,
        bool allow_interactive_auth,
        HWND auth_owner_hwnd);

    void PopulateDesktopVirtualSnapshot(
        DirectorySnapshot& snapshot,
        bool show_extensions,
        bool show_hidden,
        bool show_super_hidden,
        const std::shared_ptr<AsyncLifetimeState>& lifetime = nullptr,
        uint64_t request_token = 0);

    void StartDirectoryWatcher(const std::wstring& physical_folder_path, uint64_t watch_token);
    void StopDirectoryWatcher() noexcept;
    void WatcherThreadLoop(std::wstring physical_folder_path, uint64_t watch_token);

    core::ThreadPool* thread_pool_{nullptr};
    core::EventBus* event_bus_{nullptr};
    core::ConfigCenter* config_center_{nullptr};
    shell_view::DesktopNamespaceModel* desktop_model_{nullptr};

    std::shared_ptr<std::atomic<bool>> alive_token_ = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<AsyncLifetimeState> async_lifetime_;
    std::atomic<bool> initialized_{false};

    mutable std::shared_mutex snapshot_mutex_;
    std::shared_ptr<const DirectorySnapshot> current_snapshot_;
    std::wstring current_folder_path_;
    shell_view::ShellSortField current_sort_field_{shell_view::ShellSortField::Name};
    bool current_sort_ascending_{true};
    HWND last_auth_owner_hwnd_{nullptr};
    SnapshotReadyCallback snapshot_ready_cb_;

    std::mutex watcher_mutex_;
    std::atomic<bool> watcher_stop_requested_{false};
    HANDLE watcher_stop_event_{nullptr};
    std::thread watcher_thread_;
    std::wstring watched_path_;
};

} // namespace liteshell::modules::file_manager
