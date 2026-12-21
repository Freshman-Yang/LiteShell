#include "os/pch.h"
#include "os/system/WorkerProcess.h"

#include "common/Constants.h"
#include "common/Logger.h"
#include "common/MediumLaunchBridgeProtocol.h"

#include <array>
#include <format>
#include <thread>

namespace liteshell::os {

namespace {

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

[[nodiscard]] bool QueryProcessUserSidBytes(HANDLE hproc, std::vector<BYTE>& out_buf) noexcept {
    out_buf.clear();
    if (hproc == nullptr) {
        return false;
    }
    HANDLE token = nullptr;
    if (::OpenProcessToken(hproc, TOKEN_QUERY, &token) == FALSE || token == nullptr) {
        return false;
    }
    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    out_buf.resize(needed);
    const BOOL ok = ::GetTokenInformation(token, TokenUser, out_buf.data(), needed, &needed);
    ::CloseHandle(token);
    if (ok == FALSE) {
        out_buf.clear();
        return false;
    }
    return true;
}

[[nodiscard]] bool QueryWin32ImagePath(HANDLE hproc, std::wstring& out_path) noexcept {
    out_path.clear();
    wchar_t buf[1024]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (::QueryFullProcessImageNameW(hproc, 0, buf, &len) == FALSE || len == 0) {
        return false;
    }
    out_path.assign(buf, len);
    return true;
}

[[nodiscard]] bool PipeOverlappedIoAll(
    HANDLE pipe,
    HANDLE io_event,
    bool is_write,
    void* buf,
    DWORD total_bytes,
    DWORD timeout_ms) noexcept {
    auto* ptr = static_cast<uint8_t*>(buf);
    DWORD done = 0;
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;

    while (done < total_bytes) {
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
            const DWORD wr = ::WaitForSingleObject(io_event, remaining_ms);
            if (wr != WAIT_OBJECT_0) {
                (void)::CancelIoEx(pipe, &ov);
                if (::GetOverlappedResult(pipe, &ov, &chunk, TRUE) != FALSE && chunk > 0) {
                    done += chunk;
                    if (done >= total_bytes) {
                        return true;
                    }
                }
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

[[nodiscard]] HANDLE CreateKillOnCloseJob() noexcept {
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (::SetInformationJobObject(
            job,
            JobObjectExtendedLimitInformation,
            &jeli,
            sizeof(jeli)) == FALSE) {
        ::CloseHandle(job);
        return nullptr;
    }
    return job;
}

} // namespace

WorkerProcess::~WorkerProcess() noexcept {
    Terminate();
}

std::filesystem::path WorkerProcess::ResolveWorkerExecutablePath() {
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

bool WorkerProcess::LaunchViaWatchdogBroker(
    std::wstring_view mode_switch,
    HANDLE extra_inheritable_handle,
    std::wstring_view extra_handle_arg_name) {
    worker::WorkerLaunchMode mode{};
    if (!worker::TryParseWorkerLaunchMode(mode_switch, mode)) {
        LS_LOG_WARN(
            "WorkerProcess",
            "Rejected unsupported worker mode for Watchdog broker: {}",
            Logger::WideToUtf8(mode_switch));
        return false;
    }

    const bool has_shm =
        (extra_inheritable_handle != nullptr && extra_inheritable_handle != INVALID_HANDLE_VALUE);
    if (has_shm && (mode != worker::WorkerLaunchMode::Ocr || extra_handle_arg_name != L"--shm")) {
        LS_LOG_WARN("WorkerProcess", "Rejected unexpected extra handle for Watchdog broker");
        return false;
    }

    HANDLE job = CreateKillOnCloseJob();
    if (job == nullptr) {
        return false;
    }

    // Create anonymous IPC pipes (non-inheritable locally; duplicated into Watchdog).
    HANDLE child_read_in = nullptr;
    HANDLE host_write_in = nullptr;
    if (::CreatePipe(&child_read_in, &host_write_in, nullptr, 64u * 1024u) == FALSE) {
        ::CloseHandle(job);
        return false;
    }

    HANDLE host_read_out = nullptr;
    HANDLE child_write_out = nullptr;
    if (::CreatePipe(&host_read_out, &child_write_out, nullptr, 64u * 1024u) == FALSE) {
        ::CloseHandle(child_read_in);
        ::CloseHandle(host_write_in);
        ::CloseHandle(job);
        return false;
    }

    auto cleanup_local = [&]() noexcept {
        if (child_read_in != nullptr) {
            ::CloseHandle(child_read_in);
            child_read_in = nullptr;
        }
        if (child_write_out != nullptr) {
            ::CloseHandle(child_write_out);
            child_write_out = nullptr;
        }
        if (host_write_in != nullptr) {
            ::CloseHandle(host_write_in);
            host_write_in = nullptr;
        }
        if (host_read_out != nullptr) {
            ::CloseHandle(host_read_out);
            host_read_out = nullptr;
        }
        if (job != nullptr) {
            ::CloseHandle(job);
            job = nullptr;
        }
    };

    const DWORD self_pid = ::GetCurrentProcessId();
    DWORD self_session = 0;
    (void)::ProcessIdToSessionId(self_pid, &self_session);
    const std::wstring pipe_name =
        worker::BuildSessionWorkerBrokerPipeName(static_cast<uint32_t>(self_session));

    HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        cleanup_local();
        return false;
    }

    struct ScopedHandle {
        HANDLE h{nullptr};
        bool invalid_sentinel{false};
        ~ScopedHandle() noexcept { Reset(); }
        void Reset(HANDLE next = nullptr) noexcept {
            if (invalid_sentinel) {
                if (h != INVALID_HANDLE_VALUE && h != nullptr) {
                    ::CloseHandle(h);
                }
                h = (next != nullptr) ? next : INVALID_HANDLE_VALUE;
            } else {
                if (h != nullptr) {
                    ::CloseHandle(h);
                }
                h = next;
            }
        }
    };
    ScopedHandle io_event_guard{io_event, false};

    std::wstring self_exe;
    if (!QueryWin32ImagePath(::GetCurrentProcess(), self_exe)) {
        cleanup_local();
        return false;
    }
    const size_t slash_pos = self_exe.find_last_of(L'\\');
    if (slash_pos == std::wstring::npos) {
        cleanup_local();
        return false;
    }
    const std::wstring expected_watchdog_exe =
        self_exe.substr(0, slash_pos + 1) + liteshell::kWatchdogExecutableName;
    const std::wstring expected_worker_exe =
        self_exe.substr(0, slash_pos + 1) + L"LiteShell.Worker.exe";

    std::vector<BYTE> self_sid_buf;
    if (!QueryProcessUserSidBytes(::GetCurrentProcess(), self_sid_buf)) {
        cleanup_local();
        return false;
    }
    const auto* self_user = reinterpret_cast<const TOKEN_USER*>(self_sid_buf.data());

    ScopedHandle pipe_guard{INVALID_HANDLE_VALUE, true};
    ScopedHandle watchdog_guard{nullptr, false};
    DWORD last_connect_err = ERROR_SUCCESS;

    const ULONGLONG connect_deadline = ::GetTickCount64() + 1000ULL;
    while (true) {
        HANDLE h_try = ::CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (h_try == INVALID_HANDLE_VALUE) {
            last_connect_err = ::GetLastError();
            if ((last_connect_err != ERROR_PIPE_BUSY && last_connect_err != ERROR_FILE_NOT_FOUND) ||
                ::GetTickCount64() >= connect_deadline) {
                LS_LOG_WARN(
                    "WorkerProcess",
                    "Failed to connect to Medium-IL Watchdog worker broker (mode={}, err={})",
                    Logger::WideToUtf8(mode_switch),
                    static_cast<unsigned long>(last_connect_err));
                cleanup_local();
                return false;
            }
            if (last_connect_err == ERROR_PIPE_BUSY) {
                (void)::WaitNamedPipeW(pipe_name.c_str(), 100u);
            } else {
                ::Sleep(30u);
            }
            continue;
        }
        pipe_guard.Reset(h_try);

        // Verify peer is the co-located, same-session, same-user LiteShell.Watchdog.exe.
        DWORD server_pid = 0;
        DWORD server_session = 0;
        if (::GetNamedPipeServerProcessId(pipe_guard.h, &server_pid) == FALSE ||
            server_pid == 0 ||
            server_pid == self_pid ||
            ::ProcessIdToSessionId(server_pid, &server_session) == FALSE ||
            server_session != self_session) {
            cleanup_local();
            return false;
        }

        HANDLE h_wd = ::OpenProcess(
            PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE,
            server_pid);
        if (h_wd == nullptr) {
            LS_LOG_WARN(
                "WorkerProcess",
                "Failed to open Watchdog for worker handle duplication (pid={}, err={})",
                static_cast<unsigned long>(server_pid),
                static_cast<unsigned long>(::GetLastError()));
            cleanup_local();
            return false;
        }
        watchdog_guard.Reset(h_wd);

        std::wstring server_exe;
        if (!QueryWin32ImagePath(watchdog_guard.h, server_exe)) {
            cleanup_local();
            return false;
        }
        if (::_wcsicmp(server_exe.c_str(), expected_watchdog_exe.c_str()) != 0) {
            LS_LOG_WARN(
                "WorkerProcess",
                "Rejected Watchdog worker broker peer with unexpected image path (pid={})",
                static_cast<unsigned long>(server_pid));
            cleanup_local();
            return false;
        }

        std::vector<BYTE> server_sid_buf;
        if (!QueryProcessUserSidBytes(watchdog_guard.h, server_sid_buf)) {
            cleanup_local();
            return false;
        }
        const auto* server_user = reinterpret_cast<const TOKEN_USER*>(server_sid_buf.data());
        if (::EqualSid(self_user->User.Sid, server_user->User.Sid) == FALSE) {
            LS_LOG_WARN(
                "WorkerProcess",
                "Rejected Watchdog worker broker peer with mismatched user SID (pid={})",
                static_cast<unsigned long>(server_pid));
            cleanup_local();
            return false;
        }

        // Wait for Watchdog Ready ack before duplicating any pipe/SHM handles into Watchdog.
        // Retries briefly if Watchdog closed pre-Ready (e.g. startup PID publication race or saturation).
        worker::WorkerBrokerReady ready{};
        if (PipeOverlappedIoAll(
                pipe_guard.h, io_event, false, &ready, static_cast<DWORD>(sizeof(ready)), 1000u) &&
            ready.magic == worker::kWorkerBrokerMagic &&
            ready.version == worker::kWorkerBrokerVersion) {
            break;
        }

        pipe_guard.Reset();
        watchdog_guard.Reset();
        if (::GetTickCount64() >= connect_deadline) {
            LS_LOG_WARN(
                "WorkerProcess",
                "Watchdog worker broker closed before Ready handshake (mode={})",
                Logger::WideToUtf8(mode_switch));
            cleanup_local();
            return false;
        }
        ::Sleep(30u);
    }

    HANDLE h_pipe = pipe_guard.h;
    HANDLE h_watchdog = watchdog_guard.h;

    HANDLE wd_in_pipe = nullptr;
    HANDLE wd_out_pipe = nullptr;
    HANDLE wd_shm_handle = nullptr;

    auto close_remote_dups = [&]() noexcept {
        if (wd_in_pipe != nullptr) {
            (void)::DuplicateHandle(h_watchdog, wd_in_pipe, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
            wd_in_pipe = nullptr;
        }
        if (wd_out_pipe != nullptr) {
            (void)::DuplicateHandle(h_watchdog, wd_out_pipe, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
            wd_out_pipe = nullptr;
        }
        if (wd_shm_handle != nullptr) {
            (void)::DuplicateHandle(h_watchdog, wd_shm_handle, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
            wd_shm_handle = nullptr;
        }
    };

    const HANDLE self_proc = ::GetCurrentProcess();
    if (::DuplicateHandle(
            self_proc, child_read_in, h_watchdog, &wd_in_pipe, 0, FALSE, DUPLICATE_SAME_ACCESS) == FALSE ||
        ::DuplicateHandle(
            self_proc, child_write_out, h_watchdog, &wd_out_pipe, 0, FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
        close_remote_dups();
        cleanup_local();
        return false;
    }

    if (has_shm) {
        // Grant strictly read-only section mapping access to the Medium-IL OCR worker.
        if (::DuplicateHandle(
                self_proc,
                extra_inheritable_handle,
                h_watchdog,
                &wd_shm_handle,
                FILE_MAP_READ,
                FALSE,
                0) == FALSE) {
            close_remote_dups();
            cleanup_local();
            return false;
        }
    }

    // Close Host's copies of child pipe ends immediately; Watchdog/Worker own them now.
    ::CloseHandle(child_read_in);
    child_read_in = nullptr;
    ::CloseHandle(child_write_out);
    child_write_out = nullptr;

    worker::WorkerBrokerLaunchRequest req{};
    req.mode = static_cast<uint32_t>(mode);
    req.flags = has_shm ? worker::kWorkerBrokerFlagHasShm : 0u;
    req.in_pipe_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wd_in_pipe));
    req.out_pipe_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wd_out_pipe));
    req.shm_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wd_shm_handle));

    if (!PipeOverlappedIoAll(h_pipe, io_event, true, &req, static_cast<DWORD>(sizeof(req)), 2000u)) {
        close_remote_dups();
        cleanup_local();
        return false;
    }

    worker::WorkerBrokerLaunchResponse resp{};
    if (!PipeOverlappedIoAll(h_pipe, io_event, false, &resp, static_cast<DWORD>(sizeof(resp)), 5000u) ||
        resp.magic != worker::kWorkerBrokerMagic ||
        resp.version != worker::kWorkerBrokerVersion ||
        resp.succeeded == 0 ||
        resp.worker_pid == 0) {
        LS_LOG_WARN(
            "WorkerProcess",
            "Watchdog worker broker failed to spawn LiteShell.Worker.exe (mode={}, err={})",
            Logger::WideToUtf8(mode_switch),
            static_cast<unsigned long>(resp.win32_error));
        cleanup_local();
        return false;
    }

    // Open the suspended Medium-IL Worker, verify its image path, and bind it to Host's Job Object
    // before instructing Watchdog to resume its primary thread.
    HANDLE worker_proc = ::OpenProcess(
        PROCESS_SET_QUOTA | PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
        FALSE,
        resp.worker_pid);
    bool verified_worker = false;
    if (worker_proc != nullptr) {
        std::wstring worker_img;
        if (QueryWin32ImagePath(worker_proc, worker_img) &&
            ::_wcsicmp(worker_img.c_str(), expected_worker_exe.c_str()) == 0) {
            verified_worker = true;
        }
    }

    if (!verified_worker) {
        worker::WorkerBrokerResumeAck abort_ack{};
        abort_ack.resume = 0u;
        (void)PipeOverlappedIoAll(
            h_pipe, io_event, true, &abort_ack, static_cast<DWORD>(sizeof(abort_ack)), 1000u);
        if (worker_proc != nullptr) {
            ::CloseHandle(worker_proc);
        }
        cleanup_local();
        return false;
    }

    if (::AssignProcessToJobObject(job, worker_proc) == FALSE) {
        LS_LOG_WARN(
            "WorkerProcess",
            "AssignProcessToJobObject failed for brokered worker (err={}); falling back to direct process lifecycle",
            static_cast<unsigned long>(::GetLastError()));
        ::CloseHandle(job);
        job = nullptr;
    }

    worker::WorkerBrokerResumeAck resume_ack{};
    resume_ack.resume = 1u;
    if (!PipeOverlappedIoAll(
            h_pipe, io_event, true, &resume_ack, static_cast<DWORD>(sizeof(resume_ack)), 2000u)) {
        (void)::TerminateProcess(worker_proc, 1u);
        ::CloseHandle(worker_proc);
        cleanup_local();
        return false;
    }

    job_ = job;
    process_ = worker_proc;
    host_write_pipe_ = host_write_in;
    host_read_pipe_ = host_read_out;
    return true;
}

bool WorkerProcess::Launch(
    std::wstring_view mode_switch,
    HANDLE extra_inheritable_handle,
    std::wstring_view extra_handle_arg_name) {
    Terminate();

    const std::filesystem::path worker_exe = ResolveWorkerExecutablePath();
    std::error_code ec;
    if (worker_exe.empty() || !std::filesystem::is_regular_file(worker_exe, ec)) {
        LS_LOG_WARN(
            "WorkerProcess",
            "LiteShell.Worker.exe not found at {}",
            worker_exe.string());
        return false;
    }

    // Security invariant: when Host runs with TokenUIAccess=1, LiteShell.Worker.exe MUST be
    // spawned via the Medium-IL Watchdog broker so the worker never inherits UIAccess=1.
    // Fail closed if the broker is unavailable rather than spawning a UIAccess worker.
    if (launch_bridge::IsCurrentProcessUiAccess()) {
        return LaunchViaWatchdogBroker(
            mode_switch,
            extra_inheritable_handle,
            extra_handle_arg_name);
    }

    // 1. Create KILL_ON_JOB_CLOSE Job Object so the worker can never survive as an orphan.
    HANDLE job = CreateKillOnCloseJob();
    if (job == nullptr) {
        return false;
    }

    // 2. Create anonymous IPC pipes with explicit inheritability ONLY on the child ends.
    SECURITY_ATTRIBUTES inherit_sa{};
    inherit_sa.nLength = sizeof(inherit_sa);
    inherit_sa.bInheritHandle = TRUE;

    HANDLE child_read_in = nullptr;
    HANDLE host_write_in = nullptr;
    if (::CreatePipe(&child_read_in, &host_write_in, &inherit_sa, 64u * 1024u) == FALSE) {
        ::CloseHandle(job);
        return false;
    }
    (void)::SetHandleInformation(host_write_in, HANDLE_FLAG_INHERIT, 0);

    HANDLE host_read_out = nullptr;
    HANDLE child_write_out = nullptr;
    if (::CreatePipe(&host_read_out, &child_write_out, &inherit_sa, 64u * 1024u) == FALSE) {
        ::CloseHandle(child_read_in);
        ::CloseHandle(host_write_in);
        ::CloseHandle(job);
        return false;
    }
    (void)::SetHandleInformation(host_read_out, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_handle = CreateInheritableNullHandle();

    // 3. Whitelist ONLY the exact child handles via PROC_THREAD_ATTRIBUTE_HANDLE_LIST.
    std::vector<HANDLE> inherit_list;
    inherit_list.reserve(4);
    inherit_list.push_back(child_read_in);
    inherit_list.push_back(child_write_out);
    if (nul_handle != nullptr && nul_handle != INVALID_HANDLE_VALUE) {
        inherit_list.push_back(nul_handle);
    }
    if (extra_inheritable_handle != nullptr && extra_inheritable_handle != INVALID_HANDLE_VALUE) {
        (void)::SetHandleInformation(extra_inheritable_handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        inherit_list.push_back(extra_inheritable_handle);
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

    if (!attr_ok) {
        if (attr_initialized) {
            ::DeleteProcThreadAttributeList(attr_list);
        }
        if (nul_handle != nullptr && nul_handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(nul_handle);
        }
        ::CloseHandle(child_read_in);
        ::CloseHandle(host_write_in);
        ::CloseHandle(host_read_out);
        ::CloseHandle(child_write_out);
        ::CloseHandle(job);
        return false;
    }

    // 4. Build command line with explicit handle values (never relies on stdio).
    const uint64_t in_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(child_read_in));
    const uint64_t out_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(child_write_out));
    std::wstring cmd = std::format(
        L"\"{}\" {} --in-pipe={} --out-pipe={}",
        worker_exe.wstring(),
        mode_switch,
        in_val,
        out_val);
    if (extra_inheritable_handle != nullptr &&
        extra_inheritable_handle != INVALID_HANDLE_VALUE &&
        !extra_handle_arg_name.empty()) {
        const uint64_t extra_val =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(extra_inheritable_handle));
        cmd += std::format(L" {}={}", extra_handle_arg_name, extra_val);
    }

    STARTUPINFOEXW siex{};
    siex.StartupInfo.cb = sizeof(siex);
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    siex.StartupInfo.hStdInput = (nul_handle != INVALID_HANDLE_VALUE) ? nul_handle : nullptr;
    siex.StartupInfo.hStdOutput = (nul_handle != INVALID_HANDLE_VALUE) ? nul_handle : nullptr;
    siex.StartupInfo.hStdError = (nul_handle != INVALID_HANDLE_VALUE) ? nul_handle : nullptr;
    siex.lpAttributeList = attr_list;

    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    const wchar_t* cwd = (sys_len > 0 && sys_len < std::size(sys_dir)) ? sys_dir : nullptr;

    PROCESS_INFORMATION pi{};
    const DWORD create_flags =
        CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
    const BOOL created = ::CreateProcessW(
        worker_exe.c_str(),
        cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        create_flags,
        nullptr,
        cwd,
        &siex.StartupInfo,
        &pi);

    const DWORD create_err = ::GetLastError();
    ::DeleteProcThreadAttributeList(attr_list);

    // Close parent's copies of child-side handles immediately so EOF works properly.
    if (nul_handle != nullptr && nul_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(nul_handle);
    }
    ::CloseHandle(child_read_in);
    ::CloseHandle(child_write_out);

    if (created == FALSE) {
        LS_LOG_WARN(
            "WorkerProcess",
            "CreateProcessW failed for LiteShell.Worker.exe (mode={}, err={})",
            Logger::WideToUtf8(mode_switch),
            create_err);
        ::CloseHandle(host_write_in);
        ::CloseHandle(host_read_out);
        ::CloseHandle(job);
        return false;
    }

    if (::AssignProcessToJobObject(job, pi.hProcess) == FALSE) {
        // AssignProcessToJobObject can fail only on rare nested-job environments without breakaway.
        // Log and still proceed cleanly; Terminate() falls back to TerminateProcess().
        LS_LOG_WARN(
            "WorkerProcess",
            "AssignProcessToJobObject failed (err={}); falling back to direct process lifecycle",
            ::GetLastError());
        ::CloseHandle(job);
        job = nullptr;
    }

    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);

