#include "watchdog/MediumWorkerBrokerServer.h"

#include "common/Logger.h"
#include "common/WorkerProtocol.h"
#include "watchdog/ShellInstaller.h"

#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <thread>
#include <vector>

namespace liteshell::watchdog {

namespace {

inline constexpr int kMaxConcurrentWorkerBrokers = 8;

[[nodiscard]] bool PipeOverlappedIoAll(
    HANDLE pipe,
    HANDLE io_event,
    HANDLE stop_event,
    bool is_write,
    void* buf,
    DWORD total_bytes,
    DWORD timeout_ms) noexcept {
    auto* ptr = static_cast<uint8_t*>(buf);
    DWORD done = 0;
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;

    while (done < total_bytes) {
        if (stop_event != nullptr && ::WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0) {
            return false;
        }
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            return false;
        }
        const DWORD remaining_ms = static_cast<DWORD>(deadline - now);

        (void)::ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;

        DWORD chunk = 0;
        const BOOL ok = is_write
            ? ::WriteFile(pipe, ptr + done, total_bytes - done, nullptr, &ov)
            : ::ReadFile(pipe, ptr + done, total_bytes - done, nullptr, &ov);

        if (ok == FALSE) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            DWORD wr = WAIT_FAILED;
            if (stop_event != nullptr) {
                const HANDLE wait_handles[2] = {stop_event, io_event};
                wr = ::WaitForMultipleObjects(2, wait_handles, FALSE, remaining_ms);
            } else {
                wr = ::WaitForSingleObject(io_event, remaining_ms);
            }
            const DWORD io_signaled = (stop_event != nullptr) ? (WAIT_OBJECT_0 + 1) : WAIT_OBJECT_0;
            if (wr != io_signaled) {
                (void)::CancelIoEx(pipe, &ov);
                DWORD dummy = 0;
                (void)::GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                return false;
            }
        }
        if (::GetOverlappedResult(pipe, &ov, &chunk, FALSE) == FALSE || chunk == 0) {
            return false;
        }
        done += chunk;
    }
    return true;
}

[[nodiscard]] HANDLE CreateInheritableNullHandle() noexcept {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return ::CreateFileW(
        L"NUL",
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
}

[[nodiscard]] std::filesystem::path ResolveCoLocatedWorkerExecutable() noexcept {
    wchar_t exe_path[MAX_PATH * 4]{};
    const DWORD len = ::GetModuleFileNameW(
        nullptr,
        exe_path,
        static_cast<DWORD>(std::size(exe_path)));
    if (len == 0 || len >= std::size(exe_path)) {
        return {};
    }
    return std::filesystem::path(exe_path).parent_path() / L"LiteShell.Worker.exe";
}

} // namespace

