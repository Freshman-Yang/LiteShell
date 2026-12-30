#pragma once

#include <basetsd.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace liteshell {

// ============================================================================
// 7.2.1 (1) Inter-Process Kernel Objects, IPC Pipes, Window Classes & Magic Numbers
// ============================================================================

// Watchdog.exe session-scoped single-instance mutex name.
inline constexpr wchar_t kWatchdogMutexName[] = L"Local\\LiteShell_Watchdog_SingleInstance_Mutex";

// Host.exe single-instance mutex name.
inline constexpr wchar_t kHostMutexName[] = L"Local\\LiteShell_Host_SingleInstance_Mutex";

// Base named pipe prefix for secondary Host.exe invocations (e.g., folder open, /select,<path>).
// Runtime instances append "_S<SessionId>" to isolate Terminal Services / RDP /
// Fast-User-Switching sessions in the global \Device\NamedPipe\ namespace.
inline constexpr wchar_t kHostIpcPipeName[] = L"\\\\.\\pipe\\LiteShell_Host_CommandPipe";

[[nodiscard]] inline std::wstring BuildSessionHostIpcPipeName(uint32_t session_id) {
    std::wstring name(kHostIpcPipeName);
    name += L"_S";
    name += std::to_wstring(session_id);
    return name;
}

// Session-scoped named pipe hosted by Medium-IL LiteShell.Watchdog.exe to broker
// out-of-proc (CLSCTX_LOCAL_SERVER) MSIX PackagedCom IExplorerCommand calls for UIAccess Host.
inline constexpr wchar_t kWatchdogExtBridgePipeName[] =
    L"\\\\.\\pipe\\LiteShell_Watchdog_ExtBridge";

[[nodiscard]] inline std::wstring BuildSessionWatchdogExtBridgePipeName(uint32_t session_id) {
    std::wstring name(kWatchdogExtBridgePipeName);
    name += L"_S";
    name += std::to_wstring(session_id);
    return name;
}

// Session-scoped named pipe hosted by Medium-IL LiteShell.Watchdog.exe so UIAccess Host
// (which stays at MediumPlus Mandatory Label) can hand off a strictly restricted process
// handle (PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION) for
// emergency force-termination of a hung Host without exposing Host to Medium-IL injection.
inline constexpr wchar_t kWatchdogHostControlPipeName[] =
    L"\\\\.\\pipe\\LiteShell_Watchdog_HostControl";

[[nodiscard]] inline std::wstring BuildSessionWatchdogHostControlPipeName(uint32_t session_id) {
    std::wstring name(kWatchdogHostControlPipeName);
    name += L"_S";
    name += std::to_wstring(session_id);
    return name;
}

inline constexpr uint32_t kWatchdogHostControlMagic = 0x4C534843u; // "LSHC"
inline constexpr uint32_t kWatchdogHostControlVersion = 1u;

struct WatchdogHostControlHandoffMessage {
    uint32_t magic;
    uint32_t version;
    uint32_t host_pid;
    uint32_t reserved;
    uint64_t handle_value;
};

struct WatchdogHostControlHandoffAck {
    uint32_t magic;
    uint32_t version;
    uint32_t accepted;
    uint32_t reserved;
};

// IPC safety limits (max UTF-16 characters per message & max concurrent pipe server instances).
inline constexpr size_t kMaxIpcCommandChars = 4096;
inline constexpr uint32_t kMaxIpcPipeInstances = 8;

// Auto-reset event signaled every 2000ms by Host.exe main UI thread for Watchdog liveness probing.
inline constexpr wchar_t kHeartbeatEventName[] = L"Local\\LiteShell_Host_Heartbeat_Event";

// Auto-reset event signaled by Host.exe when config.toml updates log_level so Watchdog hot-syncs.
inline constexpr wchar_t kLogLevelSyncEventName[] = L"Local\\LiteShell_LogLevel_Sync_Event";

// Manual-reset event signaled by Host.exe right before an intentional CleanExit (WM_ENDSESSION / --exit)
// so Watchdog can distinguish planned shutdown from external TerminateProcess(h, 0).
inline constexpr wchar_t kCleanExitAckEventName[] = L"Local\\LiteShell_Host_CleanExit_Ack_Event";