    job_ = job;
    process_ = pi.hProcess;
    host_write_pipe_ = host_write_in;
    host_read_pipe_ = host_read_out;
    return true;
}

bool WorkerProcess::SendFrame(
    worker::WorkerMessageType type,
    const void* payload,
    size_t payload_bytes) noexcept {
    if (host_write_pipe_ == nullptr) {
        return false;
    }
    return worker::WriteWorkerFrame(host_write_pipe_, type, payload, payload_bytes);
}

bool WorkerProcess::SendFrame(
    worker::WorkerMessageType type,
    const std::vector<uint8_t>& payload) noexcept {
    return SendFrame(type, payload.data(), payload.size());
}

bool WorkerProcess::ReadFrame(
    worker::WorkerMessageType& out_type,
    std::vector<uint8_t>& out_payload) {
    if (host_read_pipe_ == nullptr) {
        return false;
    }
    return worker::ReadWorkerFrame(host_read_pipe_, out_type, out_payload);
}

bool WorkerProcess::ReadFrameWithTimeout(
    worker::WorkerMessageType& out_type,
    std::vector<uint8_t>& out_payload,
    uint32_t timeout_ms,
    const std::atomic<bool>* alive_flag) {
    if (host_read_pipe_ == nullptr || process_ == nullptr) {
        return false;
    }

    // Use a lightweight watchdog thread that checks timeout / alive_flag and terminates
    // the worker if needed, which immediately unblocks the synchronous ReadFile with EOF.
    std::atomic<bool> read_done{false};
    HANDLE done_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE proc_dup = nullptr;
    HANDLE job_dup = nullptr;
    (void)::DuplicateHandle(
        ::GetCurrentProcess(), process_, ::GetCurrentProcess(), &proc_dup,
        PROCESS_TERMINATE | SYNCHRONIZE, FALSE, 0);
    if (job_ != nullptr) {
        (void)::DuplicateHandle(
            ::GetCurrentProcess(), job_, ::GetCurrentProcess(), &job_dup,
            JOB_OBJECT_TERMINATE, FALSE, 0);
    }

    std::atomic<bool> timed_out_or_cancelled{false};
    std::thread guard_thread([&, done_event, proc_dup, job_dup]() {
        const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
        HANDLE wait_handles[2]{};
        DWORD wait_count = 0;
        if (done_event != nullptr) {
            wait_handles[wait_count++] = done_event;
        }
        if (proc_dup != nullptr) {
            wait_handles[wait_count++] = proc_dup;
        }

        while (!read_done.load(std::memory_order_acquire)) {
            const bool cancelled =
                (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire));
            const bool expired = (::GetTickCount64() >= deadline);
            if (cancelled || expired) {
                timed_out_or_cancelled.store(true, std::memory_order_release);
                if (job_dup != nullptr) {
                    (void)::TerminateJobObject(job_dup, 0xE0000001u);
                } else if (proc_dup != nullptr) {
                    (void)::TerminateProcess(proc_dup, 0xE0000001u);
                }
                break;
            }
            if (wait_count > 0) {
                const DWORD rc = ::WaitForMultipleObjects(wait_count, wait_handles, FALSE, 25u);
                if (rc != WAIT_TIMEOUT) {
                    break;
                }
            } else {
                ::Sleep(25u);
            }
        }
        if (job_dup != nullptr) {
            ::CloseHandle(job_dup);
        }
        if (proc_dup != nullptr) {
            ::CloseHandle(proc_dup);
        }
    });

