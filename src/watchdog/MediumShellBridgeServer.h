#pragma once

#include <atomic>
#include <windows.h>

namespace liteshell::watchdog {

// Medium-IL STA companion bridge inside LiteShell.Watchdog.exe:
// 1. Hosts Medium-IL CLSID_ShellWindows to intercept SHOpenFolderAndSelectItems and
//    redirect direct explorer.exe / CabinetWClass launches (sparing Control Panel & system CLSIDs).
// 2. Hosts a Medium-IL invisible OLE Drop Proxy window so Medium-IL applications
//    (WeChat, QQ, Chrome, Explorer, etc.) can drag-and-drop files & virtual streams
//    into UIAccess/High-IL LiteShell.Host.exe windows across Windows UIPI.
// Strictly dynamically loads ole32/oleaut32/shell32/dwmapi/ntdll via LoadLibraryExW
// to keep Watchdog's PE import table free of COM/Shell dependencies.
class MediumShellBridgeServer {
public:
    MediumShellBridgeServer() noexcept = default;
    ~MediumShellBridgeServer() noexcept { Stop(); }

    MediumShellBridgeServer(const MediumShellBridgeServer&) = delete;
    MediumShellBridgeServer& operator=(const MediumShellBridgeServer&) = delete;

    void Start() noexcept;
    void Stop() noexcept;
    void SetHostProcessId(DWORD host_pid) noexcept;

private:
    static DWORD WINAPI ThreadProc(LPVOID param) noexcept;
    void RunLoop() noexcept;

    HANDLE stop_event_{nullptr};
    HANDLE thread_{nullptr};
    DWORD thread_id_{0};
    std::atomic<DWORD> host_pid_{0};
    std::atomic<bool> host_needs_drop_proxy_{false};
};

} // namespace liteshell::watchdog
