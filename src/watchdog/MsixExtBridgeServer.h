#pragma once

#include <windows.h>

namespace liteshell::watchdog {

// Lightweight Medium-IL background STA bridge inside LiteShell.Watchdog.exe.
// Strictly uses CLSCTX_LOCAL_SERVER so zero third-party DLLs are ever loaded into Watchdog;
// all MSIX PackagedCom IExplorerCommand extensions execute out-of-process in Windows dllhost.exe.
class MsixExtBridgeServer {
public:
    MsixExtBridgeServer() noexcept = default;
    ~MsixExtBridgeServer() noexcept { Stop(); }

    MsixExtBridgeServer(const MsixExtBridgeServer&) = delete;
    MsixExtBridgeServer& operator=(const MsixExtBridgeServer&) = delete;

    void Start() noexcept;
    void Stop() noexcept;

private:
    static DWORD WINAPI ThreadProc(LPVOID param) noexcept;
    void RunLoop() noexcept;

    HANDLE stop_event_{nullptr};
    HANDLE thread_{nullptr};
};

} // namespace liteshell::watchdog
