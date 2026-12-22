#include <windows.h>
#include <dbghelp.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/Constants.h"
#include "common/Logger.h"
#include "common/ProcessPriority.h"
#include "common/Types.h"
#include "common/WorkspaceRecoveryShm.h"
#include "watchdog/EmergencyHotkeys.h"
#include "watchdog/MediumShellBridgeServer.h"
#include "watchdog/MediumLaunchBridgeServer.h"
#include "watchdog/MediumWorkerBrokerServer.h"
#include "watchdog/MsixExtBridgeServer.h"
#include "watchdog/ShellInstaller.h"

namespace {

using liteshell::HostExitCode;
using liteshell::IsUnhandledCrashExitCode;
using liteshell::ToExitCodeValue;
using liteshell::watchdog::EmergencyHotkeyAction;
using liteshell::watchdog::EmergencyHotkeys;
using liteshell::watchdog::ShellInstaller;

void LockWorkingDirectoryToSystem32() noexcept {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (len > 0 && len < std::size(sys_dir)) {
        ::SetCurrentDirectoryW(sys_dir);
    }
}

// Dynamically initializes STA COM (COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) on
// Watchdog's main thread as required by MSDN before calling ShellExecuteExW, while keeping
// Watchdog.exe's static PE import table free of ole32.dll / shell32.dll.
class ScopedDynamicComApartment {
public:
    ScopedDynamicComApartment() noexcept {
        hole32_ = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (hole32_ == nullptr) {
            return;
        }
        using FnCoInitializeEx = HRESULT(WINAPI*)(LPVOID, DWORD);
        fn_co_uninit_ = reinterpret_cast<FnCoUninitialize>(
            ::GetProcAddress(hole32_, "CoUninitialize"));
        const auto fn_co_init = reinterpret_cast<FnCoInitializeEx>(
            ::GetProcAddress(hole32_, "CoInitializeEx"));
        if (fn_co_init != nullptr) {
            const HRESULT hr = fn_co_init(
                nullptr,
                COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            initialized_ = SUCCEEDED(hr);
        }
    }

    ~ScopedDynamicComApartment() noexcept {
        if (initialized_ && fn_co_uninit_ != nullptr) {
            fn_co_uninit_();
        }
        if (hole32_ != nullptr) {
            ::FreeLibrary(hole32_);
        }
    }

    ScopedDynamicComApartment(const ScopedDynamicComApartment&) = delete;
    ScopedDynamicComApartment& operator=(const ScopedDynamicComApartment&) = delete;

private:
    using FnCoUninitialize = void(WINAPI*)();
    HMODULE hole32_{nullptr};
    FnCoUninitialize fn_co_uninit_{nullptr};
    bool initialized_{false};
};

[[nodiscard]] BOOL InvokeShellExecuteExDynamic(SHELLEXECUTEINFOW* sei) noexcept {
    if (!sei) {
        return FALSE;
    }
    HMODULE hshell32 = ::LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hshell32) {
        return FALSE;
    }
    using FnShellExecuteExW = BOOL(WINAPI*)(SHELLEXECUTEINFOW*);
    const auto fn = reinterpret_cast<FnShellExecuteExW>(
        ::GetProcAddress(hshell32, "ShellExecuteExW"));
    const BOOL ok = fn ? fn(sei) : FALSE;
    const DWORD saved_err = ::GetLastError();
    ::FreeLibrary(hshell32);
    ::SetLastError(saved_err);
    return ok;
}

LONG WINAPI WatchdogUnhandledExceptionFilter(EXCEPTION_POINTERS* ex_info) noexcept {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const DWORD pid = ::GetCurrentProcessId();
    const DWORD ex_code = (ex_info != nullptr && ex_info->ExceptionRecord != nullptr)
                              ? ex_info->ExceptionRecord->ExceptionCode
                              : 0xC0000005u;

    BOOL dumped = FALSE;
    const wchar_t* dumps_dir = liteshell::Logger::GetCachedCrashDumpsDirectory();
    if (dumps_dir != nullptr && dumps_dir[0] != L'\0') {
        wchar_t dump_path[1280]{};
        const int path_len = ::swprintf_s(
            dump_path,
            L"%ls\\LiteShell.Watchdog_%04u%02u%02u_%02u%02u%02u_pid%lu_0x%08lX.dmp",
            dumps_dir,
            st.wYear,
            st.wMonth,
            st.wDay,
            st.wHour,
            st.wMinute,
            st.wSecond,
            pid,
            ex_code);

        if (path_len > 0) {
            HANDLE hFile = ::CreateFileW(
                dump_path,
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId = ::GetCurrentThreadId();
                mei.ExceptionPointers = ex_info;
                mei.ClientPointers = FALSE;

                dumped = ::MiniDumpWriteDump(
                    ::GetCurrentProcess(),
                    pid,
                    hFile,
                    static_cast<MINIDUMP_TYPE>(
                        MiniDumpNormal | MiniDumpWithHandleData | MiniDumpWithUnloadedModules),
                    (ex_info != nullptr) ? &mei : nullptr,
                    nullptr,
                    nullptr);
                ::CloseHandle(hFile);

                if (dumped == FALSE) {
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    if (::GetFileAttributesExW(dump_path, GetFileExInfoStandard, &fad) &&
                        fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0) {
                        (void)::DeleteFileW(dump_path);
                    }
                }
            }
        }
    }

    char summary[256]{};
    const int n = std::snprintf(
        summary,
        sizeof(summary),
        "Watchdog unhandled SEH exception 0x%08lX (pid=%lu, minidump=%s)",
        ex_code,
        pid,
        dumped ? "ok" : "failed");
    if (n > 0) {
        liteshell::Logger::Instance().WriteCrashSummaryBestEffort(
            std::string_view(summary, static_cast<size_t>(n)));
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void WriteWatchdogMiniDumpAndLog(
    HANDLE hProcess,
    DWORD process_id,
    uint32_t exit_code,
    const char* reason_tag) noexcept {
    const char* reason = (reason_tag != nullptr) ? reason_tag : "crash";
    const bool is_info = (std::strcmp(reason, "heartbeat_recovered") == 0);
    const bool is_warn =
        (std::strcmp(reason, "heartbeat_timeout_detected_passive") == 0 ||
         std::strcmp(reason, "host_launch_retry_backoff") == 0 ||
         std::strcmp(reason, "emergency_hotkey_fallback") == 0);

    if (is_info) {
        LS_LOG_INFO("Watchdog", "pid={} exit_code=0x{:08X} ({}) reason={}", process_id, exit_code, exit_code, reason);
    } else if (is_warn) {
        LS_LOG_WARN("Watchdog", "pid={} exit_code=0x{:08X} ({}) reason={}", process_id, exit_code, exit_code, reason);
    } else {
        LS_LOG_ERROR("Watchdog", "pid={} exit_code=0x{:08X} ({}) reason={}", process_id, exit_code, exit_code, reason);
    }

    // Capture best-effort process MiniDump via dbghelp!MiniDumpWriteDump only when Host is
    // readable at Watchdog's IL (e.g. non-UIAccess/debug builds). Production UIAccess Host
    // stays at MediumPlus (0x2010), so Medium-IL OpenProcess(PROCESS_VM_READ) is intentionally
    // denied; crash dumps are written in-process by Host's own UnhandledExceptionFilter.
    if (hProcess == nullptr || process_id == 0) {
        return;
    }

    HANDLE opened_dump_proc = ::OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
        FALSE,
        process_id);
    if (opened_dump_proc == nullptr) {
        return;
    }

    const std::wstring dumps_dir_w = liteshell::Logger::EnsureDumpsDirectory();
    const std::filesystem::path dumps_dir(dumps_dir_w);

    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    wchar_t dump_name[128]{};
    ::swprintf_s(
        dump_name,
        L"LiteShell.WatchdogCapture_%04u%02u%02u_%02u%02u%02u_pid%lu_0x%08X.dmp",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond,
        process_id,
        exit_code);

    const std::filesystem::path dump_path = dumps_dir / dump_name;
    HANDLE hFile = ::CreateFileW(
        dump_path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (hFile != INVALID_HANDLE_VALUE) {
        const BOOL dumped = ::MiniDumpWriteDump(
            opened_dump_proc,
            process_id,
            hFile,
            static_cast<MINIDUMP_TYPE>(
                MiniDumpNormal | MiniDumpWithUnloadedModules),
            nullptr,
            nullptr,
            nullptr);
        ::CloseHandle(hFile);

        if (dumped == FALSE) {
            // If process address space was already torn down by kernel at exit, remove 0-byte file
            std::error_code ec;
            if (std::filesystem::file_size(dump_path, ec) == 0) {
                std::filesystem::remove(dump_path, ec);
            }
        } else {
            liteshell::Logger::PruneOldMiniDumps(dumps_dir_w, liteshell::kMaxRetainedMiniDumps);
        }
    }

    ::CloseHandle(opened_dump_proc);
}

[[nodiscard]] std::string_view TrimAsciiView(std::string_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

void ReadCustomWatchdogHotkeysIfPresent(
    std::string& out_restart_chord,
    std::string& out_fallback_chord) noexcept {
    out_restart_chord = "Ctrl+Alt+Shift+R";
    out_fallback_chord = "Ctrl+Alt+Shift+E";

    const std::filesystem::path hotkeys_path =
        ShellInstaller::ResolveConfigRootDirectory() / liteshell::kConfigSubDirName /
        liteshell::kHotkeysTomlFileName;

    std::ifstream ifs(hotkeys_path, std::ios::binary);
    if (!ifs.is_open()) {
        return;
    }

    std::string line;
    bool first_line = true;
    auto extract_quoted = [](std::string_view sv) -> std::string {
        const size_t q1 = sv.find('"');
        if (q1 == std::string_view::npos) {
            return {};
        }
        const size_t q2 = sv.find('"', q1 + 1);
        if (q2 == std::string_view::npos || q2 <= q1 + 1) {
            return {};
        }
        return std::string(sv.substr(q1 + 1, q2 - q1 - 1));
    };

    while (std::getline(ifs, line)) {
        std::string_view sv(line);
        if (first_line) {
            first_line = false;
            if (sv.size() >= 3 &&
                static_cast<unsigned char>(sv[0]) == 0xEF &&
                static_cast<unsigned char>(sv[1]) == 0xBB &&
                static_cast<unsigned char>(sv[2]) == 0xBF) {
                sv.remove_prefix(3);
            }
        }

        const size_t comment_pos = sv.find('#');
        if (comment_pos != std::string_view::npos) {
            sv = sv.substr(0, comment_pos);
        }
        sv = TrimAsciiView(sv);
        if (sv.empty() || sv.front() == '[') {
            continue;
        }

        const size_t eq_pos = sv.find('=');
        if (eq_pos == std::string_view::npos) {
            continue;
        }

        const std::string_view key = TrimAsciiView(sv.substr(0, eq_pos));
        const std::string_view rhs = TrimAsciiView(sv.substr(eq_pos + 1));

        if (key == "watchdog_restart_host") {
            std::string val = extract_quoted(rhs);
            if (!val.empty()) {
                out_restart_chord = std::move(val);
            }
        } else if (key == "watchdog_fallback_explorer") {
            std::string val = extract_quoted(rhs);
            if (!val.empty()) {
                out_fallback_chord = std::move(val);
            }
        }
    }
}

void RestoreWorkspaceHiddenWindowsBestEffort(bool invoke_uiaccess_helper_if_denied) noexcept {
    const auto res = liteshell::workspace_recovery::RestoreHiddenWindowsFromShmEx();
    if (res.restored > 0) {
        LS_LOG_INFO(
            "Watchdog",
            "Restored {} Medium-IL workspace-hidden windows (access_denied={})",
            res.restored,
            res.access_denied);
    }
    if (res.access_denied > 0 && invoke_uiaccess_helper_if_denied) {
        const std::filesystem::path host_exe =
            ShellInstaller::GetCurrentExecutablePath().parent_path() / L"LiteShell.Host.exe";
        std::error_code ec;
        if (std::filesystem::exists(host_exe, ec)) {
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
            sei.lpVerb = L"open";
            sei.lpFile = host_exe.c_str();
            sei.lpParameters = L"--restore-workspaces-only";
            sei.nShow = SW_HIDE;
            if (InvokeShellExecuteExDynamic(&sei) != FALSE && sei.hProcess != nullptr) {
                (void)::WaitForSingleObject(sei.hProcess, 2500);
                ::CloseHandle(sei.hProcess);
            }
        }
    }
}

void TriggerCircuitBreakerFallbackToExplorer(bool clear_winlogon_shell_permanently) noexcept {
    RestoreWorkspaceHiddenWindowsBestEffort(true);
    if (clear_winlogon_shell_permanently) {
        ShellInstaller::ClearWinlogonShellIfManaged();
        ShellInstaller::EnsureDesktopSwitchShortcut();
    }
    ShellInstaller::RestoreDirectoryVerbsOnly();
    ShellInstaller::RestoreManagedWin11ImeSettings();
    ShellInstaller::WaitForLiteShellWindowsTeardown(2000);
    ShellInstaller::RestoreDefaultMonitorWorkAreas();
    (void)ShellInstaller::LaunchSystemExplorer(!clear_winlogon_shell_permanently);
}

// Returns true if Host exited gracefully after the polite IPC request,
// or false if Watchdog had to force-terminate a hung Host process.
bool StopSupervisedHostGracefullyOrForce(
    HANDLE hWaitProcess,
    HANDLE hTerminateProcess,
    DWORD process_id,
    const wchar_t* ipc_command,
    uint32_t fallback_exit_code,
    const char* hung_reason_tag,
    bool host_known_hung = false) noexcept {
    if (!host_known_hung) {
        // 1. Send polite Named Pipe IPC command so Host.exe cleanly tears down Shell_TrayWnd,
        //    SetTaskmanWindow(nullptr), SetShellWindow(nullptr), and WorkAreaManager.
        (void)ShellInstaller::SendHostIpcCommand(ipc_command);

        // 2. Wait up to 3000ms on hWaitProcess (SYNCHRONIZE is granted even when spawned via ShellExecuteExW)
        if (hWaitProcess != nullptr && ::WaitForSingleObject(hWaitProcess, 3000) == WAIT_OBJECT_0) {
            ShellInstaller::WaitForLiteShellWindowsTeardown(1500);
            return true;
        }
    }

    // 3. Host is already hung or did not exit within 3000ms -> log (+ best-effort dump if readable)
    //    and force-terminate using the restricted PROCESS_TERMINATE handle handed off by Host.
    if (hung_reason_tag != nullptr) {
        WriteWatchdogMiniDumpAndLog(hWaitProcess, process_id, fallback_exit_code, hung_reason_tag);
    }

    const HANDLE kill_handle = (hTerminateProcess != nullptr) ? hTerminateProcess : hWaitProcess;
    if (kill_handle != nullptr && ::TerminateProcess(kill_handle, fallback_exit_code) != FALSE) {
        const HANDLE wait_target = (hWaitProcess != nullptr) ? hWaitProcess : kill_handle;
        if (::WaitForSingleObject(wait_target, 800) == WAIT_OBJECT_0) {
            ShellInstaller::WaitForLiteShellWindowsTeardown(1500);
            return false;
        }
    }

    ShellInstaller::ForceTerminateProcessByPid(process_id, fallback_exit_code);
    if (hWaitProcess != nullptr) {
        ::WaitForSingleObject(hWaitProcess, 1000);
    }
    ShellInstaller::WaitForLiteShellWindowsTeardown(2000);
    return false;
}

struct ScopedKernelSecurityAttributes {
    PSECURITY_DESCRIPTOR sd{nullptr};
    PSECURITY_DESCRIPTOR dacl_only_sd{nullptr};
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    SECURITY_ATTRIBUTES dacl_only_sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};

    ScopedKernelSecurityAttributes() noexcept {
        if (ShellInstaller::BuildSameUserSecurityDescriptor(&sd, true)) {
            sa.lpSecurityDescriptor = sd;
        }
        if (ShellInstaller::BuildSameUserSecurityDescriptor(&dacl_only_sd, false)) {
            dacl_only_sa.lpSecurityDescriptor = dacl_only_sd;
        }
    }

    ~ScopedKernelSecurityAttributes() noexcept {
        if (sd != nullptr) {
            ::LocalFree(sd);
        }
        if (dacl_only_sd != nullptr) {
            ::LocalFree(dacl_only_sd);
        }
    }

    ScopedKernelSecurityAttributes(const ScopedKernelSecurityAttributes&) = delete;
    ScopedKernelSecurityAttributes& operator=(const ScopedKernelSecurityAttributes&) = delete;
};

// Overlapped same-user named pipe server receiving the strictly restricted
// (PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION) handle from the
// supervised UIAccess Host process so Watchdog can still force-terminate a hung Host while
// Host retains its native MediumPlus Mandatory Label.
class HostControlPipeServer {
public:
    explicit HostControlPipeServer(const ScopedKernelSecurityAttributes& sec) noexcept {
        DWORD session_id = 0;
        (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
        const std::wstring pipe_name =
            liteshell::BuildSessionWatchdogHostControlPipeName(session_id);

        connect_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        io_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (connect_event_ == nullptr || io_event_ == nullptr) {
            return;
        }

        const DWORD open_mode =
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
        const DWORD pipe_mode =
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;

        if (sec.sa.lpSecurityDescriptor != nullptr) {
            pipe_ = ::CreateNamedPipeW(
                pipe_name.c_str(),
                open_mode,
                pipe_mode,
                1,
                256,
                256,
                500,
                const_cast<SECURITY_ATTRIBUTES*>(&sec.sa));
        }
        if (pipe_ == INVALID_HANDLE_VALUE && sec.dacl_only_sa.lpSecurityDescriptor != nullptr) {
            pipe_ = ::CreateNamedPipeW(
                pipe_name.c_str(),
                open_mode,
                pipe_mode,
                1,
                256,
                256,
                500,
                const_cast<SECURITY_ATTRIBUTES*>(&sec.dacl_only_sa));
        }
        if (pipe_ == INVALID_HANDLE_VALUE) {
            LS_LOG_WARN(
                "Watchdog",
                "Failed to create Host control pipe (err={})",
                static_cast<unsigned long>(::GetLastError()));
        }
    }

    ~HostControlPipeServer() noexcept {
        CancelAndDisconnect();
        if (pipe_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
        if (connect_event_ != nullptr) {
            ::CloseHandle(connect_event_);
            connect_event_ = nullptr;
        }
        if (io_event_ != nullptr) {
            ::CloseHandle(io_event_);
            io_event_ = nullptr;
        }
    }

    HostControlPipeServer(const HostControlPipeServer&) = delete;
    HostControlPipeServer& operator=(const HostControlPipeServer&) = delete;

    void ArmForHostLaunch() noexcept {
        if (pipe_ == INVALID_HANDLE_VALUE || connect_event_ == nullptr) {
            return;
        }
        CancelAndDisconnect();
        StartAccept();
    }

    void CancelAndDisconnect() noexcept {
        if (pipe_ == INVALID_HANDLE_VALUE) {
            return;
        }
        if (connect_io_pending_) {
            (void)::CancelIoEx(pipe_, &connect_ov_);
            DWORD dummy = 0;
            (void)::GetOverlappedResult(pipe_, &connect_ov_, &dummy, TRUE);
            connect_io_pending_ = false;
        }
        listening_ = false;
        if (connect_event_ != nullptr) {
            (void)::ResetEvent(connect_event_);
        }
        (void)::DisconnectNamedPipe(pipe_);
    }

    [[nodiscard]] bool IsListening() const noexcept {
        return pipe_ != INVALID_HANDLE_VALUE && listening_;
    }

    [[nodiscard]] HANDLE GetConnectEvent() const noexcept {
        return connect_event_;
    }

    bool TryHandleConnection(DWORD expected_host_pid, HANDLE& out_terminate_handle) noexcept {
        if (pipe_ == INVALID_HANDLE_VALUE || !listening_) {
            return false;
        }

        if (connect_io_pending_) {
            DWORD dummy = 0;
            const BOOL ok = ::GetOverlappedResult(pipe_, &connect_ov_, &dummy, FALSE);
            connect_io_pending_ = false;
            if (ok == FALSE) {
                listening_ = false;
                (void)::ResetEvent(connect_event_);
                (void)::DisconnectNamedPipe(pipe_);
                StartAccept();
                return false;
            }
        }
        listening_ = false;
        (void)::ResetEvent(connect_event_);

        DWORD client_pid = 0;
        if (expected_host_pid == 0 ||
            ::GetNamedPipeClientProcessId(pipe_, &client_pid) == FALSE ||
            client_pid != expected_host_pid) {
            // Reject any client other than the exact supervised Host PID without reading payload.
            (void)::DisconnectNamedPipe(pipe_);
            StartAccept();
            return false;
        }

        liteshell::WatchdogHostControlHandoffMessage msg{};
        DWORD bytes_read = 0;
        const bool read_ok = ReadWithTimeout(&msg, static_cast<DWORD>(sizeof(msg)), bytes_read, 500);

        bool accepted = false;
        if (read_ok &&
            bytes_read == sizeof(msg) &&
            msg.magic == liteshell::kWatchdogHostControlMagic &&
            msg.version == liteshell::kWatchdogHostControlVersion &&
            msg.host_pid == expected_host_pid &&
            msg.handle_value != 0) {
            HANDLE candidate = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(msg.handle_value));
            if (::GetProcessId(candidate) == expected_host_pid) {
                if (out_terminate_handle != nullptr) {
                    ::CloseHandle(out_terminate_handle);
                }
                out_terminate_handle = candidate;
                accepted = true;
            }
        }

        liteshell::WatchdogHostControlHandoffAck ack{
            liteshell::kWatchdogHostControlMagic,
            liteshell::kWatchdogHostControlVersion,
            accepted ? 1u : 0u,
            0u};
        DWORD bytes_written = 0;
        if (WriteWithTimeout(&ack, static_cast<DWORD>(sizeof(ack)), bytes_written, 250)) {
            (void)::FlushFileBuffers(pipe_);
        }
        (void)::DisconnectNamedPipe(pipe_);

        if (accepted) {
            LS_LOG_INFO(
                "Watchdog",
                "Accepted restricted terminate handle from supervised Host (pid={})",
                static_cast<unsigned long>(expected_host_pid));
            return true;
        }

        StartAccept();
        return false;
    }

private:
    void StartAccept() noexcept {
        if (pipe_ == INVALID_HANDLE_VALUE || connect_event_ == nullptr) {
            return;
        }
        (void)::ResetEvent(connect_event_);
        connect_ov_ = {};
        connect_ov_.hEvent = connect_event_;
        if (::ConnectNamedPipe(pipe_, &connect_ov_) != FALSE) {
            connect_io_pending_ = false;
            listening_ = true;
            (void)::SetEvent(connect_event_);
            return;
        }
        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            connect_io_pending_ = true;
            listening_ = true;
        } else if (err == ERROR_PIPE_CONNECTED) {
            connect_io_pending_ = false;
            listening_ = true;
            (void)::SetEvent(connect_event_);
        } else {
            connect_io_pending_ = false;
            listening_ = false;
        }
    }

    bool ReadWithTimeout(void* buf, DWORD len, DWORD& out_read, DWORD timeout_ms) noexcept {
        out_read = 0;
        if (pipe_ == INVALID_HANDLE_VALUE || io_event_ == nullptr) {
            return false;
        }
        (void)::ResetEvent(io_event_);
        OVERLAPPED ov{};
        ov.hEvent = io_event_;
        if (::ReadFile(pipe_, buf, len, &out_read, &ov) != FALSE) {
            return ::GetOverlappedResult(pipe_, &ov, &out_read, FALSE) != FALSE;
        }
        if (::GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        if (::WaitForSingleObject(io_event_, timeout_ms) != WAIT_OBJECT_0) {
            (void)::CancelIoEx(pipe_, &ov);
            DWORD dummy = 0;
            (void)::GetOverlappedResult(pipe_, &ov, &dummy, TRUE);
            return false;
        }
        return ::GetOverlappedResult(pipe_, &ov, &out_read, FALSE) != FALSE;
    }

    bool WriteWithTimeout(const void* buf, DWORD len, DWORD& out_written, DWORD timeout_ms) noexcept {
        out_written = 0;
        if (pipe_ == INVALID_HANDLE_VALUE || io_event_ == nullptr) {
            return false;
        }
        (void)::ResetEvent(io_event_);
        OVERLAPPED ov{};
        ov.hEvent = io_event_;
        if (::WriteFile(pipe_, buf, len, &out_written, &ov) != FALSE) {
            return ::GetOverlappedResult(pipe_, &ov, &out_written, FALSE) != FALSE;
        }
        if (::GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        if (::WaitForSingleObject(io_event_, timeout_ms) != WAIT_OBJECT_0) {
            (void)::CancelIoEx(pipe_, &ov);
            DWORD dummy = 0;
            (void)::GetOverlappedResult(pipe_, &ov, &dummy, TRUE);
            return false;
        }
        return ::GetOverlappedResult(pipe_, &ov, &out_written, FALSE) != FALSE;
    }

    HANDLE pipe_{INVALID_HANDLE_VALUE};
    HANDLE connect_event_{nullptr};
    HANDLE io_event_{nullptr};
    OVERLAPPED connect_ov_{};
    bool connect_io_pending_{false};
    bool listening_{false};
};

[[nodiscard]] HANDLE CreateMutexSameUser(
    const ScopedKernelSecurityAttributes& sec,
    BOOL initial_owner,
    const wchar_t* name,
    DWORD& out_last_error) noexcept {
    if (sec.sa.lpSecurityDescriptor != nullptr) {
        HANDLE h = ::CreateMutexW(const_cast<SECURITY_ATTRIBUTES*>(&sec.sa), initial_owner, name);
        out_last_error = ::GetLastError();
        if (h != nullptr || out_last_error == ERROR_ACCESS_DENIED) {
            return h;
        }
    }
    if (sec.dacl_only_sa.lpSecurityDescriptor != nullptr) {
        HANDLE h = ::CreateMutexW(
            const_cast<SECURITY_ATTRIBUTES*>(&sec.dacl_only_sa), initial_owner, name);
        out_last_error = ::GetLastError();
        if (h != nullptr || out_last_error == ERROR_ACCESS_DENIED) {
            return h;
        }
    }
    HANDLE h = ::CreateMutexW(nullptr, initial_owner, name);
    out_last_error = ::GetLastError();
    return h;
}

[[nodiscard]] HANDLE CreateEventSameUser(
    const ScopedKernelSecurityAttributes& sec,
    BOOL manual_reset,
    BOOL initial_state,
    const wchar_t* name) noexcept {
    if (sec.sa.lpSecurityDescriptor != nullptr) {
        HANDLE h = ::CreateEventW(
            const_cast<SECURITY_ATTRIBUTES*>(&sec.sa), manual_reset, initial_state, name);
        if (h != nullptr) {
            return h;
        }
    }
    if (sec.dacl_only_sa.lpSecurityDescriptor != nullptr) {
        HANDLE h = ::CreateEventW(
            const_cast<SECURITY_ATTRIBUTES*>(&sec.dacl_only_sa), manual_reset, initial_state, name);
        if (h != nullptr) {
            return h;
        }
    }
    return ::CreateEventW(nullptr, manual_reset, initial_state, name);
}

enum class WatchdogUiLang : uint8_t {
    En = 0,
    ZhCN = 1,
    ZhTW = 2,
};

WatchdogUiLang DetectWatchdogUiLang() noexcept {
    const LANGID lang_id = ::GetUserDefaultUILanguage();
    if (PRIMARYLANGID(lang_id) == LANG_CHINESE) {
        const WORD sub = SUBLANGID(lang_id);
        if (sub == SUBLANG_CHINESE_TRADITIONAL ||
            sub == SUBLANG_CHINESE_HONGKONG ||
            sub == SUBLANG_CHINESE_MACAU) {
            return WatchdogUiLang::ZhTW;
        }
        return WatchdogUiLang::ZhCN;
    }
    return WatchdogUiLang::En;
}

bool IsLiteShellAlreadyRunningInSession() noexcept {
    if (::FindWindowW(liteshell::kDesktopWindowClass, nullptr) != nullptr) {
        return true;
    }
    ::SetLastError(ERROR_SUCCESS);
    HANDLE hMutex = ::OpenMutexW(SYNCHRONIZE, FALSE, liteshell::kWatchdogMutexName);
    if (hMutex != nullptr) {
        ::CloseHandle(hMutex);
        return true;
    }
    return ::GetLastError() == ERROR_ACCESS_DENIED;
}

[[nodiscard]] bool IsCurrentWatchdogProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE || token == nullptr) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD cb = sizeof(elev);
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &cb);
    ::CloseHandle(token);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

int HandleRepairWinlogonHklmCommand() noexcept {
    liteshell::Logger::Instance().Initialize(
        L"LiteShell.Watchdog",
        liteshell::kWatchdogLogFileName,
        liteshell::kMaxWatchdogLogBytes,
        liteshell::Logger::ReadConfiguredLogLevelFromDisk());

    const bool auto_restart_ok = ShellInstaller::SetWinlogonAutoRestartShell(false);
    const bool desktop_switch_ok = ShellInstaller::SetWinlogonShellDesktopSwitchHandling(true);
    if (auto_restart_ok && desktop_switch_ok) {
        LS_LOG_INFO(
            "Installer",
            "RepairWinlogonHklm succeeded (AutoRestartShell=0, HandlesShellDesktopSwitchEvent=1)");
    } else {
        LS_LOG_WARN(
            "Installer",
            "RepairWinlogonHklm incomplete (auto_restart_ok={}, desktop_switch_ok={})",
            auto_restart_ok,
            desktop_switch_ok);
    }
    liteshell::Logger::Instance().Shutdown();
    return (auto_restart_ok && desktop_switch_ok) ? 0 : 1;
}

void RepairWinlogonHklmIfMissingViaElevation() noexcept {
    const bool desktop_switch_ok = ShellInstaller::IsWinlogonShellDesktopSwitchRegistered();
    const bool auto_restart_suppressed = ShellInstaller::IsWinlogonAutoRestartShellSuppressed();
    if (desktop_switch_ok && auto_restart_suppressed) {
        return;
    }
    if (IsCurrentWatchdogProcessElevated()) {
        LS_LOG_WARN(
            "Installer",
            "HKLM Winlogon registration still missing while elevated (desktop_switch_ok={}, auto_restart_suppressed={})",
            desktop_switch_ok,
            auto_restart_suppressed);
        return;
    }

    const std::filesystem::path self_exe = ShellInstaller::GetCurrentExecutablePath();
    if (self_exe.empty()) {
        return;
    }
    const std::wstring self_exe_w = self_exe.wstring();

    LS_LOG_INFO(
        "Installer",
        "HKLM Winlogon registration missing (desktop_switch_ok={}, auto_restart_suppressed={}); requesting elevation to repair",
        desktop_switch_ok,
        auto_restart_suppressed);

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = self_exe_w.c_str();
    sei.lpParameters = liteshell::kArgRepairWinlogonHklm;
    sei.nShow = SW_HIDE;

    bool launched = false;
    DWORD launch_err = ERROR_SUCCESS;
    {
        ScopedDynamicComApartment com_guard;
        launched = InvokeShellExecuteExDynamic(&sei);
        if (!launched) {
            launch_err = ::GetLastError();
        }
    }

    if (!launched) {
        if (launch_err == ERROR_CANCELLED) {
            LS_LOG_WARN("Installer", "User cancelled UAC for HKLM Winlogon repair");
        } else {
            LS_LOG_WARN(
                "Installer",
                "Failed to launch elevated HKLM Winlogon repair (err={})",
                static_cast<unsigned long>(launch_err));
        }
        return;
    }

    if (sei.hProcess != nullptr) {
        const DWORD wait_rc = ::WaitForSingleObject(sei.hProcess, 15000);
        if (wait_rc == WAIT_OBJECT_0) {
            DWORD exit_code = 1;
            (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
            if (exit_code == 0) {
                LS_LOG_INFO("Installer", "Elevated HKLM Winlogon repair succeeded");
            } else {
                LS_LOG_WARN(
                    "Installer",
                    "Elevated HKLM Winlogon repair failed (exit_code={})",
                    static_cast<unsigned long>(exit_code));
            }
        } else if (wait_rc == WAIT_TIMEOUT) {
            LS_LOG_WARN("Installer", "Timed out waiting for elevated HKLM Winlogon repair");
        } else {
            LS_LOG_WARN(
                "Installer",
                "WaitForSingleObject failed for elevated HKLM Winlogon repair (rc={}, err={})",
                static_cast<unsigned long>(wait_rc),
                static_cast<unsigned long>(::GetLastError()));
        }
        ::CloseHandle(sei.hProcess);
    }
}

int HandleSwitchToLiteShellCommand() noexcept {
    const WatchdogUiLang ui_lang = DetectWatchdogUiLang();

    if (IsLiteShellAlreadyRunningInSession()) {
        const wchar_t* already_msg =
            (ui_lang == WatchdogUiLang::ZhCN)
                ? L"LiteShell 已经在当前会话中运行。"
            : (ui_lang == WatchdogUiLang::ZhTW)
                ? L"LiteShell 已經在目前工作階段中執行。"
                : L"LiteShell is already running in this session.";
        ::MessageBoxW(nullptr, already_msg, L"LiteShell", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return 0;
    }

    liteshell::Logger::Instance().Initialize(
        L"LiteShell.Watchdog",
        liteshell::kWatchdogLogFileName,
        liteshell::kMaxWatchdogLogBytes,
        liteshell::Logger::ReadConfiguredLogLevelFromDisk());

    std::wstring err_msg;
    const bool ok = ShellInstaller::InstallShell(
        &err_msg,
        /*dismiss_running_explorer=*/false,
        /*defer_directory_verbs=*/true);
    if (!ok) {
        LS_LOG_ERROR(
            "Installer",
            "SwitchToLiteShell InstallShell failed: {}",
            err_msg.empty() ? std::string("unknown error") : liteshell::Logger::WideToUtf8(err_msg));
        liteshell::Logger::Instance().Shutdown();

        std::wstring fail_text;
        if (ui_lang == WatchdogUiLang::ZhCN) {
            fail_text = L"无法重新启用 LiteShell。";
        } else if (ui_lang == WatchdogUiLang::ZhTW) {
            fail_text = L"無法重新啟用 LiteShell。";
        } else {
            fail_text = L"Failed to re-enable LiteShell.";
        }
        if (!err_msg.empty()) {
            fail_text += L"\n\n";
            fail_text += err_msg;
        }
        ::MessageBoxW(nullptr, fail_text.c_str(), L"LiteShell", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return 1;
    }

    LS_LOG_INFO("Installer", "SwitchToLiteShell re-registered HKCU Winlogon\\Shell (deferred verbs)");
    RepairWinlogonHklmIfMissingViaElevation();
    liteshell::Logger::Instance().Shutdown();

    const wchar_t* prompt_msg =
        (ui_lang == WatchdogUiLang::ZhCN)
            ? L"已重新启用 LiteShell，将在下次登录时以干净环境启动。\n\n请先保存所有工作，是否立即注销以切换至 LiteShell？"
        : (ui_lang == WatchdogUiLang::ZhTW)
            ? L"已重新啟用 LiteShell，將於下次登入時以乾淨環境啟動。\n\n請先儲存所有工作，是否立即登出以切換至 LiteShell？"
            : L"LiteShell has been re-enabled and will start cleanly on next sign-in.\n\nPlease save all your work first. Sign out now to switch to LiteShell?";

    const int choice = ::MessageBoxW(
        nullptr,
        prompt_msg,
        L"LiteShell",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND);

    if (choice == IDYES) {
        if (::ExitWindowsEx(
                EWX_LOGOFF,
                SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED) == FALSE) {
            const wchar_t* logoff_fail =
                (ui_lang == WatchdogUiLang::ZhCN)
                    ? L"自动注销失败，请保存工作后手动注销并重新登录即可进入 LiteShell。"
                : (ui_lang == WatchdogUiLang::ZhTW)
                    ? L"自動登出失敗，請儲存工作後手動登出並重新登入即可進入 LiteShell。"
                    : L"Automatic sign-out failed. Please save your work and sign out manually to enter LiteShell.";
            ::MessageBoxW(nullptr, logoff_fail, L"LiteShell", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        }
    }
    return 0;
}

} // namespace

namespace {

[[nodiscard]] bool HasExecDetachedSwitch(const wchar_t* cmd_line) noexcept {
    if (cmd_line == nullptr || cmd_line[0] == L'\0') {
        return false;
    }
    constexpr wchar_t kSwitch[] = L"--exec-detached";
    constexpr size_t kSwitchLen = 15;
    const wchar_t* p = cmd_line;
    while (*p != L'\0') {
        while (*p == L' ' || *p == L'\t') {
            ++p;
        }
        if (*p == L'\0') {
            break;
        }
        const bool quoted = (*p == L'"');
        if (quoted) {
            ++p;
        }
        const wchar_t* start = p;
        while (*p != L'\0' && (quoted ? (*p != L'"') : (*p != L' ' && *p != L'\t'))) {
            ++p;
        }
        const size_t len = static_cast<size_t>(p - start);
        if (len == kSwitchLen && ::_wcsnicmp(start, kSwitch, kSwitchLen) == 0) {
            return true;
        }
        if (quoted && *p == L'"') {
            ++p;
        }
    }
    return false;
}

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE /*hInstance*/,
    _In_opt_ HINSTANCE /*hPrevInstance*/,
    _In_ LPWSTR lpCmdLine,
    _In_ int /*nShowCmd*/) {
    // 0. Harden process-wide DLL search order against CWD / binary planting hijacks
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    // Fast-path: short-lived detached launcher trampoline (`LiteShell.Watchdog.exe --exec-detached`).
    // Bypass all supervisor initialization to minimize launch latency and keep foreground activation intact.
    if (HasExecDetachedSwitch(lpCmdLine)) {
        ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        return liteshell::watchdog::MediumLaunchBridgeServer::RunDetachedLauncherFromStdHandles();
    }

    // 1. Lock working directory to System32, normalize any degraded inherited scheduling
    //    priority (e.g. Task Scheduler default Priority=7), and register crash handler
    LockWorkingDirectoryToSystem32();
    const liteshell::ProcessPriorityNormalizationResult prio_norm =
        liteshell::EnsureNormalProcessSchedulingPriority();
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    liteshell::Logger::PrepareCrashDumpsDirectory(liteshell::kMaxRetainedMiniDumps);
    ::SetUnhandledExceptionFilter(&WatchdogUnhandledExceptionFilter);

    // 2. Parse CLI management switches (--install / --defer-directory-verbs / --uninstall / --restore-explorer / --no-launch / --switch-to-liteshell / --repair-winlogon-hklm)
    bool req_install = false;
    bool req_dismiss_explorer = false;
    bool req_defer_directory_verbs = false;
    bool req_restore = false;
    bool no_launch_explorer = false;
    bool req_switch_to_liteshell = false;
    bool req_repair_winlogon_hklm = false;
    const std::vector<std::wstring> args =
        ShellInstaller::SplitCommandLineArgs(::GetCommandLineW());
    for (size_t i = 1; i < args.size(); ++i) {
        const wchar_t* arg = args[i].c_str();
        if (::_wcsicmp(arg, liteshell::kArgInstall) == 0) {
            req_install = true;
        } else if (::_wcsicmp(arg, L"--dismiss-explorer") == 0) {
            req_dismiss_explorer = true;
        } else if (::_wcsicmp(arg, L"--defer-directory-verbs") == 0) {
            req_defer_directory_verbs = true;
        } else if (::_wcsicmp(arg, liteshell::kArgUninstall) == 0 ||
                   ::_wcsicmp(arg, liteshell::kArgRestoreExplorer) == 0) {
            req_restore = true;
        } else if (::_wcsicmp(arg, liteshell::kArgNoLaunch) == 0) {
            no_launch_explorer = true;
        } else if (::_wcsicmp(arg, liteshell::kArgSwitchToLiteShell) == 0) {
            req_switch_to_liteshell = true;
        } else if (::_wcsicmp(arg, liteshell::kArgRepairWinlogonHklm) == 0) {
            req_repair_winlogon_hklm = true;
        }
    }

    if (req_repair_winlogon_hklm) {
        return HandleRepairWinlogonHklmCommand();
    }

    if (req_switch_to_liteshell) {
        return HandleSwitchToLiteShellCommand();
    }

    if (req_install) {
        liteshell::Logger::Instance().Initialize(
            L"LiteShell.Watchdog",
            liteshell::kWatchdogLogFileName,
            liteshell::kMaxWatchdogLogBytes,
            liteshell::Logger::ReadConfiguredLogLevelFromDisk());
        std::wstring err_msg;
        const bool ok = ShellInstaller::InstallShell(
            &err_msg,
            req_dismiss_explorer,
            req_defer_directory_verbs);
        if (ok) {
            LS_LOG_INFO(
                "Installer",
                "InstallShell succeeded (dismiss_explorer={}, defer_directory_verbs={})",
                req_dismiss_explorer,
                req_defer_directory_verbs);
        } else {
            LS_LOG_ERROR(
                "Installer",
                "InstallShell failed: {}",
                err_msg.empty() ? std::string("unknown error") : liteshell::Logger::WideToUtf8(err_msg));
        }
        liteshell::Logger::Instance().Shutdown();
        return ok ? 0 : 1;
    }
    if (req_restore) {
        liteshell::Logger::Instance().Initialize(
            L"LiteShell.Watchdog",
            liteshell::kWatchdogLogFileName,
            liteshell::kMaxWatchdogLogBytes,
            liteshell::Logger::ReadConfiguredLogLevelFromDisk());
        const bool ok = ShellInstaller::UninstallOrRestoreExplorer(!no_launch_explorer);
        if (ok) {
            LS_LOG_INFO("Installer", "UninstallOrRestoreExplorer succeeded (launch_explorer={})", !no_launch_explorer);
        } else {
            LS_LOG_ERROR("Installer", "UninstallOrRestoreExplorer failed");
        }
        liteshell::Logger::Instance().Shutdown();
        return ok ? 0 : 1;
    }

    // 3. Session-scoped Single-Instance Guard with Same-User + Medium-IL DACL/SACL
    ScopedKernelSecurityAttributes kernel_sec;
    DWORD mutex_err = 0;
    HANDLE watchdog_mutex =
        CreateMutexSameUser(kernel_sec, TRUE, liteshell::kWatchdogMutexName, mutex_err);
    if ((watchdog_mutex != nullptr && mutex_err == ERROR_ALREADY_EXISTS) ||
        (watchdog_mutex == nullptr && mutex_err == ERROR_ACCESS_DENIED)) {
        if (watchdog_mutex != nullptr) {
            ::CloseHandle(watchdog_mutex);
        }
        return 0;
    }

    // Primary Watchdog instance: initialize lightweight process logger
    liteshell::Logger::Instance().Initialize(
        L"LiteShell.Watchdog",
        liteshell::kWatchdogLogFileName,
        liteshell::kMaxWatchdogLogBytes,
        liteshell::Logger::ReadConfiguredLogLevelFromDisk());
    if (prio_norm.AnyRepaired()) {
        LS_LOG_INFO(
            "Watchdog",
            "Normalized degraded inherited process priority (prev_cpu=0x{:X}, prev_io={}, prev_mem={}, cpu_fixed={}, io_fixed={}, mem_fixed={}, eco_cleared={})",
            prio_norm.previous_priority_class,
            prio_norm.previous_io_priority,
            prio_norm.previous_memory_priority,
            prio_norm.cpu_restored,
            prio_norm.io_restored,
            prio_norm.memory_restored,
            prio_norm.eco_qos_cleared);
    }
    // Keep Watchdog process at NORMAL_PRIORITY_CLASS so child apps launched via
    // MediumLaunchBridgeServer inherit clean Normal priority, while elevating only
    // Watchdog's own event-driven supervisor/hotkey thread above Normal CPU-bound loads.
    (void)liteshell::ElevateInteractiveUiThreadPriority();

    // 3.5. Windows Safe Mode (SM_CLEANBOOT: 1 = Minimal, 2 = Networking) is an emergency
    //      recovery environment without GPU drivers or most system services. Hand the desktop
    //      shell cleanly back to native explorer.exe for this session while preserving
    //      HKCU Winlogon\Shell so the next normal boot resumes LiteShell seamlessly.
    const int clean_boot_mode = ::GetSystemMetrics(SM_CLEANBOOT);
    if (clean_boot_mode != 0) {
        LS_LOG_INFO(
            "Watchdog",
            "Windows Safe Mode detected (SM_CLEANBOOT={}); handing off desktop shell to native explorer.exe",
            clean_boot_mode);
        TriggerCircuitBreakerFallbackToExplorer(false);
        HANDLE switch_ev = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, L"ShellDesktopSwitchEvent");
        if (switch_ev != nullptr) {
            ::SetEvent(switch_ev);
            ::CloseHandle(switch_ev);
        }
        liteshell::Logger::Instance().Shutdown();
        if (watchdog_mutex != nullptr) {
            ::ReleaseMutex(watchdog_mutex);
            ::CloseHandle(watchdog_mutex);
        }
        return 0;
    }

    // 4. Verify co-located LiteShell.Host.exe exists; fallback immediately if missing
    const std::filesystem::path host_exe = ShellInstaller::GetCoLocatedHostExecutablePath();
    std::error_code ec;
    if (host_exe.empty() || !std::filesystem::exists(host_exe, ec)) {
        LS_LOG_ERROR("Watchdog", "Co-located LiteShell.Host.exe missing; falling back to Explorer");
        TriggerCircuitBreakerFallbackToExplorer(false);
        liteshell::Logger::Instance().Shutdown();
        if (watchdog_mutex != nullptr) {
            ::ReleaseMutex(watchdog_mutex);
            ::CloseHandle(watchdog_mutex);
        }
        return static_cast<int>(HostExitCode::FallbackToExplorer);
    }

    // Ensure Directory/Drive open verbs are synchronized if this Watchdog is the active
    // Winlogon\Shell (recovers verbs cleared during a prior session-only fallback),
    // clean up any temporary Desktop\LiteShell.lnk left from a previous Explorer fallback,
    // and ensure enabled Win11 Microsoft IMEs fall back to Win10 compatibility mode.
    ShellInstaller::EnsureDirectoryVerbsIfActiveWinlogonShell();
    ShellInstaller::RemoveDesktopSwitchShortcutIfManaged();
    ShellInstaller::ApplyWin11ImeCompatibilityFallback();

    // 5. Create Heartbeat & Log-Level Sync Auto-Reset Events & Register Kernel Emergency Hotkeys
    HANDLE heartbeat_event =
        CreateEventSameUser(kernel_sec, FALSE, FALSE, liteshell::kHeartbeatEventName);
    HANDLE log_level_sync_event =
        CreateEventSameUser(kernel_sec, FALSE, FALSE, liteshell::kLogLevelSyncEventName);
    HANDLE clean_exit_ack_event =
        CreateEventSameUser(kernel_sec, TRUE, FALSE, liteshell::kCleanExitAckEventName);

    std::string restart_chord;
    std::string fallback_chord;
    ReadCustomWatchdogHotkeysIfPresent(restart_chord, fallback_chord);

    EmergencyHotkeys emergency_hotkeys;
    emergency_hotkeys.Initialize(restart_chord, fallback_chord);

    // Initialize STA COM apartment on Watchdog's main thread BEFORE any ShellExecuteExW call
    // (required by MSDN for ShellExecuteExW and UIAccess AppInfo activation at early boot).
    ScopedDynamicComApartment com_apartment;

    // Start isolated Medium-IL CLSCTX_LOCAL_SERVER MSIX COM RPC bridge for UIAccess Host.
    liteshell::watchdog::MsixExtBridgeServer msix_ext_bridge;
    msix_ext_bridge.Start();

    // Start Medium-IL CLSID_ShellWindows & cross-UIPI OLE Drop Proxy bridge for UIAccess Host.
    liteshell::watchdog::MediumShellBridgeServer shell_bridge;
    shell_bridge.Start();

    // Start Medium-IL launch proxy so UIAccess Host launches user apps at clean Medium IL (UIAccess=0).
    liteshell::watchdog::MediumLaunchBridgeServer launch_bridge;
    launch_bridge.Start();

    // Start Medium-IL Worker broker so UIAccess Host launches LiteShell.Worker.exe at clean Medium IL (UIAccess=0).
    liteshell::watchdog::MediumWorkerBrokerServer worker_broker;
    worker_broker.Start();

    // 6. Supervisor Loop with Bounded Logon Retry & 10s / 3-Crash Sliding Window Circuit Breaker
    std::deque<uint64_t> crash_timestamps_ms;
    bool keep_supervising = true;

    wchar_t sys_dir[MAX_PATH]{};
    ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));

    auto signal_desktop_switch_failsafe = []() noexcept {
        HANDLE switch_ev = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, L"ShellDesktopSwitchEvent");
        if (switch_ev != nullptr) {
            ::SetEvent(switch_ev);
            ::CloseHandle(switch_ev);
        }
    };

    auto sleep_with_hotkey_poll = [&](uint32_t delay_ms) noexcept -> EmergencyHotkeyAction {
        const uint64_t deadline = ::GetTickCount64() + delay_ms;
        while (::GetTickCount64() < deadline) {
            const uint64_t now = ::GetTickCount64();
            const DWORD slice = static_cast<DWORD>(
                (std::min<uint64_t>)(50ULL, (deadline > now) ? (deadline - now) : 1ULL));
            (void)::MsgWaitForMultipleObjectsEx(
                0,
                nullptr,
                slice,
                QS_ALLINPUT,
                MWMO_INPUTAVAILABLE);
            const EmergencyHotkeyAction act = emergency_hotkeys.PollPendingAction();
            if (act != EmergencyHotkeyAction::None) {
                return act;
            }
        }
        return EmergencyHotkeyAction::None;
    };

    // Pin the session workspace-recovery SHM section for the entire Watchdog lifetime
    // so it survives Host crash, TerminateProcess, and polite restart handoffs.
    liteshell::workspace_recovery::WatchdogWorkspaceRecoveryPin workspace_shm_pin;
    (void)workspace_shm_pin.EnsurePinned();

    // Named pipe server receiving a strictly restricted (PROCESS_TERMINATE | SYNCHRONIZE |
    // PROCESS_QUERY_LIMITED_INFORMATION) handle from the supervised UIAccess Host.
    HostControlPipeServer host_control_pipe(kernel_sec);

    while (keep_supervising) {
        // Gracefully dismiss any running Explorer desktop/taskbar shell (posting 0x05B4 to
        // Shell_TrayWnd and waiting for Progman / GetShellWindow teardown) so LiteShell.Host.exe
        // exclusively owns SetShellWindow and Shell_TrayWnd.
        (void)ShellInstaller::GracefullyDismissExplorerShell(2500, 0);

        if (clean_exit_ack_event != nullptr) {
            (void)::ResetEvent(clean_exit_ack_event);
        }

        host_control_pipe.ArmForHostLaunch();

        PROCESS_INFORMATION pi{};
        HANDLE host_terminate_handle = nullptr;
        BOOL launched = FALSE;
        DWORD last_launch_err = 0;
        bool aborted_by_fallback_hotkey = false;

        // Bounded retry loop (up to 8 attempts over ~4s) around ShellExecuteExW + CreateProcessW.
        // Production Host embeds uiAccess="true". Calling ShellExecuteExW first lets Windows AppInfo
        // mint the Medium+UIAccess token directly without first creating a doomed CreateProcessW
        // probe process (STATUS_ELEVATION_REQUIRED / 0xC000042C) or spamming UAC/Operational #1,
        // while keeping Watchdog's PE imports free of shell32.dll and falling back to CreateProcessW
        // for -NoUIAccess / degraded environments.
        for (uint32_t attempt = 0;
             attempt < ShellInstaller::kHostLaunchMaxAttempts && !launched;
             ++attempt) {
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
            sei.lpVerb = L"open";
            sei.lpFile = host_exe.c_str();
            sei.lpParameters = nullptr;
            sei.lpDirectory = sys_dir[0] != L'\0' ? sys_dir : nullptr;
            sei.nShow = SW_SHOWNORMAL;

            if (InvokeShellExecuteExDynamic(&sei) != FALSE && sei.hProcess != nullptr) {
                pi.hProcess = sei.hProcess;
                pi.dwProcessId = ::GetProcessId(sei.hProcess);
                launched = TRUE;
            } else {
                last_launch_err = ::GetLastError();
                if (sei.hProcess != nullptr) {
                    ::CloseHandle(sei.hProcess);
                }

                std::wstring host_cmd = L"\"" + host_exe.wstring() + L"\"";

                STARTUPINFOW si{};
                si.cb = sizeof(si);
                si.dwFlags = STARTF_FORCEOFFFEEDBACK;

                launched = ::CreateProcessW(
                    host_exe.c_str(),
                    host_cmd.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    0,
                    nullptr,
                    sys_dir[0] != L'\0' ? sys_dir : nullptr,
                    &si,
                    &pi);
                if (launched == FALSE) {
                    last_launch_err = ::GetLastError();
                }
            }

            if (!launched && (attempt + 1) < ShellInstaller::kHostLaunchMaxAttempts) {
                WriteWatchdogMiniDumpAndLog(
                    nullptr,
                    0,
                    last_launch_err,
                    "host_launch_retry_backoff");
                const uint32_t wait_ms = ShellInstaller::ComputeLaunchRetryBackoffMs(attempt);
                if (sleep_with_hotkey_poll(wait_ms) == EmergencyHotkeyAction::FallbackToExplorer) {
                    aborted_by_fallback_hotkey = true;
                    break;
                }
            }
        }

        if (launched == FALSE) {
            signal_desktop_switch_failsafe();
            WriteWatchdogMiniDumpAndLog(
                nullptr,
                0,
                last_launch_err,
                aborted_by_fallback_hotkey
                    ? "host_launch_aborted_hotkey_fallback"
                    : "host_launch_exhausted_fallback_explorer");
            TriggerCircuitBreakerFallbackToExplorer(aborted_by_fallback_hotkey);
            break;
        }

        shell_bridge.SetHostProcessId(pi.dwProcessId);
        worker_broker.SetHostProcessId(pi.dwProcessId);
        LS_LOG_INFO("Watchdog", "Supervised Host launched (pid={})", static_cast<unsigned long>(pi.dwProcessId));

        const uint64_t launch_tick_ms = ::GetTickCount64();
        uint64_t last_heartbeat_tick_ms = launch_tick_ms;
        bool desktop_switch_failsafe_signaled = false;
        bool hung_warning_logged = false;
        bool forced_restart_by_hotkey = false;
        bool forced_kill_on_restart = false;
        bool forced_fallback_by_hotkey = false;

        // Monitor Host process handle + Heartbeat event + Log-Level Sync event + Control pipe + Emergency Hotkey messages
        while (true) {
            HANDLE wait_handles[4]{};
            DWORD handle_count = 0;
            const DWORD host_idx = handle_count++;
            wait_handles[host_idx] = pi.hProcess;
            DWORD hb_idx = WAIT_FAILED;
            if (heartbeat_event != nullptr) {
                hb_idx = handle_count++;
                wait_handles[hb_idx] = heartbeat_event;
            }
            DWORD log_sync_idx = WAIT_FAILED;
            if (log_level_sync_event != nullptr) {
                log_sync_idx = handle_count++;
                wait_handles[log_sync_idx] = log_level_sync_event;
            }
            DWORD ctrl_idx = WAIT_FAILED;
            if (host_terminate_handle == nullptr && host_control_pipe.IsListening()) {
                ctrl_idx = handle_count++;
                wait_handles[ctrl_idx] = host_control_pipe.GetConnectEvent();
            }

            const DWORD wait_res = ::MsgWaitForMultipleObjectsEx(
                handle_count,
                wait_handles,
                500,
                QS_ALLINPUT,
                MWMO_INPUTAVAILABLE);

            if (wait_res == WAIT_OBJECT_0 + host_idx) {
                // LiteShell.Host.exe terminated; ensure LogonUI desktop switch is never blocked
                signal_desktop_switch_failsafe();
                // Drain any trailing WM_HOTKEY that arrived concurrently with Host exit so a
                // healthy Ctrl+Alt+Shift+R never triggers a second restart on the next iteration.
                if (emergency_hotkeys.PollPendingAction() == EmergencyHotkeyAction::FallbackToExplorer) {
                    forced_fallback_by_hotkey = true;
                }
                break;
            }

            if (ctrl_idx != WAIT_FAILED && wait_res == WAIT_OBJECT_0 + ctrl_idx) {
                (void)host_control_pipe.TryHandleConnection(pi.dwProcessId, host_terminate_handle);
            }

            if (log_sync_idx != WAIT_FAILED && wait_res == WAIT_OBJECT_0 + log_sync_idx) {
                const auto prev_level = liteshell::Logger::Instance().GetLevel();
                const auto disk_level = liteshell::Logger::ReadConfiguredLogLevelFromDisk();
                if (!liteshell::Logger::Instance().HasEnvLevelOverride() &&
                    disk_level != prev_level) {
                    if (disk_level == liteshell::LogLevel::Off) {
                        LS_LOG_INFO(
                            "Watchdog",
                            "Log level hot-synced: {} -> off",
                            liteshell::LogLevelToString(prev_level));
                        (void)liteshell::Logger::Instance().ApplyConfigLevel(disk_level);
                    } else if (liteshell::Logger::Instance().ApplyConfigLevel(disk_level)) {
                        LS_LOG_INFO(
                            "Watchdog",
                            "Log level hot-synced: {} -> {}",
                            liteshell::LogLevelToString(prev_level),
                            liteshell::LogLevelToString(disk_level));
                    }
                }
            }

            const uint64_t now_ms = ::GetTickCount64();
            if (!desktop_switch_failsafe_signaled && (now_ms - launch_tick_ms) >= 3000ULL) {
                signal_desktop_switch_failsafe();
                desktop_switch_failsafe_signaled = true;
            }

            if (hb_idx != WAIT_FAILED && wait_res == WAIT_OBJECT_0 + hb_idx) {
                // Received 2000ms heartbeat signal from LiteShell.Host.exe main UI thread
                last_heartbeat_tick_ms = now_ms;
                if (hung_warning_logged) {
                    WriteWatchdogMiniDumpAndLog(
                        nullptr,
                        pi.dwProcessId,
                        0,
                        "heartbeat_recovered");
                    hung_warning_logged = false;
                }
            } else if (heartbeat_event != nullptr && !hung_warning_logged &&
                       (now_ms - last_heartbeat_tick_ms) > liteshell::kHeartbeatTimeoutMs) {
                // Passive timeout monitoring: log a single diagnostic warning without auto-killing
                // Host (avoids false kills during resume from sleep, heavy GPU/IO stall, or debugger).
                WriteWatchdogMiniDumpAndLog(
                    nullptr,
                    pi.dwProcessId,
                    0,
                    "heartbeat_timeout_detected_passive");
                hung_warning_logged = true;
            }

            const bool host_heartbeat_stalled =
                (heartbeat_event != nullptr) &&
                ((now_ms - last_heartbeat_tick_ms) > liteshell::kHeartbeatTimeoutMs);

            const EmergencyHotkeyAction hk_action = emergency_hotkeys.PollPendingAction();
            if (hk_action == EmergencyHotkeyAction::RestartHost) {
                // Ctrl+Alt+Shift+R: Request clean restart over IPC, falling back to force-kill if hung
                const bool exited_gracefully = StopSupervisedHostGracefullyOrForce(
                    pi.hProcess,
                    host_terminate_handle,
                    pi.dwProcessId,
                    L"LiteShell.Host.exe --restart",
                    ToExitCodeValue(HostExitCode::RestartRequested),
                    "emergency_restart_hung_host",
                    host_heartbeat_stalled);
                forced_restart_by_hotkey = true;
                forced_kill_on_restart = !exited_gracefully;
                break;
            }

            if (hk_action == EmergencyHotkeyAction::FallbackToExplorer) {
                // Ctrl+Alt+Shift+E: Clear Winlogon\Shell first, gracefully stop Host, and fallback to Explorer
                ShellInstaller::ClearWinlogonShellIfManaged();
                ShellInstaller::RestoreDirectoryVerbsOnly();
                WriteWatchdogMiniDumpAndLog(
                    nullptr,
                    pi.dwProcessId,
                    ToExitCodeValue(HostExitCode::FallbackToExplorer),
                    "emergency_hotkey_fallback");
                (void)StopSupervisedHostGracefullyOrForce(
                    pi.hProcess,
                    host_terminate_handle,
                    pi.dwProcessId,
                    L"LiteShell.Host.exe --fallback-explorer",
                    ToExitCodeValue(HostExitCode::FallbackToExplorer),
                    "emergency_fallback_hung_host",
                    host_heartbeat_stalled);
                forced_fallback_by_hotkey = true;
                break;
            }
        }

        DWORD raw_exit_code = 0;
        if (::GetExitCodeProcess(pi.hProcess, &raw_exit_code) == FALSE) {
            raw_exit_code = ToExitCodeValue(HostExitCode::UnhandledCrash);
        }
        const bool host_completed_polite_restart =
            !forced_kill_on_restart &&
            (raw_exit_code == ToExitCodeValue(HostExitCode::RestartRequested));

        if (forced_fallback_by_hotkey) {
            raw_exit_code = ToExitCodeValue(HostExitCode::FallbackToExplorer);
        } else if (forced_restart_by_hotkey) {
            raw_exit_code = ToExitCodeValue(HostExitCode::RestartRequested);
        } else if (raw_exit_code == ToExitCodeValue(HostExitCode::CleanExit)) {
            const bool clean_exit_verified =
                (clean_exit_ack_event == nullptr) ||
                (::WaitForSingleObject(clean_exit_ack_event, 0) == WAIT_OBJECT_0) ||
                (::GetSystemMetrics(SM_SHUTTINGDOWN) != 0);
            if (!clean_exit_verified) {
                LS_LOG_WARN(
                    "Watchdog",
                    "Host exited with code 0 without clean-exit handshake (pid={}); treating as external kill",
                    static_cast<unsigned long>(pi.dwProcessId));
                raw_exit_code = ToExitCodeValue(HostExitCode::UnhandledCrash);
            }
        }

        // Restore any windows parked on inactive workspaces unless Host itself completed
        // a polite restart (PrepareForRestart saved snapshot for seamless handoff to new Host).
        if (!host_completed_polite_restart) {
            const bool host_will_not_relaunch =
                (raw_exit_code == ToExitCodeValue(HostExitCode::CleanExit) ||
                 raw_exit_code == ToExitCodeValue(HostExitCode::FallbackToExplorer));
            RestoreWorkspaceHiddenWindowsBestEffort(host_will_not_relaunch);
        }

        // Dispatch according to 7.2.1 (2) HostExitCode Contract
        if (raw_exit_code == ToExitCodeValue(HostExitCode::CleanExit)) {
            // 0 = CleanExit: Restore any LiteShell-managed IME/TouchKeyboard settings and exit cleanly
            LS_LOG_INFO("Watchdog", "Host exited cleanly (pid={})", static_cast<unsigned long>(pi.dwProcessId));
            ShellInstaller::RestoreManagedWin11ImeSettings();
            keep_supervising = false;
        } else if (raw_exit_code == ToExitCodeValue(HostExitCode::RestartRequested)) {
            // 100 = RestartRequested: Reset sliding crash counter and immediately relaunch Host.exe
            LS_LOG_INFO("Watchdog", "Host requested restart (pid={})", static_cast<unsigned long>(pi.dwProcessId));
            crash_timestamps_ms.clear();
            keep_supervising = true;
        } else if (raw_exit_code == ToExitCodeValue(HostExitCode::FallbackToExplorer)) {
            // 101 = FallbackToExplorer (Ctrl+Alt+Shift+E, explicit user request, or fatal Host init failure):
            // Permanently clear Winlogon\Shell + Directory/Drive verbs and launch explorer.exe
            LS_LOG_WARN(
                "Watchdog",
                "Host exited with FallbackToExplorer (pid={}, hotkey={}); restoring Explorer",
                static_cast<unsigned long>(pi.dwProcessId),
                forced_fallback_by_hotkey);
            TriggerCircuitBreakerFallbackToExplorer(true);
            keep_supervising = false;
        } else if (IsUnhandledCrashExitCode(raw_exit_code)) {
            // Any other non-zero exit code: UnhandledCrash sliding window self-healing (10s / 3 times).
            // Host has already exited and written its own crash MiniDump via HostUnhandledExceptionFilter.
            WriteWatchdogMiniDumpAndLog(
                nullptr,
                pi.dwProcessId,
                raw_exit_code,
                "unhandled_crash");

            const uint64_t now_ms = ::GetTickCount64();
            while (!crash_timestamps_ms.empty() &&
                   (now_ms - crash_timestamps_ms.front()) > liteshell::kWatchdogCrashWindowMs) {
                crash_timestamps_ms.pop_front();
            }
            crash_timestamps_ms.push_back(now_ms);

            if (crash_timestamps_ms.size() < liteshell::kWatchdogMaxCrashCount) {
                // Level 2: Fewer than 3 crashes within 10s -> backoff briefly so transient logon
                // DWM/DXGI readiness issues cannot burn all 3 retries within milliseconds, then relaunch.
                const uint32_t backoff_ms =
                    ShellInstaller::ComputeCrashRestartBackoffMs(crash_timestamps_ms.size());
                if (sleep_with_hotkey_poll(backoff_ms) ==
                    EmergencyHotkeyAction::FallbackToExplorer) {
                    TriggerCircuitBreakerFallbackToExplorer(true);
                    keep_supervising = false;
                } else {
                    keep_supervising = true;
                }
            } else {
                // Level 3: >= 3 crashes within 10s -> Session-only circuit breaker fallback to explorer.exe
                // (preserves Winlogon\Shell; next logon restores Directory/Drive verbs automatically)
                WriteWatchdogMiniDumpAndLog(
                    nullptr,
                    pi.dwProcessId,
                    raw_exit_code,
                    "circuit_breaker_tripped_fallback_explorer");
                TriggerCircuitBreakerFallbackToExplorer(false);
                keep_supervising = false;
            }
        }

        shell_bridge.SetHostProcessId(0);
        worker_broker.SetHostProcessId(0);
        host_control_pipe.CancelAndDisconnect();

        if (host_terminate_handle != nullptr) {
            ::CloseHandle(host_terminate_handle);
            host_terminate_handle = nullptr;
        }
        if (pi.hThread != nullptr) {
            ::CloseHandle(pi.hThread);
        }
        if (pi.hProcess != nullptr) {
            ::CloseHandle(pi.hProcess);
        }
    }

    worker_broker.Stop();
    launch_bridge.Stop();
    shell_bridge.Stop();
    msix_ext_bridge.Stop();
    signal_desktop_switch_failsafe();
    emergency_hotkeys.Shutdown();

    if (heartbeat_event != nullptr) {
        ::CloseHandle(heartbeat_event);
    }
    if (log_level_sync_event != nullptr) {
        ::CloseHandle(log_level_sync_event);
    }
    if (clean_exit_ack_event != nullptr) {
        ::CloseHandle(clean_exit_ack_event);
    }

    if (watchdog_mutex != nullptr) {
        ::ReleaseMutex(watchdog_mutex);
        ::CloseHandle(watchdog_mutex);
    }

    liteshell::Logger::Instance().Shutdown();
    return 0;
}
