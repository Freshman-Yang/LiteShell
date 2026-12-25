#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::shell_view {

// ============================================================================
// Standard Windows MyComputer\NameSpace Virtual Entry Support
// Pure Win32 registry inspection: zero vendor-private protocols, zero
// explorer.exe invocation, zero in-process third-party COM IShellFolder loads.
// Supports both CommandLaunch entries (e.g. Baidu Netdisk) and FolderBacked
// standard filesystem namespace entries (CLSID_ShellFSFolder / FolderShortcut).
// ============================================================================

enum class ThisPcNamespaceKind : uint8_t {
    CommandLaunch = 0, // Shell\Open\Command (non-explorer executable launch)
    FolderBacked = 1,  // Standard FS folder instance backed by an existing directory
};

struct ThisPcNamespaceEntry {
    std::wstring clsid;              // Canonical uppercase "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}"
    ThisPcNamespaceKind kind = ThisPcNamespaceKind::CommandLaunch;
    std::wstring display_name;       // LocalizedString -> CLSID (Default) -> NameSpace (Default)
    std::wstring subtitle_text;      // InfoTip -> System.ItemAuthors -> target_folder_path (FolderBacked)
    std::wstring icon_resource;      // Raw DefaultIcon value (e.g. "C:\...\netdisk_logo.ico" or "dll,-10")
    std::wstring target_folder_path; // Normalized physical folder path (FolderBacked only)
    std::wstring open_exe_path;      // Verified existing executable path (CommandLaunch only)
    std::wstring open_arguments;     // Arguments with %1/%L/%V/%* placeholders stripped
    uint32_t sort_order = 0xFFFFFFFFu;

    bool operator==(const ThisPcNamespaceEntry& other) const noexcept = default;
};

class ThisPcNamespaceManager {
public:
    inline static constexpr std::wstring_view kIconRequestPrefix = L"shell:ThisPcNs\\";

    // Canonicalizes "{...}" to uppercase 38-char GUID form; returns empty string if invalid.
    [[nodiscard]] static std::wstring CanonicalizeClsid(std::wstring_view raw_clsid);

    // Builds/parses the synthetic icon-pipeline key ("shell:ThisPcNs\{CLSID}").
    [[nodiscard]] static std::wstring BuildIconRequestPath(std::wstring_view clsid);
    [[nodiscard]] static bool TryParseIconRequestPath(
        std::wstring_view path,
        std::wstring& out_clsid);

    // Enumerates live, user-visible MyComputer\NameSpace entries from HKCU/HKLM registry.
    // Must be called off the UI thread. Never calls CoCreateInstance.
    [[nodiscard]] static std::vector<ThisPcNamespaceEntry> EnumerateEntries();

    // O(1) lock-light in-memory read of cached entries (zero disk/registry I/O on UI thread).
    [[nodiscard]] static std::vector<ThisPcNamespaceEntry> GetCachedEntries();

    // O(N) lock-light lookup in the in-memory cache by CLSID (case-insensitive).
    [[nodiscard]] static std::optional<ThisPcNamespaceEntry> FindCachedByClsid(
        std::wstring_view clsid);

    // Synchronously refreshes the process-wide cache off the UI thread.
    // Returns true if the cached entry list changed; populates out_changed_clsids with
    // CLSIDs that were added, removed, or modified.
    static bool RefreshSyncAndDetectChanges(
        std::vector<std::wstring>* out_changed_clsids = nullptr);

    // Asynchronously refreshes the process-wide cache on the MTA thread pool.
    // If publish_event_on_change is true and the snapshot changed, publishes
    // ShellThisPcNamespaceChangedEvent on the main thread via event_bus.
    static void RefreshAsync(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus = nullptr,
        std::function<void()> on_updated = nullptr,
        bool publish_event_on_change = true);

    // Launches a CommandLaunch entry asynchronously via os::ProcessLauncher::LaunchAsync.
    static void LaunchCommandEntryAsync(const ThisPcNamespaceEntry& entry);
    static void LaunchCommandAsync(
        std::wstring open_exe_path,
        std::wstring open_arguments);
};

} // namespace liteshell::shell_view
