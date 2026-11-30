#pragma once

#include "os/pch.h"
#include "core/config/ConfigCenter.h"

namespace liteshell::shell_view {

// ============================================================================
// One-time Windows 11 Start Menu & Taskbar Pinned Items Migrator
// Start Menu:
//   Priority 1: Official Export-StartLayout JSON snapshot captured before switch
//   Priority 2: Offline AES-256-CBC decryption of StartMenuExperienceHost start2.bin
// Taskbar:
//   Priority 1: HKCU\...\Explorer\Taskband\Favorites PIDL stream (preserves order + UWP)
//   Priority 2: %APPDATA%\...\User Pinned\TaskBar\*.lnk fallback
// Resolves Win32 apps, Packaged Win32 (FullTrust), .lnk/.url/folders/URIs into
// decoupled PinnedAppItems, maps native File Explorer to LiteShell.FileManager,
// and filters out pure UWP CoreWindow apps that break without native Explorer shell.
// ============================================================================

inline constexpr wchar_t kWin11StartLayoutSnapshotFileName[] = L"win11_startlayout_snapshot.json";
inline constexpr wchar_t kStartMenuMigratedFlagFileName[] = L"startmenu_migrated.flag";
inline constexpr wchar_t kTaskbarMigratedFlagFileName[] = L"taskbar_migrated.flag";

struct MigratedPinnedEntry {
    core::PinnedAppItem item;
    std::wstring preferred_icon_source;
    bool preferred_icon_is_uwp = false;
};

class Win11StartMenuMigrator {
public:
    // Attempts to load and resolve Windows 11 Start Menu pinned items.
    // If `snapshot_json_path` exists, it is parsed first and removed after consumption.
    // Otherwise falls back to offline decryption of the current user's start2.bin.
    // Returns resolved, deduplicated, launchable items in original display order.
    [[nodiscard]] static std::vector<MigratedPinnedEntry> CollectPinnedItems(
        const std::filesystem::path& snapshot_json_path);

    // Attempts to load and resolve Windows 11 Taskbar pinned items offline.
    // Priority 1: HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\Taskband\Favorites
    // Priority 2: %APPDATA%\Microsoft\Internet Explorer\Quick Launch\User Pinned\TaskBar\*.lnk
    // Returns resolved, deduplicated, launchable items in original display order.
    [[nodiscard]] static std::vector<MigratedPinnedEntry> CollectTaskbarPinnedItems();
};

} // namespace liteshell::shell_view
