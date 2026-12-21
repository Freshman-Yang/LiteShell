#pragma once

#include <atomic>
#include <mutex>
#include <windows.h>

namespace liteshell::watchdog {

// Medium-IL (UIAccess=0) worker launch broker inside LiteShell.Watchdog.exe.
// Spawns co-located LiteShell.Worker.exe on behalf of the supervised UIAccess=1
// LiteShell.Host.exe so worker processes never inherit TokenUIAccess=1 while
// preserving Host-owned KILL_ON_JOB_CLOSE Job Objects, explicit handle whitelisting,
// and anonymous pipe / read-only SHM IPC.
// Strictly uses kernel32 + advapi32 only (zero COM/Shell32/WinRT dependencies).
class MediumWorkerBrokerServer {
public:
    MediumWorkerBrokerServer() noexcept = default;
    ~MediumWorkerBrokerServer() noexcept { Stop(); }

    MediumWorkerBrokerServer(const MediumWorkerBrokerServer&) = delete;
    MediumWorkerBrokerServer& operator=(const MediumWorkerBrokerServer&) = delete;

    void Start() noexcept;
    void Stop() noexcept;
    void SetHostProcessId(DWORD host_pid) noexcept {
        expected_host_pid_.store(host_pid, std::memory_order_release);
    }

private:
    static DWORD WINAPI AcceptThreadProc(LPVOID param) noexcept;
    void RunAcceptLoop() noexcept;
    void HandleClientConnection(HANDLE pipe) noexcept;

    HANDLE stop_event_{nullptr};
    HANDLE accept_thread_{nullptr};
    std::atomic<DWORD> expected_host_pid_{0};
    std::atomic<int> active_workers_{0};
    std::mutex spawn_mutex_;
};

} // namespace liteshell::watchdog
