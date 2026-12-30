#pragma once

#include "os/pch.h"
#include "os/system/DriveStorageUtils.h"

namespace liteshell::os {

// ============================================================================
// 3.3.1 Heterogeneous Process / UWP / URI Launcher & Focus Handoff
// ============================================================================

enum class LaunchTargetKind : uint8_t {
    AutoDetect = 0,
    Win32App,   // Standard .exe, .bat, .cmd, .lnk, .msc
    UwpApp,     // UWP Application User Model ID (AUMID) via IApplicationActivationManager
    UriScheme,  // System URI (e.g., "ms-settings:", "ms-settings:network", "https://...")
    FolderPath, // Directory path
};

[[nodiscard]] LaunchTargetKind ParseLaunchTargetKind(
    std::string_view type_str,
    LaunchTargetKind fallback = LaunchTargetKind::AutoDetect) noexcept;

enum class FolderViewSortField : uint8_t {
    Name = 0,
    Size,
    ItemType,
    DateModified,
    DateCreated,
};

struct LaunchRequest {
    std::wstring target;
    std::wstring arguments;
    std::wstring working_dir;
    LaunchTargetKind kind = LaunchTargetKind::AutoDetect;
    bool run_as_admin = false;
    int show_cmd = SW_SHOWNORMAL;
    FolderViewSortField folder_sort_field = FolderViewSortField::Name;
    bool folder_sort_ascending = true;
    HMONITOR target_monitor = nullptr;
    bool relocate_to_target_monitor = false;
};

struct LaunchOutcome {
    uint32_t process_id = 0;
    bool target_missing = false;
    std::wstring resolved_exe_path;
    std::wstring aumid;
};

class ProcessLauncher {
public:
    using LaunchCallback = std::function<void(const Result<LaunchOutcome>&)>;
    using UnassociatedFileCallback = std::function<void(const std::wstring& file_path)>;
    using WindowsDefenderUiCallback = std::function<void()>;
    using DiskImageMountResultCallback = std::function<void(
        const DiskImageMountResult& result,
        const std::wstring& image_path)>;

    static void SetUnassociatedFileCallback(UnassociatedFileCallback callback);
    static void SetWindowsDefenderUiCallback(WindowsDefenderUiCallback callback);
    static void SetDiskImageMountResultCallback(DiskImageMountResultCallback callback);

    // True when a disk image extension (.iso/.img/.vhd/.vhdx) uses the stock Windows
    // Disc Image association (or has no association), so double-click/Enter should mount it
    // natively instead of launching a third-party archiver (e.g. 7-Zip/WinRAR).
    [[nodiscard]] static bool ShouldMountDiskImageOnOpen(std::wstring_view ext_lower);

    // Expands "%ProgramFiles%", "%SystemRoot%", "%APPDATA%", etc.
    [[nodiscard]] static std::wstring ExpandEnvStrings(std::wstring_view input);

    // Resolves explicit working_dir, or defaults to the parent directory of expanded_target
    // to prevent games/portable apps from inheriting LiteShell.Host.exe's working directory.
    [[nodiscard]] static std::wstring ResolveWorkingDirectory(
        std::wstring_view expanded_target,
        std::wstring_view explicit_working_dir);

    // Checks whether a file/folder target exists on disk (returns true for URIs and UWP AUMIDs).
    [[nodiscard]] static bool TargetExists(
        std::wstring_view target,
        LaunchTargetKind kind = LaunchTargetKind::AutoDetect);

    // Synchronous execution (intended to be called from background worker thread).
    // Performs AllowSetForegroundWindow(pid) and closes process handles immediately.
    [[nodiscard]] static Result<LaunchOutcome> LaunchSync(const LaunchRequest& request);

    // Asynchronous execution on a detached background worker thread so slow disk I/O,
    // antivirus scanning, or UAC elevation never blocks the main UI thread.
    static void LaunchAsync(LaunchRequest request, LaunchCallback on_complete = nullptr);

    // Convenience wrappers (matching LiteLauncher ProcessHelper capabilities)
    static void LaunchUwpByAumidAsync(
        std::wstring aumid,
        std::wstring arguments = {},
        LaunchCallback on_complete = nullptr,
        HMONITOR target_monitor = nullptr);

    static void OpenUriAsync(
        std::wstring uri,
        LaunchCallback on_complete = nullptr,
        HMONITOR target_monitor = nullptr);

    static void MountDiskImageAsync(
        std::wstring image_path,
        HWND owner_hwnd = nullptr);

    static void RunAsAdminAsync(
        std::wstring file_path,
        std::wstring arguments = {},
        LaunchCallback on_complete = nullptr);

    static void OpenFileLocationAsync(std::wstring file_path);

    static void OpenProgramsAndFeaturesAsync();

    [[nodiscard]] static bool IsWin32AppUninstallable(std::wstring_view exe_path);

    [[nodiscard]] static bool IsUwpAppUninstallable(std::wstring_view aumid);

    static void UninstallUwpByAumidAsync(
        std::wstring aumid,
        std::function<void()> on_complete = nullptr);
};

} // namespace liteshell::os

namespace liteshell {
using os::LaunchOutcome;
using os::LaunchRequest;
using os::LaunchTargetKind;
using os::ParseLaunchTargetKind;
using os::ProcessLauncher;
} // namespace liteshell
