#pragma once

#include <atomic>
#include <windows.h>

namespace liteshell::watchdog {

// Lightweight Medium-IL (UIAccess=0) launch proxy inside LiteShell.Watchdog.exe.
// Executes non-elevated ShellExecuteExW / CreateProcessW requests on behalf of the
// UIAccess=1 LiteShell.Host.exe so launched user apps inherit a clean Medium-IL token
// (matching native explorer.exe) instead of TokenUIAccess=1 / ZBID_UIACCESS windows.
// Dynamically loads ole32.dll / shell32.dll to preserve Watchdog's zero-COM/Shell PE import rule.
class MediumLaunchBridgeServer {
public:
    MediumLaunchBridgeServer() noexcept = default;
    ~MediumLaunchBridgeServer() noexcept { Stop(); }

    MediumLaunchBridgeServer(const MediumLaunchBridgeServer&) = delete;
    MediumLaunchBridgeServer& operator=(const MediumLaunchBridgeServer&) = delete;

    void Start() noexcept;
    void Stop() noexcept;

    // Runs a single launch request piped via inherited stdin/stdout inside a short-lived
    // `LiteShell.Watchdog.exe --exec-detached` child process and exits so launched apps
    // & logon startup items have a terminated parent PID and are NOT grouped under
    // long-lived LiteShell in Windows Task Manager.
    static int RunDetachedLauncherFromStdHandles() noexcept;

private:
    static DWORD WINAPI AcceptThreadProc(LPVOID param) noexcept;
    void RunAcceptLoop() noexcept;

    HANDLE stop_event_{nullptr};
    HANDLE accept_thread_{nullptr};
    std::atomic<int> active_workers_{0};
};

} // namespace liteshell::watchdog