void MediumWorkerBrokerServer::Start() noexcept {
    if (accept_thread_ != nullptr) {
        return;
    }
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_ == nullptr) {
        return;
    }
    DWORD tid = 0;
    accept_thread_ = ::CreateThread(
        nullptr,
        0,
        &MediumWorkerBrokerServer::AcceptThreadProc,
        this,
        0,
        &tid);
    if (accept_thread_ == nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void MediumWorkerBrokerServer::Stop() noexcept {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (accept_thread_ != nullptr) {
        (void)::WaitForSingleObject(accept_thread_, INFINITE);
        ::CloseHandle(accept_thread_);
        accept_thread_ = nullptr;
    }
    // In-flight broker threads observe stop_event_ in PipeOverlappedIoAll and drain promptly.
    while (active_workers_.load(std::memory_order_acquire) > 0) {
        ::Sleep(10);
    }
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

DWORD WINAPI MediumWorkerBrokerServer::AcceptThreadProc(LPVOID param) noexcept {
    if (auto* self = static_cast<MediumWorkerBrokerServer*>(param)) {
        self->RunAcceptLoop();
    }
    return 0;
}

void MediumWorkerBrokerServer::RunAcceptLoop() noexcept {
    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const std::wstring pipe_name =
        liteshell::worker::BuildSessionWorkerBrokerPipeName(static_cast<uint32_t>(session_id));

    HANDLE connect_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (connect_event == nullptr) {
        return;
    }

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ShellInstaller::BuildSameUserSecurityDescriptor(&sd, /*include_medium_il_label=*/true) ||
        sd == nullptr) {
        LS_LOG_ERROR("WorkerBroker", "Failed to build same-user security descriptor; broker disabled");
        ::CloseHandle(connect_event);
        return;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    auto create_pipe_instance = [&](bool first_instance) noexcept -> HANDLE {
        const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
            (first_instance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0u);
        return ::CreateNamedPipeW(
            pipe_name.c_str(),
            open_mode,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            static_cast<DWORD>(kMaxConcurrentWorkerBrokers + 1),
            256,
            256,
            0,
            &sa);
    };

    HANDLE listen_pipe = INVALID_HANDLE_VALUE;
    bool need_first_instance = true;

    while (::WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        if (listen_pipe == INVALID_HANDLE_VALUE) {
            listen_pipe = create_pipe_instance(need_first_instance);
            if (listen_pipe == INVALID_HANDLE_VALUE) {
                LS_LOG_ERROR(
                    "WorkerBroker",
                    "CreateNamedPipeW failed (first={}, err={})",
                    need_first_instance,
                    static_cast<unsigned long>(::GetLastError()));
                (void)::WaitForSingleObject(stop_event_, 200u);
                continue;
            }
            need_first_instance = false;
        }

        (void)::ResetEvent(connect_event);
        OVERLAPPED ov{};
        ov.hEvent = connect_event;

        bool connected = false;
        if (::ConnectNamedPipe(listen_pipe, &ov) != FALSE) {
            connected = true;
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                const HANDLE wait_handles[2] = {stop_event_, connect_event};
                const DWORD wr = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0 + 1) {
                    DWORD transferred = 0;
                    if (::GetOverlappedResult(listen_pipe, &ov, &transferred, FALSE) != FALSE) {
                        connected = true;
                    }
                } else {
                    (void)::CancelIoEx(listen_pipe, &ov);
                    DWORD transferred = 0;
                    (void)::GetOverlappedResult(listen_pipe, &ov, &transferred, TRUE);
                    ::CloseHandle(listen_pipe);
                    listen_pipe = INVALID_HANDLE_VALUE;
                    break;
                }
            }
        }

        if (!connected) {
            ::CloseHandle(listen_pipe);
            listen_pipe = INVALID_HANDLE_VALUE;
            continue;
        }

        // Pre-create the next listening instance before dispatching accepted_pipe so at least one
        // Watchdog-owned pipe instance stays open (prevents transient ERROR_FILE_NOT_FOUND gaps).
        HANDLE accepted_pipe = listen_pipe;
        listen_pipe = create_pipe_instance(false);

        if (active_workers_.load(std::memory_order_acquire) < kMaxConcurrentWorkerBrokers) {
            active_workers_.fetch_add(1, std::memory_order_acq_rel);
            try {
                std::thread([this, accepted_pipe]() noexcept {
                    HandleClientConnection(accepted_pipe);
                    active_workers_.fetch_sub(1, std::memory_order_acq_rel);
                }).detach();
            } catch (...) {
                active_workers_.fetch_sub(1, std::memory_order_acq_rel);
                (void)::DisconnectNamedPipe(accepted_pipe);
                ::CloseHandle(accepted_pipe);
            }
        } else {
            (void)::DisconnectNamedPipe(accepted_pipe);
            ::CloseHandle(accepted_pipe);
        }
    }

    if (listen_pipe != INVALID_HANDLE_VALUE) {
        ::CloseHandle(listen_pipe);
    }
    ::LocalFree(sd);
    ::CloseHandle(connect_event);
}