    const bool ok = ReadFrame(out_type, out_payload);
    read_done.store(true, std::memory_order_release);
    if (done_event != nullptr) {
        (void)::SetEvent(done_event);
    }
    if (guard_thread.joinable()) {
        guard_thread.join();
    }
    if (done_event != nullptr) {
        ::CloseHandle(done_event);
    }

    return ok && !timed_out_or_cancelled.load(std::memory_order_acquire);
}

void WorkerProcess::CloseWritePipe() noexcept {
    if (host_write_pipe_ != nullptr) {
        ::CloseHandle(host_write_pipe_);
        host_write_pipe_ = nullptr;
    }
}

bool WorkerProcess::WaitForExitOrKill(uint32_t timeout_ms) noexcept {
    CloseWritePipe();

    bool clean_exit = false;
    if (process_ != nullptr) {
        const DWORD wait_rc = ::WaitForSingleObject(process_, timeout_ms);
        if (wait_rc == WAIT_OBJECT_0) {
            DWORD exit_code = 1u;
            if (::GetExitCodeProcess(process_, &exit_code) != FALSE && exit_code == 0u) {
                clean_exit = true;
            }
        } else {
            if (job_ != nullptr) {
                (void)::TerminateJobObject(job_, 1u);
            } else {
                (void)::TerminateProcess(process_, 1u);
            }
            (void)::WaitForSingleObject(process_, 1000u);
        }
    }
    return clean_exit;
}

bool WorkerProcess::WaitAndShutdown(uint32_t timeout_ms) noexcept {
    const bool clean_exit = WaitForExitOrKill(timeout_ms);
    CloseAllHandles();
    return clean_exit;
}

void WorkerProcess::Terminate() noexcept {
    if (job_ != nullptr) {
        (void)::TerminateJobObject(job_, 1u);
    } else if (process_ != nullptr) {
        (void)::TerminateProcess(process_, 1u);
    }
    if (process_ != nullptr) {
        (void)::WaitForSingleObject(process_, 1000u);
    }
    CloseAllHandles();
}

void WorkerProcess::CloseAllHandles() noexcept {
    if (host_write_pipe_ != nullptr) {
        ::CloseHandle(host_write_pipe_);
        host_write_pipe_ = nullptr;
    }
    if (host_read_pipe_ != nullptr) {
        ::CloseHandle(host_read_pipe_);
        host_read_pipe_ = nullptr;
    }
    if (process_ != nullptr) {
        ::CloseHandle(process_);
        process_ = nullptr;
    }
    if (job_ != nullptr) {
        ::CloseHandle(job_);
        job_ = nullptr;
    }
}

} // namespace liteshell::os