// Global input injection signature ("LSHL_INP") written into KEYBDINPUT::dwExtraInfo
// when InputHookThread injects dummy 0xFF key or Clipboard injects Ctrl+V, preventing WH_KEYBOARD_LL self-loop.
inline constexpr ULONG_PTR kInputInjectionSignature = static_cast<ULONG_PTR>(0x4C53484C5F494E50ULL);

#ifndef LITESHELL_INPUT_SIGNATURE
#define LITESHELL_INPUT_SIGNATURE (::liteshell::kInputInjectionSignature)
#endif

// 3.1 Desktop host top-level window class name (always locked at bottom Z-order).
inline constexpr wchar_t kDesktopWindowClass[] = L"LiteShell_DesktopHostWnd";

// 3.1 Virtual-screen desktop shell proxy window class name (multi-monitor GetShellWindow() for consent.exe).
inline constexpr wchar_t kDesktopShellWindowClass[] = L"LiteShell_DesktopShellWnd";

// 3.2 Primary monitor taskbar system-spoofed window class name.
inline constexpr wchar_t kSystemTrayWindowClass[] = L"Shell_TrayWnd";

// 3.2 Secondary monitor taskbar window class name.
inline constexpr wchar_t kSecondaryTaskbarWindowClass[] = L"LiteShell_SecondaryTrayWnd";

// 3.2 Internal child anchor window class name mapping the right-side notification area geometry.
inline constexpr wchar_t kTrayNotifyWindowClass[] = L"TrayNotifyWnd";

// ============================================================================
// Watchdog & Heartbeat Timing Contracts
// ============================================================================

inline constexpr uint32_t kHeartbeatIntervalMs = 2000;
inline constexpr uint32_t kHeartbeatTimeoutMs = 6000;
inline constexpr uint32_t kWatchdogCrashWindowMs = 10000;
inline constexpr uint32_t kWatchdogMaxCrashCount = 3;
inline constexpr size_t kMaxRetainedMiniDumps = 10;
inline constexpr uint64_t kMaxRecoveryLogBytes = 1024ULL * 1024ULL; // 1 MB (legacy alias)
inline constexpr uint64_t kMaxHostLogBytes = 1024ULL * 1024ULL;     // 1 MB (+ 1 MB .old)
inline constexpr uint64_t kMaxWatchdogLogBytes = 512ULL * 1024ULL;  // 512 KB (+ 512 KB .old)
inline constexpr uint64_t kMaxWorkerLogBytes = 2ULL * 1024ULL * 1024ULL; // 2 MB (+ 2 MB .old)

// ============================================================================
// Command-Line Switch Constants
// ============================================================================

inline constexpr wchar_t kArgSelectPrefix[] = L"/select";
inline constexpr wchar_t kArgInstall[] = L"--install";
inline constexpr wchar_t kArgUninstall[] = L"--uninstall";
inline constexpr wchar_t kArgRestoreExplorer[] = L"--restore-explorer";
inline constexpr wchar_t kArgNoLaunch[] = L"--no-launch";
inline constexpr wchar_t kArgSwitchToLiteShell[] = L"--switch-to-liteshell";
inline constexpr wchar_t kArgRepairWinlogonHklm[] = L"--repair-winlogon-hklm";

// ============================================================================
// Startup Execution Pipeline Volatile Session Keys
// ============================================================================

inline constexpr wchar_t kLiteShellParentSubKey[] = L"Software\\LiteShell";
inline constexpr wchar_t kLiteShellImeCompatSubKey[] = L"Software\\LiteShell\\ImeCompat";
inline constexpr wchar_t kLiteShellVolatileLeafName[] = L"VolatileSession";
inline constexpr wchar_t kLiteShellVolatileSessionSubKey[] =
    L"Software\\LiteShell\\VolatileSession";
