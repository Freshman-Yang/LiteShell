#pragma once

#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::watchdog {

// ============================================================================
// 7.1.4 Built-In CLI Management & Emergency Escape Hatch
// (--install / --uninstall / --restore-explorer)
// ============================================================================

struct SessionShellWindowSnapshot {
    std::vector<HWND> foreign_tray_windows;
    std::vector<HWND> foreign_progman_windows;
    std::vector<DWORD> foreign_explorer_pids;
    HWND shell_window{nullptr};
    DWORD shell_window_pid{0};
    bool has_foreign_shell_window{false};

    [[nodiscard]] bool HasAnyForeignExplorerShell() const noexcept {
        return !foreign_tray_windows.empty() ||
               !foreign_progman_windows.empty() ||
               has_foreign_shell_window;
    }
};

class ShellInstaller {
public:
    static inline constexpr uint32_t kHostLaunchMaxAttempts = 8;

    // Pure Win32 command-line tokenizer (zero static import on shell32.dll).
    [[nodiscard]] static std::vector<std::wstring> SplitCommandLineArgs(const wchar_t* cmd_line);

    // Registry command-string formatting & ownership detection helpers.
    [[nodiscard]] static std::wstring FormatWinlogonShellCommand(
        const std::filesystem::path& watchdog_exe_path);
    [[nodiscard]] static std::wstring FormatDirectoryOpenVerbCommand(
        const std::filesystem::path& host_exe_path);
    [[nodiscard]] static bool IsLiteShellManagedShellValue(std::wstring_view reg_value) noexcept;

    // Root-parameterized registry installation & cleanup helpers (used by InstallShell and unit tests).
    [[nodiscard]] static bool InstallShellToRegistryRoot(
        HKEY user_root,
        const wchar_t* winlogon_subkey,
        const wchar_t* classes_root_subkey,
        const std::filesystem::path& watchdog_exe,
        const std::filesystem::path& host_exe,
        std::wstring* out_error_message = nullptr) noexcept;

    static void ClearManagedShellFromRegistryRoot(
        HKEY user_root,
        const wchar_t* winlogon_subkey,
        const wchar_t* classes_root_subkey) noexcept;

    // Best-effort update of HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon\AutoRestartShell
    // (0 when LiteShell is installed so winlogon never auto-respawns explorer.exe; 1 on restore).
    static bool SetWinlogonAutoRestartShell(bool enabled) noexcept;
    [[nodiscard]] static bool IsWinlogonAutoRestartShellSuppressed() noexcept;

    // Best-effort registration/cleanup of HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon\ShellPrograms
    // HandlesShellDesktopSwitchEvent = 1 so userinit.exe does not prematurely signal ShellDesktopSwitchEvent
    // before LiteShell.Host.exe has painted the desktop wallpaper (preventing cold-boot #141414 black flash).
    static bool SetWinlogonShellDesktopSwitchHandling(
        bool enabled,
        const std::filesystem::path& watchdog_exe = {}) noexcept;
    [[nodiscard]] static bool IsWinlogonShellDesktopSwitchRegistered(
        const std::filesystem::path& watchdog_exe = {}) noexcept;

    // Validates co-located LiteShell.Host.exe, sets HKCU Winlogon\Shell to
    // LiteShell.Watchdog.exe, registers Directory / Drive open verb delegation
    // (unless defer_directory_verbs is true for cross-shell Explorer -> LiteShell staging,
    // in which case any stale managed verbs are cleared until Watchdog starts at next logon),
    // disables HKLM AutoRestartShell when elevated, and optionally dismisses Explorer.
    [[nodiscard]] static bool InstallShell(
        std::wstring* out_error_message = nullptr,
        bool dismiss_running_explorer = false,
        bool defer_directory_verbs = false) noexcept;

    // One-click safe escape hatch (--uninstall / --restore-explorer):
    // Cleans up HKCU Winlogon\Shell and Directory/Drive verb overrides, restores AutoRestartShell=1
    // when elevated, restores monitor work areas, terminates running LiteShell, and launches explorer.exe.
    [[nodiscard]] static bool UninstallOrRestoreExplorer(bool launch_explorer = true) noexcept;

    // Non-destructive inspection of top-level windows & foreign Explorer shell ownership in this session.
    [[nodiscard]] static std::vector<HWND> CollectSessionWindowsByClass(
        const wchar_t* class_name,
        uint32_t session_id,
        DWORD exclude_pid_a = 0,
        DWORD exclude_pid_b = 0) noexcept;

    [[nodiscard]] static SessionShellWindowSnapshot InspectSessionShellWindows(
        DWORD exclude_pid_a = 0,
        DWORD exclude_pid_b = 0) noexcept;