void MediumWorkerBrokerServer::HandleClientConnection(HANDLE pipe) noexcept {
    using namespace liteshell::worker;

    // Authenticate strictly against the exact supervised LiteShell.Host.exe PID
    // before reading any payload or touching any handle values.
    const DWORD expected_pid = expected_host_pid_.load(std::memory_order_acquire);
    DWORD client_pid = 0;
    if (expected_pid == 0 ||
        ::GetNamedPipeClientProcessId(pipe, &client_pid) == FALSE ||
        client_pid != expected_pid) {
        (void)::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    HANDLE io_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_ev == nullptr) {
        (void)::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    // Signal Ready only after authenticating the supervised Host so Host never duplicates
    // pipe/SHM handles into Watchdog before Watchdog is ready to receive and own them.
    WorkerBrokerReady ready{};
    if (!PipeOverlappedIoAll(
            pipe, io_ev, stop_event_, true, &ready, static_cast<DWORD>(sizeof(ready)), 2000u)) {
        ::CloseHandle(io_ev);
        (void)::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    WorkerBrokerLaunchRequest req{};
    if (!PipeOverlappedIoAll(
            pipe, io_ev, stop_event_, false, &req, static_cast<DWORD>(sizeof(req)), 2000u) ||
        req.magic != kWorkerBrokerMagic ||
        req.version != kWorkerBrokerVersion) {
        ::CloseHandle(io_ev);
        (void)::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    // Verified supervised Host has transferred ownership of these duplicated handles into Watchdog.
    HANDLE in_pipe = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.in_pipe_handle));
    HANDLE out_pipe = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.out_pipe_handle));
    const bool flags_valid = ((req.flags & ~kWorkerBrokerFlagHasShm) == 0);
    const bool has_shm = ((req.flags & kWorkerBrokerFlagHasShm) != 0);
    HANDLE shm_handle = has_shm
        ? reinterpret_cast<HANDLE>(static_cast<uintptr_t>(req.shm_handle))
        : nullptr;

    auto close_transferred_handles = [&]() noexcept {
        HANDLE closed[3]{};
        int count = 0;
        auto close_once = [&](HANDLE& h) noexcept {
            if (h == nullptr || h == INVALID_HANDLE_VALUE) {
                h = nullptr;
                return;
            }
            for (int i = 0; i < count; ++i) {
                if (closed[i] == h) {
                    h = nullptr;
                    return;
                }
            }
            closed[count++] = h;
            ::CloseHandle(h);
            h = nullptr;
        };
        close_once(in_pipe);
        close_once(out_pipe);
        close_once(shm_handle);
    };

    WorkerBrokerLaunchResponse resp{};
    resp.magic = kWorkerBrokerMagic;
    resp.version = kWorkerBrokerVersion;
    resp.succeeded = 0;
    resp.win32_error = ERROR_INVALID_PARAMETER;
    resp.worker_pid = 0;

    const auto mode = static_cast<WorkerLaunchMode>(req.mode);
    const wchar_t* mode_switch = WorkerLaunchModeToSwitch(mode);
    const bool handles_distinct =
        in_pipe != out_pipe &&
        (!has_shm || (shm_handle != in_pipe && shm_handle != out_pipe));
    const bool shm_valid = !has_shm || (mode == WorkerLaunchMode::Ocr &&
                                        shm_handle != nullptr &&
                                        shm_handle != INVALID_HANDLE_VALUE);
    const bool pipes_valid =
        in_pipe != nullptr && in_pipe != INVALID_HANDLE_VALUE &&
        out_pipe != nullptr && out_pipe != INVALID_HANDLE_VALUE &&
        ::GetFileType(in_pipe) == FILE_TYPE_PIPE &&
        ::GetFileType(out_pipe) == FILE_TYPE_PIPE;

    const std::filesystem::path worker_exe = ResolveCoLocatedWorkerExecutable();
    std::error_code ec;
    const bool worker_exists =
        !worker_exe.empty() && std::filesystem::is_regular_file(worker_exe, ec);

    PROCESS_INFORMATION pi{};
    bool created_worker = false;

    if (flags_valid && mode_switch != nullptr && handles_distinct && pipes_valid && shm_valid && worker_exists) {
        wchar_t sys_dir[MAX_PATH]{};
        const UINT sys_len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
        const wchar_t* cwd = (sys_len > 0 && sys_len < std::size(sys_dir)) ? sys_dir : nullptr;

        try {
            std::scoped_lock spawn_lock(spawn_mutex_);

            HANDLE nul_handle = CreateInheritableNullHandle();
            (void)::SetHandleInformation(in_pipe, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            (void)::SetHandleInformation(out_pipe, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

            std::vector<HANDLE> inherit_list;
            inherit_list.reserve(4);
            inherit_list.push_back(in_pipe);
            inherit_list.push_back(out_pipe);
            if (nul_handle != nullptr && nul_handle != INVALID_HANDLE_VALUE) {
                inherit_list.push_back(nul_handle);
            }
            if (shm_handle != nullptr) {
                (void)::SetHandleInformation(shm_handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
                inherit_list.push_back(shm_handle);
            }

            SIZE_T attr_size = 0;
            (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
            std::vector<uint8_t> attr_buf(attr_size);
            auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
            bool attr_initialized = false;
            bool attr_ok = false;
            if (attr_size > 0 &&
                ::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) != FALSE) {
                attr_initialized = true;
                if (::UpdateProcThreadAttribute(
                        attr_list,
                        0,
                        PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                        inherit_list.data(),
                        inherit_list.size() * sizeof(HANDLE),
                        nullptr,
                        nullptr) != FALSE) {
                    attr_ok = true;
                }
            }

            if (attr_ok) {
                const uint64_t in_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(in_pipe));
                const uint64_t out_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_pipe));
                std::wstring cmd = std::format(
                    L"\"{}\" {} --in-pipe={} --out-pipe={}",
                    worker_exe.wstring(),
                    mode_switch,
                    in_val,
                    out_val);
                if (shm_handle != nullptr) {
                    const uint64_t shm_val =
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shm_handle));
                    cmd += std::format(L" --shm={}", shm_val);
                }

                STARTUPINFOEXW siex{};
                siex.StartupInfo.cb = sizeof(siex);
                siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
                siex.StartupInfo.hStdInput =
                    (nul_handle != INVALID_HANDLE_VALUE) ? nul_handle : nullptr;
                siex.StartupInfo.hStdOutput =
                    (nul_handle != INVALID_HANDLE_VALUE) ? nul_handle : nullptr;
                siex.StartupInfo.hStdError =
                    (nul_handle != INVALID_HANDLE_VALUE) ? nul_handle : nullptr;
                siex.lpAttributeList = attr_list;

                const DWORD base_flags =
                    CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
                std::wstring cmd_try = cmd;
                BOOL ok = ::CreateProcessW(
                    worker_exe.c_str(),
                    cmd_try.data(),
                    nullptr,
                    nullptr,
                    TRUE,
                    base_flags | CREATE_BREAKAWAY_FROM_JOB,
                    nullptr,
                    cwd,
                    &siex.StartupInfo,
                    &pi);
                if (ok == FALSE && ::GetLastError() == ERROR_ACCESS_DENIED) {
                    std::wstring cmd_fallback = cmd;
                    ok = ::CreateProcessW(
                        worker_exe.c_str(),
                        cmd_fallback.data(),
                        nullptr,
                        nullptr,
                        TRUE,
                        base_flags,
                        nullptr,
                        cwd,
                        &siex.StartupInfo,
                        &pi);
                }

                if (ok != FALSE) {
                    created_worker = true;
                    resp.succeeded = 1;
                    resp.win32_error = ERROR_SUCCESS;
                    resp.worker_pid = pi.dwProcessId;
                } else {
                    resp.win32_error = ::GetLastError();
                }
            } else {
                resp.win32_error = ::GetLastError();
            }

            if (attr_initialized) {
                ::DeleteProcThreadAttributeList(attr_list);
            }

            if (nul_handle != nullptr && nul_handle != INVALID_HANDLE_VALUE) {
                ::CloseHandle(nul_handle);
            }
            // Close Watchdog's copies immediately while still under spawn_mutex_ so EOF works
            // cleanly and no inheritable handle can linger across concurrent spawns.
            close_transferred_handles();
        } catch (...) {
            close_transferred_handles();
            resp.win32_error = ERROR_OUTOFMEMORY;
        }
    } else {
        close_transferred_handles();
        if (!worker_exists) {
            resp.win32_error = ERROR_FILE_NOT_FOUND;
        }
    }

    const bool wrote_resp = PipeOverlappedIoAll(
        pipe, io_ev, stop_event_, true, &resp, static_cast<DWORD>(sizeof(resp)), 2000u);

    if (created_worker) {
        bool should_resume = false;
        if (wrote_resp) {
            WorkerBrokerResumeAck ack{};
            if (PipeOverlappedIoAll(
                    pipe, io_ev, stop_event_, false, &ack, static_cast<DWORD>(sizeof(ack)), 3000u) &&
                ack.magic == kWorkerBrokerMagic &&
                ack.version == kWorkerBrokerVersion &&
                ack.resume != 0) {
                should_resume = true;
            }
        }

        if (should_resume) {
            ::ResumeThread(pi.hThread);
        } else {
            (void)::TerminateProcess(pi.hProcess, 1u);
        }
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);

        ::CloseHandle(io_ev);
        (void)::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    // On error responses, skip DisconnectNamedPipe so npfs.sys preserves the buffered error
    // response for Host to read before EOF without blocking Watchdog in FlushFileBuffers.
    ::CloseHandle(io_ev);
    ::CloseHandle(pipe);
}

} // namespace liteshell::watchdog