inline constexpr wchar_t kLiteShellStartupAuthLuidValue[] = L"StartupRunAuthLuid";
inline constexpr wchar_t kExplorerSessionInfoSubKeyPrefix[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SessionInfo";
inline constexpr wchar_t kExplorerStartupHasBeenRunSubKeyName[] = L"StartupHasBeenRun";

// ============================================================================
// Path & Configuration File Name Constants (7.3)
// ============================================================================

inline constexpr wchar_t kPortableFlagFileName[] = L"portable.flag";
inline constexpr wchar_t kAppDataDirName[] = L"LiteShell";

inline constexpr wchar_t kConfigSubDirName[] = L"config";
inline constexpr wchar_t kStateSubDirName[] = L"state";
inline constexpr wchar_t kCacheSubDirName[] = L"cache";
inline constexpr wchar_t kIconsCacheSubDirName[] = L"cache\\icons";
inline constexpr wchar_t kLogsSubDirName[] = L"logs";
inline constexpr wchar_t kDumpsSubDirName[] = L"logs\\dumps";
inline constexpr wchar_t kHostLogFileName[] = L"host.log";
inline constexpr wchar_t kWatchdogLogFileName[] = L"watchdog.log";
inline constexpr wchar_t kWorkerLogFileName[] = L"worker.log";

inline constexpr wchar_t kConfigTomlFileName[] = L"config.toml";
inline constexpr wchar_t kThemeTomlFileName[] = L"theme.toml";
inline constexpr wchar_t kPinnedTomlFileName[] = L"pinned.toml";
inline constexpr wchar_t kHotkeysTomlFileName[] = L"hotkeys.toml";
inline constexpr wchar_t kDesktopStateTomlFileName[] = L"desktop_state.toml";
inline constexpr wchar_t kFileMgrStateTomlFileName[] = L"filemgr_state.toml";

inline constexpr wchar_t kHostExecutableName[] = L"LiteShell.Host.exe";
inline constexpr wchar_t kWatchdogExecutableName[] = L"LiteShell.Watchdog.exe";
inline constexpr wchar_t kFileManagerAumid[] = L"LiteShell.FileManager";
inline constexpr wchar_t kSettingsAumid[] = L"LiteShell.Settings";
inline constexpr wchar_t kSettingsTargetUri[] = L"internal://settings";
inline constexpr wchar_t kNativeSettingsAppsFolderPath[] =
    L"shell:AppsFolder\\windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel";
inline constexpr const wchar_t* kControlPanelAumid = L"Microsoft.Windows.ControlPanel";

[[nodiscard]] inline constexpr bool EqualsCaseInsensitiveAsciiW(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca - L'A' + L'a');
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb - L'A' + L'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline constexpr bool IsControlPanelAumid(std::wstring_view aumid) noexcept {
    return EqualsCaseInsensitiveAsciiW(aumid, kControlPanelAumid);
}

namespace constants {
using ::liteshell::BuildSessionHostIpcPipeName;
using ::liteshell::kCleanExitAckEventName;
using ::liteshell::kDesktopShellWindowClass;
using ::liteshell::kDesktopWindowClass;
using ::liteshell::kExplorerSessionInfoSubKeyPrefix;
using ::liteshell::kExplorerStartupHasBeenRunSubKeyName;
using ::liteshell::kHeartbeatEventName;
using ::liteshell::kHeartbeatIntervalMs;
using ::liteshell::kHeartbeatTimeoutMs;
using ::liteshell::kHostIpcPipeName;
using ::liteshell::kHostMutexName;
using ::liteshell::kInputInjectionSignature;
using ::liteshell::kLiteShellImeCompatSubKey;
using ::liteshell::kLiteShellParentSubKey;
using ::liteshell::kLiteShellStartupAuthLuidValue;
using ::liteshell::kLiteShellVolatileLeafName;
using ::liteshell::kLiteShellVolatileSessionSubKey;
using ::liteshell::kLogLevelSyncEventName;
using ::liteshell::kMaxIpcCommandChars;
using ::liteshell::kMaxIpcPipeInstances;
using ::liteshell::kMaxRecoveryLogBytes;
using ::liteshell::kMaxRetainedMiniDumps;
using ::liteshell::kMaxWorkerLogBytes;
using ::liteshell::kWorkerLogFileName;
using ::liteshell::kSecondaryTaskbarWindowClass;
using ::liteshell::kSystemTrayWindowClass;
using ::liteshell::kTrayNotifyWindowClass;
using ::liteshell::kWatchdogCrashWindowMs;
using ::liteshell::kWatchdogMaxCrashCount;
using ::liteshell::kWatchdogMutexName;
} // namespace constants

} // namespace liteshell