    // Gracefully exits any foreign Explorer desktop/taskbar shell in the current session by posting
    // official clean-exit message 0x05B4 (WM_USER+436) to Shell_TrayWnd (plus WM_CLOSE fallback),
    // waiting up to timeout_ms for Progman & GetShellWindow() teardown, and terminating any hung
    // shell explorer.exe process (exit code 0) so SetShellWindow succeeds cleanly.
    static bool GracefullyDismissExplorerShell(
        uint32_t timeout_ms = 2500,
        DWORD exclude_host_pid = 0) noexcept;

    // Deterministic backoff schedules for early-boot AIS UIAccess launch retries and crash restarts.
    [[nodiscard]] static uint32_t ComputeLaunchRetryBackoffMs(uint32_t attempt_index) noexcept;
    [[nodiscard]] static uint32_t ComputeCrashRestartBackoffMs(size_t crash_count_in_window) noexcept;

    // Clears HKCU Winlogon\Shell if it points to LiteShell (used on permanent escape Ctrl+Alt+Shift+E).
    static void ClearWinlogonShellIfManaged() noexcept;

    // Re-establishes Directory and Drive open verbs when Watchdog starts as the active
    // HKCU Winlogon\Shell (recovers verbs cleared during a prior session-only crash fallback).
    static void EnsureDirectoryVerbsIfActiveWinlogonShell() noexcept;

    // Restores Directory and Drive registry verbs to Windows Explorer defaults
    // (invoked during Watchdog circuit-breaker fallback before launching explorer.exe).
    static void RestoreDirectoryVerbsOnly() noexcept;

    // Applies Win10 compatibility fallback (NoTsf3Override* = 1) ONLY for enabled Win11 Microsoft IMEs,
    // snapshotting original state under HKCU\Software\LiteShell\ImeCompat; restores on exit/uninstall.
    static void ApplyWin11ImeCompatibilityFallback() noexcept;
    static void RestoreManagedWin11ImeSettings() noexcept;

    // Restores full monitor bounds as work areas across all connected displays.
    static void RestoreDefaultMonitorWorkAreas() noexcept;

    // Creates (on Ctrl+Alt+Shift+E fallback to Explorer) or removes (on entering LiteShell)
    // the managed Desktop\LiteShell.lnk (--switch-to-liteshell) via dynamic COM/Shell32 loading.
    static void EnsureDesktopSwitchShortcut() noexcept;
    static void RemoveDesktopSwitchShortcutIfManaged() noexcept;

    // Terminates any running instances of LiteShell.Host.exe (and optionally other Watchdog instances).
    static void TerminateRunningLiteShellProcesses(bool include_other_watchdogs = false) noexcept;

    // Sends an IPC CLI command (e.g. L"LiteShell.Host.exe --exit") to running Host.exe in this session.
    [[nodiscard]] static bool SendHostIpcCommand(const wchar_t* command_str) noexcept;

    // Force-terminates a target PID via TerminateProcess, falling back to taskkill.exe /F /PID if needed.
    static void ForceTerminateProcessByPid(DWORD pid, UINT exit_code = 0) noexcept;

    // Waits until Shell_TrayWnd and GetShellWindow() no longer belong to a non-Explorer process.
    static void WaitForLiteShellWindowsTeardown(uint32_t timeout_ms = 2000) noexcept;

    // Launches system native %SystemRoot%\explorer.exe as the interactive desktop/taskbar shell.
    [[nodiscard]] static bool LaunchSystemExplorer(
        bool preserve_winlogon_after_start = false) noexcept;

    // Session & same-user security descriptor helpers (pure kernel32 + advapi32).
    [[nodiscard]] static uint32_t GetCurrentSessionId() noexcept;
    [[nodiscard]] static bool BuildSameUserSecurityDescriptor(
        PSECURITY_DESCRIPTOR* out_sd,
        bool include_medium_il_label = true) noexcept;

    // Path resolution helpers (zero-dependency implementation for Watchdog).
    [[nodiscard]] static std::filesystem::path GetCurrentExecutablePath() noexcept;
    [[nodiscard]] static std::filesystem::path GetCurrentExecutableDirectory() noexcept;
    [[nodiscard]] static std::filesystem::path GetCoLocatedHostExecutablePath() noexcept;
    [[nodiscard]] static std::filesystem::path ResolveConfigRootDirectory() noexcept;
    [[nodiscard]] static std::filesystem::path ResolveLocalStateRootDirectory() noexcept;
    [[nodiscard]] static std::filesystem::path ResolveDataRootDirectory() noexcept;
};

} // namespace liteshell::watchdog
