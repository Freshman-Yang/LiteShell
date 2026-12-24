#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::shell_view {

// ============================================================================
// Standard Windows Cloud Files (CFAPI / SyncRootManager) Sync Root Support
// Zero vendor-private protocols, zero explorer.exe dependencies, x64 & ARM64.
// Works uniformly for OneDrive, iCloud Drive, Dropbox CFAPI, Box, Nextcloud,
// OwnCloud, and any provider registered via StorageProviderSyncRootManager.
// ============================================================================

enum class CloudSyncState : uint8_t {
    None = 0,             // Not in a sync root, or CF_PIN_STATE_EXCLUDED (PINNED | UNPINNED)
    OnlineOnly = 1,       // Unhydrated cloud-only placeholder (available when online)
    SyncPending = 2,      // Hydrating, pending upload/sync, or newly created unsynced item
    LocallyAvailable = 3, // Hydrated on-demand placeholder, in-sync, can free up space
    AlwaysAvailable = 4,  // Pinned & in-sync & locally available on this device
};

struct CloudSyncRootInfo {
    std::wstring id;            // SyncRootManager registry subkey name
    std::wstring root_path;     // Normalized physical folder path (e.g. "C:\Users\Name\OneDrive")
    std::wstring display_name;  // Localized display name (e.g. "OneDrive - Personal")
    std::wstring icon_resource; // Raw IconResource (e.g. "C:\...\OneDrive.exe,-501")
    std::wstring provider_name; // Kernel CfApi provider name
    uint32_t provider_status = 0; // CF_SYNC_PROVIDER_STATUS
    uint32_t sort_order = 0xFFFFFFFFu;
    bool is_nav_pane_registered = false; // True iff actively mounted in Explorer Desktop\NameSpace
    bool show_in_nav_pane = false;       // True iff nav-pane registered and not unpinned by Explorer

    bool operator==(const CloudSyncRootInfo& other) const noexcept = default;
};

struct CloudPinOperationResult {
    size_t succeeded = 0;
    size_t failed = 0;
    HRESULT first_error = S_OK;
};

class CloudSyncRootManager {
public:
    inline static constexpr uint32_t kAttrRecallOnOpen       = 0x00040000u; // FILE_ATTRIBUTE_RECALL_ON_OPEN
    inline static constexpr uint32_t kAttrPinned             = 0x00080000u; // FILE_ATTRIBUTE_PINNED
    inline static constexpr uint32_t kAttrUnpinned           = 0x00100000u; // FILE_ATTRIBUTE_UNPINNED
    inline static constexpr uint32_t kAttrRecallOnDataAccess = 0x00400000u; // FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS

    // Enables PHCM_EXPOSE_PLACEHOLDERS (2) for the current process via
    // ntdll!RtlSetProcessPlaceholderCompatibilityMode so Win32 directory scans
    // receive genuine FILE_ATTRIBUTE_REPARSE_POINT + IO_REPARSE_TAG_CLOUD_* tags
    // instead of disguised placeholder attributes. Safe to call repeatedly.
    static bool EnsurePlaceholderVisibilityEnabled() noexcept;

    // Enumerates live, user-visible standard Cloud Filter sync roots from
    // HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\SyncRootManager,
    // verified via CfGetSyncRootInfoByPath. Must be called off the UI thread.
    [[nodiscard]] static std::vector<CloudSyncRootInfo> EnumerateSyncRoots();

    // O(1) lock-light in-memory read of cached sync roots (zero disk/registry I/O on UI thread).
    [[nodiscard]] static std::vector<CloudSyncRootInfo> GetCachedSyncRoots();

    // Asynchronously refreshes the process-wide sync root cache on the MTA thread pool.
    static void RefreshSyncRootsAsync(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        std::function<void()> on_updated = nullptr);

    // Longest-prefix match of a physical path against cached sync roots (O(N), N typically 0..4).
    [[nodiscard]] static std::optional<CloudSyncRootInfo> MatchSyncRoot(std::wstring_view path);

    // Returns true iff path is the exact root directory of a cached sync root.
    [[nodiscard]] static bool IsExactSyncRootPath(
        std::wstring_view path,
        CloudSyncRootInfo* out_info = nullptr);

    // Returns true if attributes indicate an excluded item (PINNED | UNPINNED set simultaneously).
    [[nodiscard]] static constexpr bool IsExcludedCloudAttributes(uint32_t file_attributes) noexcept {
        return file_attributes != INVALID_FILE_ATTRIBUTES &&
               (file_attributes & (kAttrPinned | kAttrUnpinned)) == (kAttrPinned | kAttrUnpinned);
    }

    // Returns true if a directory is an unpopulated remote cloud directory whose enumeration
    // could trigger on-demand network population (avoid in background auto-probes / recursive BFS).
    [[nodiscard]] static constexpr bool IsUnhydratedCloudDirectoryAttributes(
        uint32_t file_attributes) noexcept {
        return file_attributes != INVALID_FILE_ATTRIBUTES &&
               (file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
               (file_attributes & (FILE_ATTRIBUTE_OFFLINE | kAttrRecallOnOpen)) != 0;
    }

    // Zero-extra-I/O 4-state classifier using WIN32_FIND_DATAW attributes + reparse tag
    // via CfGetPlaceholderStateFromAttributeTag.
    [[nodiscard]] static CloudSyncState ClassifyCloudSyncState(
        uint32_t file_attributes,
        uint32_t reparse_tag,
        bool is_inside_sync_root) noexcept;

    // Queries live 4-state cloud sync status for a single path (off UI thread).
    [[nodiscard]] static CloudSyncState QueryPathCloudSyncState(
        std::wstring_view path,
        bool is_inside_sync_root);

    // Localized human-readable label for a CloudSyncState (for tooltips & Preview Pane).
    [[nodiscard]] static std::wstring GetCloudSyncStateLabel(CloudSyncState state);

    // Parses an IconResource string ("path,-501" or "path,5" or "path.ico") into
    // expanded file path and signed icon index.
    [[nodiscard]] static bool ParseIconResourceLocation(
        std::wstring_view icon_resource,
        std::wstring& out_file_path,
        int& out_icon_index);

    // Executes OS-standard CFAPI pin state change ("Always keep on this device" or
    // "Free up space") using CfOpenFileWithOplock + CfSetPinState. Must run off UI thread.
    [[nodiscard]] static CloudPinOperationResult SetPinStateForPaths(
        std::span<const std::wstring> paths,
        bool always_keep_on_device);
};

} // namespace liteshell::shell_view
