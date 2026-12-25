#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::shell_view {

// ============================================================================
// Standard Windows Portable Devices (WPD: MTP / PTP) Support
// Pure Windows SDK PortableDeviceApi COM implementation:
//  - Zero vendor-private protocols
//  - Zero explorer.exe invocation
//  - Zero in-process Shell namespace (IShellFolder / WpdShServiceObj) black-holes
//  - Works identically on x64 and ARM64 Windows 11
// ============================================================================

struct PortableDeviceInfo {
    std::wstring device_token;   // Canonical lowercase token without '\' or '/' (from PnP ID)
    std::wstring pnp_device_id;  // Raw WPD PnP device interface path (\\?\usb#...#{6ac27878-...})
    std::wstring root_path;      // Canonical LiteShell virtual path: "wpd:\<device_token>"
    std::wstring friendly_name;  // Display name (e.g. "vivo X200 Ultra")
    std::wstring manufacturer;   // e.g. "vivo"
    std::wstring model;          // e.g. "vivo X200 Ultra"
    std::wstring protocol;       // e.g. "MTP: 1.00"
    uint32_t device_type = 0;    // WPD_DEVICE_TYPE_* (0=Generic, 1=Camera, 2=MediaPlayer, 3=Phone, 4=Video)

    bool operator==(const PortableDeviceInfo& other) const noexcept = default;
};

struct PortableDeviceParsedPath {
    std::wstring device_token;           // Lowercase canonical device token
    std::vector<std::wstring> segments;  // [storage_name, dir1, dir2, ...] (empty for device root)
    bool is_device_root = false;         // True for "wpd:\<device_token>"
    bool is_storage_root = false;        // True for "wpd:\<device_token>\<storage_name>"
};

struct PortableDeviceItem {
    std::wstring object_id;              // WPD object ID (session-scoped)
    std::wstring name;                   // Display/file name (no slashes)
    std::wstring full_path;              // Canonical "wpd:\<token>\..." path
    bool is_storage = false;             // True for top-level WPD storage objects
    bool is_removable_storage = false;   // True for removable SD card storage
    bool is_directory = false;           // True for storages and folders
    bool is_hidden = false;
    bool can_delete = true;
    bool is_read_only = false;
    uint64_t size_bytes = 0;
    uint64_t storage_capacity_bytes = 0;
    uint64_t storage_free_bytes = 0;
    std::wstring storage_fs_type;
    uint64_t last_write_time_100ns = 0;
    uint64_t created_time_100ns = 0;
};

enum class PortableDeviceError : uint8_t {
    None = 0,
    DeviceNotFound = 1,
    PathNotFound = 2,
    AccessDenied = 3,
    DeviceBusy = 4,
    ReadOnly = 5,
    IoError = 6,
    Cancelled = 7,
};

enum class PortableDeviceProbeResult : uint8_t {
    Cancelled = 0,
    HasSubfolders = 1,
    NoSubfolders = 2,
    Indeterminate = 3,
};

struct PortableDeviceOpResult {
    bool succeeded = false;
    PortableDeviceError error = PortableDeviceError::None;
    std::wstring created_or_renamed_path;
    uint32_t items_processed = 0;
    uint32_t items_failed = 0;
};

class PortableDeviceManager {
public:
    inline static constexpr std::wstring_view kPathPrefix = L"wpd:\\";
    inline static constexpr std::wstring_view kDeviceIconRequestPrefix = L"shell:WpdDev\\";
    inline static constexpr std::wstring_view kStorageIconRequestPrefix = L"shell:WpdStorage\\";

    // Pure path helpers (zero I/O, safe on UI thread)
    [[nodiscard]] static bool IsPortableDevicePath(std::wstring_view path) noexcept;
    [[nodiscard]] static bool IsPortableDeviceRootPath(std::wstring_view path) noexcept;
    [[nodiscard]] static bool TryParsePath(
        std::wstring_view path,
        PortableDeviceParsedPath& out_parsed);
    [[nodiscard]] static std::wstring CanonicalizePath(std::wstring_view raw_path);
    [[nodiscard]] static std::wstring BuildDeviceRootPath(std::wstring_view device_token);
    [[nodiscard]] static std::wstring GetParentPath(std::wstring_view path);
    [[nodiscard]] static std::wstring GetLeafDisplayName(std::wstring_view path);

