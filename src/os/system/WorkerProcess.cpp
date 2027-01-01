#include "os/pch.h"
#include "os/system/WorkerProcess.h"

#include "common/Constants.h"
#include "common/Logger.h"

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
