#pragma once

#include "os/pch.h"
#include "WindowTracker.h"

namespace liteshell::shell_view {
class AppCatalogBridge;
}

namespace liteshell::modules::taskbar {

// ============================================================================
// JumpListReader: Standard Windows Jump List Protocol
// Reads application-registered tasks, custom categories, pinned items, and
// system-tracked Recent/Frequent destinations from:
//   %APPDATA%\Microsoft\Windows\Recent\CustomDestinations\<CRC64(AUMID)>.customDestinations-ms
//   %APPDATA%\Microsoft\Windows\Recent\AutomaticDestinations\<CRC64(AUMID)>.automaticDestinations-ms
// Supports Win32 IShellLinkW items, SLDF_RUNAS_USER elevation, UWP JumpList
// activation items, SHLoadIndirectString localization, and ms-appx/ms-appdata
// qualified logo resolution without any application hardcoding.
// ============================================================================

enum class JumpListCategoryKind : uint8_t {
    Custom = 0,
    Pinned = 1,
    Recent = 2,
    Frequent = 3,
    Tasks = 4,
};

struct JumpListEntry {
    std::wstring label;
    std::wstring target_path;   // Win32 executable / file / .lnk / URI target
    std::wstring arguments;     // Win32 command-line args or UWP activation args
    std::wstring working_dir;   // Optional Win32 working directory
    std::wstring uwp_aumid;     // Non-empty when item activates a UWP app via IApplicationActivationManager
    std::wstring icon_location; // Expanded Win32 icon module/file path or resolved local .png/.ico path
    int icon_index = 0;         // Resource index (may be negative resource ID)
    int show_cmd = SW_SHOWNORMAL;
    bool run_as_admin = false;  // Set when SLDF_RUNAS_USER flag is present on the serialized link
    bool is_separator = false;  // Set when PKEY_AppUserModel_IsDestListSeparator is TRUE
};

struct JumpListCategory {
    JumpListCategoryKind kind = JumpListCategoryKind::Custom;
    std::wstring title;         // Custom category heading (empty for built-in kinds)
    bool is_tasks = false;      // Convenience mirror of (kind == JumpListCategoryKind::Tasks)
    std::vector<JumpListEntry> items;
};

struct AppJumpList {
    std::wstring resolved_aumid;
    std::vector<JumpListCategory> categories; // Pinned/Custom/Known first, Tasks last (closest to taskbar)

    [[nodiscard]] bool Empty() const noexcept {
        return categories.empty();
    }
};

class JumpListReader {
public:
    // Computes Windows Shell's standard 64-bit AppID hash (CRC-64-ECMA-182 reflected,
    // polynomial 0x92C64265D32139A4) over uppercased UTF-16LE bytes of app_id.
    [[nodiscard]] static uint64_t ComputeAppIdHash(std::wstring_view app_id);

    // Resolves the matching CustomDestinations / AutomaticDestinations files for a taskbar
    // app group and returns merged categories and items (cached by file stamps).
    [[nodiscard]] static AppJumpList QueryForAppGroup(
        const TaskbarAppGroup& group,
        const shell_view::AppCatalogBridge* app_catalog = nullptr,
        uint32_t target_icon_px = 24,
        bool prefer_dark_theme = true);

    // Clears cached Jump List entries and Start Menu shortcut AUMID mappings.
    static void ClearCache() noexcept;
};

} // namespace liteshell::modules::taskbar