    // Synthetic icon-pipeline keys
    [[nodiscard]] static std::wstring BuildDeviceIconRequestPath(std::wstring_view device_token);
    [[nodiscard]] static bool TryParseDeviceIconRequestPath(
        std::wstring_view path,
        std::wstring& out_device_token);
    [[nodiscard]] static std::wstring BuildStorageIconRequestPath(bool is_removable);
    [[nodiscard]] static bool TryParseStorageIconRequestPath(
        std::wstring_view path,
        bool& out_is_removable);

    // Device discovery & lock-light cache
    [[nodiscard]] static std::vector<PortableDeviceInfo> EnumerateDevices();
    [[nodiscard]] static std::vector<PortableDeviceInfo> GetCachedDevices();
    [[nodiscard]] static std::optional<PortableDeviceInfo> FindCachedByToken(
        std::wstring_view device_token);
    [[nodiscard]] static std::optional<PortableDeviceInfo> FindCachedByPath(
        std::wstring_view path);

    static bool RefreshSyncAndDetectChanges(
        std::vector<std::wstring>* out_changed_tokens = nullptr);

    static void RefreshAsync(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus = nullptr,
        std::function<void()> on_updated = nullptr,
        bool publish_event_on_change = true);

    // Releases all cached WPD COM sessions cleanly before COM uninitialization.
    static void Shutdown() noexcept;

    // Directory / storage browsing (must be called off the UI thread)
    [[nodiscard]] static bool ListDirectory(
        std::wstring_view folder_path,
        std::vector<PortableDeviceItem>& out_items,
        bool* out_is_read_only = nullptr,
        PortableDeviceError* out_error = nullptr,
        const std::atomic<uint64_t>* cancel_token = nullptr,
        uint64_t expected_generation = 0);

    // Fast child-folder listing for breadcrumb chevrons and sidebar tree expansion
    [[nodiscard]] static bool ListSubfolders(
        std::wstring_view folder_path,
        std::vector<std::pair<std::wstring, std::wstring>>& out_name_and_paths,
        size_t max_subfolders = 512);

    // Lightweight, foreground-yielding probe checking whether a WPD device root or folder
    // contains at least one visible subfolder/storage (for sidebar tree expand chevrons).
    [[nodiscard]] static PortableDeviceProbeResult ProbeHasSubfolder(
        std::wstring_view folder_path,
        bool show_hidden = false,
        const std::shared_ptr<std::atomic<bool>>& alive = nullptr,
        size_t max_entries = 256,
        uint64_t time_budget_ms = 150);

    // File transfer & management operations (must be called off the UI thread)
    [[nodiscard]] static bool DownloadFileToLocal(
        std::wstring_view wpd_file_path,
        const std::wstring& local_dest_path,
        PortableDeviceError* out_error = nullptr);

    // Downloads a single WPD file into a deterministic per-device temp cache for Shell open.
    [[nodiscard]] static std::wstring ExtractVirtualFileToTemp(
        std::wstring_view wpd_file_path);

    // Downloads selected WPD files/folders recursively into a fresh temp staging folder
    // suitable for clipboard CF_HDROP copy to local folders.
    [[nodiscard]] static std::vector<std::wstring> ExtractVirtualPathsToTempStage(
        const std::vector<std::wstring>& wpd_paths);

    // Uploads local files and/or directories (recursively) into a writable WPD folder.
    [[nodiscard]] static PortableDeviceOpResult UploadLocalPathsToDirectory(
        const std::vector<std::wstring>& local_paths,
        std::wstring_view wpd_dest_dir_path);

    // Creates a new folder inside a writable WPD storage/folder.
    [[nodiscard]] static PortableDeviceOpResult CreateFolder(
        std::wstring_view wpd_parent_dir,
        std::wstring_view folder_name);

    // Renames a WPD file or folder inside a writable storage.
    [[nodiscard]] static PortableDeviceOpResult RenameObject(
        std::wstring_view wpd_item_path,
        std::wstring_view new_name);

    // Permanently deletes one or more WPD files/folders (recursively for folders).
    [[nodiscard]] static PortableDeviceOpResult DeleteObjects(
        const std::vector<std::wstring>& wpd_item_paths);

    // Extracts embedded WPD_RESOURCE_THUMBNAIL bytes (if available) without downloading full media.
    [[nodiscard]] static bool ExtractObjectThumbnailBytes(
        std::wstring_view wpd_file_path,
        std::vector<uint8_t>& out_bytes);
};

} // namespace liteshell::shell_view
