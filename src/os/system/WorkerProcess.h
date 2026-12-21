#pragma once

#include "os/pch.h"
#include "common/WorkerProtocol.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::os {

// Manages a short-lived LiteShell.Worker.exe child process bound to a Win32 Job Object
// (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) with explicit handle inheritance
// (PROC_THREAD_ATTRIBUTE_HANDLE_LIST) and private binary IPC pipes isolated from stdio.
class WorkerProcess {
public:
    WorkerProcess() noexcept = default;
    ~WorkerProcess() noexcept;

    WorkerProcess(const WorkerProcess&) = delete;
    WorkerProcess& operator=(const WorkerProcess&) = delete;

    [[nodiscard]] static std::filesystem::path ResolveWorkerExecutablePath();

    // Launches LiteShell.Worker.exe with the requested mode switch (e.g. L"--ocr", L"--record",
    // L"--probe-ocr", L"--probe-encoders") and optional extra inheritable handle (e.g. anonymous
    // shared memory section passed as --shm=<handle>).
    [[nodiscard]] bool Launch(
        std::wstring_view mode_switch,
        HANDLE extra_inheritable_handle = nullptr,
        std::wstring_view extra_handle_arg_name = L"");

    [[nodiscard]] bool IsLaunched() const noexcept { return process_ != nullptr; }
    [[nodiscard]] HANDLE GetProcessHandle() const noexcept { return process_; }
    [[nodiscard]] HANDLE GetWritePipe() const noexcept { return host_write_pipe_; }
    [[nodiscard]] HANDLE GetReadPipe() const noexcept { return host_read_pipe_; }

    [[nodiscard]] bool SendFrame(
        worker::WorkerMessageType type,
        const void* payload = nullptr,
        size_t payload_bytes = 0) noexcept;

    [[nodiscard]] bool SendFrame(
        worker::WorkerMessageType type,
        const std::vector<uint8_t>& payload) noexcept;

    // Reads the next frame from the worker. Blocks until a frame arrives, the pipe breaks,
    // or CancelIoEx / Terminate() aborts it.
    [[nodiscard]] bool ReadFrame(
        worker::WorkerMessageType& out_type,
        std::vector<uint8_t>& out_payload);

    // Reads a single response frame with bounded wall-clock timeout and optional cancellation flag.
    // Terminates the worker if the timeout expires or cancel_flag becomes false.
    [[nodiscard]] bool ReadFrameWithTimeout(
        worker::WorkerMessageType& out_type,
        std::vector<uint8_t>& out_payload,
        uint32_t timeout_ms,
        const std::atomic<bool>* alive_flag = nullptr);

    void CloseWritePipe() noexcept;

    // Waits up to timeout_ms for graceful worker exit; terminates the Job Object on timeout
    // WITHOUT closing host_read_pipe_ so a concurrent reader thread can observe EOF and join safely.
    bool WaitForExitOrKill(uint32_t timeout_ms) noexcept;

    // Waits up to timeout_ms for graceful exit; if still alive, terminates the Job Object
    // and closes all handles. Returns true if the worker exited cleanly with exit code 0.
    bool WaitAndShutdown(uint32_t timeout_ms) noexcept;

    // Immediately kills the worker (and any child processes in its Job Object) and closes handles.
    void Terminate() noexcept;

private:
    [[nodiscard]] bool LaunchViaWatchdogBroker(
        std::wstring_view mode_switch,
        HANDLE extra_inheritable_handle,
        std::wstring_view extra_handle_arg_name);

    void CloseAllHandles() noexcept;

    HANDLE job_{nullptr};
    HANDLE process_{nullptr};
    HANDLE host_write_pipe_{nullptr};
    HANDLE host_read_pipe_{nullptr};
};

} // namespace liteshell::os
