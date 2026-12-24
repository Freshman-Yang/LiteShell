#include "os/pch.h"
#include "common/ImeCompat.h"
#include "common/Logger.h"
#include "common/ProcessPriority.h"
#include "common/WorkspaceRecoveryShm.h"
#include "os/system/DriveStorageUtils.h"
#include "os/system/FileSystemUtils.h"
#include "os/services/RadioNetworkService.h"
#include "os/services/NetworkAdvancedService.h"
#include "os/services/DefenderSecurityService.h"
#include "os/services/PrivacyAccessService.h"
#include "os/services/WindowsUpdateService.h"
#include "host/ShellHostApp.h"
#include "shell_view/CloudSyncRootManager.h"
#include <dbghelp.h>

namespace {

void LockWorkingDirectoryToSystem32() noexcept {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (len > 0 && len < std::size(sys_dir)) {
        ::SetCurrentDirectoryW(sys_dir);
    }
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

// Hands off a strictly restricted handle (PROCESS_TERMINATE | SYNCHRONIZE |
// PROCESS_QUERY_LIMITED_INFORMATION) to the verified co-located LiteShell.Watchdog.exe
// supervisor so Watchdog can force-terminate a hung Host while Host keeps its native
// MediumPlus (0x2010) Mandatory Label and blocks Medium-IL injection.
void RegisterRestrictedTerminateHandleWithWatchdog() noexcept {
    const DWORD self_pid = ::GetCurrentProcessId();
    const uint32_t self_session = liteshell::host::ShellHostApp::GetCurrentSessionId();
    const std::wstring pipe_name =
        liteshell::BuildSessionWatchdogHostControlPipeName(self_session);

    HANDLE h_pipe = INVALID_HANDLE_VALUE;
    const uint64_t connect_deadline = ::GetTickCount64() + 600ULL;
    while (true) {
        h_pipe = ::CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (h_pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            // Standalone Host invocation without Watchdog supervisor.
            return;
        }
        if (err != ERROR_PIPE_BUSY || ::GetTickCount64() >= connect_deadline) {
            return;
        }
        (void)::WaitNamedPipeW(pipe_name.c_str(), 100);
    }

    struct ScopedHandle {
        HANDLE h{nullptr};
        bool is_invalid_sentinel{false};
        ~ScopedHandle() noexcept {
            if (is_invalid_sentinel) {
                if (h != INVALID_HANDLE_VALUE && h != nullptr) {
                    ::CloseHandle(h);
                }
            } else if (h != nullptr) {
                ::CloseHandle(h);
            }
        }
    };
    ScopedHandle pipe_guard{h_pipe, true};

    DWORD server_pid = 0;
    if (::GetNamedPipeServerProcessId(h_pipe, &server_pid) == FALSE ||
        server_pid == 0 ||
        server_pid == self_pid) {
        return;
    }

    DWORD server_session = 0;
    if (::ProcessIdToSessionId(server_pid, &server_session) == FALSE ||
        server_session != self_session) {
        return;
    }

    HANDLE h_watchdog = ::OpenProcess(
        PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION,
        FALSE,
        server_pid);
    if (h_watchdog == nullptr) {
        return;
    }
    ScopedHandle watchdog_guard{h_watchdog, false};

    std::wstring self_exe;
    std::wstring server_exe;
    if (!QueryWin32ImagePath(::GetCurrentProcess(), self_exe) ||
        !QueryWin32ImagePath(h_watchdog, server_exe)) {
        return;
    }
    const size_t slash_pos = self_exe.find_last_of(L'\\');
    if (slash_pos == std::wstring::npos) {
        return;
    }
    const std::wstring expected_watchdog_exe =
        self_exe.substr(0, slash_pos + 1) + liteshell::kWatchdogExecutableName;
    if (::_wcsicmp(server_exe.c_str(), expected_watchdog_exe.c_str()) != 0) {
        LS_LOG_WARN(
            "Host",
            "Rejected Watchdog control pipe peer with unexpected executable path (pid={})",
            static_cast<unsigned long>(server_pid));
        return;
    }

    std::vector<BYTE> self_sid_buf;
    std::vector<BYTE> server_sid_buf;
    if (!QueryProcessUserSidBytes(::GetCurrentProcess(), self_sid_buf) ||
        !QueryProcessUserSidBytes(h_watchdog, server_sid_buf)) {
        return;
    }
    const auto* self_user = reinterpret_cast<const TOKEN_USER*>(self_sid_buf.data());
    const auto* server_user = reinterpret_cast<const TOKEN_USER*>(server_sid_buf.data());
    if (::EqualSid(self_user->User.Sid, server_user->User.Sid) == FALSE) {
        LS_LOG_WARN(
            "Host",
            "Rejected Watchdog control pipe peer with mismatched user SID (pid={})",
            static_cast<unsigned long>(server_pid));
        return;
    }

    HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        return;
    }
    ScopedHandle io_event_guard{io_event, false};

    constexpr DWORD kRestrictedRights =
        PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION;
    HANDLE dup_in_watchdog = nullptr;
    if (::DuplicateHandle(
            ::GetCurrentProcess(),
            ::GetCurrentProcess(),
            h_watchdog,
            &dup_in_watchdog,
            kRestrictedRights,
            FALSE,
            0) == FALSE ||
        dup_in_watchdog == nullptr) {
        LS_LOG_WARN(
            "Host",
            "DuplicateHandle into Watchdog failed (pid={}, err={})",
            static_cast<unsigned long>(server_pid),
            static_cast<unsigned long>(::GetLastError()));
        return;
    }

    auto close_remote_dup = [&]() noexcept {
        (void)::DuplicateHandle(
            h_watchdog,
            dup_in_watchdog,
            nullptr,
            nullptr,
            0,
            FALSE,
            DUPLICATE_CLOSE_SOURCE);
    };

    auto overlapped_io = [&](bool is_write, void* buf, DWORD len, DWORD& out_xfer, DWORD timeout_ms) noexcept -> bool {
        out_xfer = 0;
        (void)::ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;
        const BOOL ok = is_write
            ? ::WriteFile(h_pipe, buf, len, &out_xfer, &ov)
            : ::ReadFile(h_pipe, buf, len, &out_xfer, &ov);
        if (ok != FALSE) {
            return ::GetOverlappedResult(h_pipe, &ov, &out_xfer, FALSE) != FALSE;
        }
        if (::GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        if (::WaitForSingleObject(io_event, timeout_ms) != WAIT_OBJECT_0) {
            (void)::CancelIoEx(h_pipe, &ov);
            DWORD dummy = 0;
            (void)::GetOverlappedResult(h_pipe, &ov, &dummy, TRUE);
            return false;
        }
        return ::GetOverlappedResult(h_pipe, &ov, &out_xfer, FALSE) != FALSE;
    };

    liteshell::WatchdogHostControlHandoffMessage msg{
        liteshell::kWatchdogHostControlMagic,
        liteshell::kWatchdogHostControlVersion,
        self_pid,
        0u,
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dup_in_watchdog))};
    DWORD bytes_written = 0;
    if (!overlapped_io(true, &msg, static_cast<DWORD>(sizeof(msg)), bytes_written, 500) ||
        bytes_written != sizeof(msg)) {
        close_remote_dup();
        return;
    }

    liteshell::WatchdogHostControlHandoffAck ack{};
    DWORD bytes_read = 0;
    const bool ack_ok =
        overlapped_io(false, &ack, static_cast<DWORD>(sizeof(ack)), bytes_read, 2000) &&
        bytes_read == sizeof(ack) &&
        ack.magic == liteshell::kWatchdogHostControlMagic &&
        ack.version == liteshell::kWatchdogHostControlVersion &&
        ack.accepted == 1u;
    if (!ack_ok) {
        close_remote_dup();
        LS_LOG_WARN(
            "Host",
            "Watchdog did not accept restricted terminate handle (watchdog_pid={})",
            static_cast<unsigned long>(server_pid));
        return;
    }

    LS_LOG_INFO(
        "Host",
        "Registered restricted terminate handle with Watchdog (watchdog_pid={})",
        static_cast<unsigned long>(server_pid));
}

[[nodiscard]] bool HasCommandLineSwitch(
    int argc,
    LPWSTR* argv,
    const wchar_t* switch_name) noexcept {
    if (argv == nullptr || switch_name == nullptr) {
        return false;
    }
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr && ::_wcsicmp(argv[i], switch_name) == 0) {
            return true;
        }
    }
    return false;
}

LONG WINAPI HostUnhandledExceptionFilter(EXCEPTION_POINTERS* ex_info) noexcept {
    // Immediately restore all workspace-hidden windows (including High-IL apps) in-process
    // using Host's own UIAccess=1 token without touching the heap before writing crash artifacts.
    (void)liteshell::workspace_recovery::RestoreHostHiddenWindowsNoAlloc();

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
            L"%ls\\LiteShell.Host_%04u%02u%02u_%02u%02u%02u_pid%lu_0x%08lX.dmp",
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
                HMODULE hDbgHelp =
                    ::LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (hDbgHelp != nullptr) {
                    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(
                        HANDLE,
                        DWORD,
                        HANDLE,
                        MINIDUMP_TYPE,
                        PMINIDUMP_EXCEPTION_INFORMATION,
                        PMINIDUMP_USER_STREAM_INFORMATION,
                        PMINIDUMP_CALLBACK_INFORMATION);

                    const auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
                        ::GetProcAddress(hDbgHelp, "MiniDumpWriteDump"));
                    if (write_dump != nullptr) {
                        MINIDUMP_EXCEPTION_INFORMATION mei{};
                        mei.ThreadId = ::GetCurrentThreadId();
                        mei.ExceptionPointers = ex_info;
                        mei.ClientPointers = FALSE;

                        dumped = write_dump(
                            ::GetCurrentProcess(),
                            pid,
                            hFile,
                            static_cast<MINIDUMP_TYPE>(
                                MiniDumpWithDataSegs | MiniDumpWithHandleData |
                                MiniDumpWithUnloadedModules | MiniDumpWithThreadInfo),
                            (ex_info != nullptr) ? &mei : nullptr,
                            nullptr,
                            nullptr);
                    }
                    ::FreeLibrary(hDbgHelp);
                }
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
        "Unhandled SEH exception 0x%08lX (pid=%lu, minidump=%s)",
        ex_code,
        pid,
        dumped ? "ok" : "failed");
    if (n > 0) {
        liteshell::Logger::Instance().WriteCrashSummaryBestEffort(
            std::string_view(summary, static_cast<size_t>(n)));
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

[[nodiscard]] HANDLE AcquireHostSingleInstanceMutex(
    const wchar_t* mutex_name,
    DWORD& out_last_error) noexcept {
    PSECURITY_DESCRIPTOR sd_with_il = nullptr;
    if (liteshell::host::ShellHostApp::BuildSameUserSecurityDescriptor(&sd_with_il, true)) {
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd_with_il, FALSE};
        HANDLE h = ::CreateMutexW(&sa, TRUE, mutex_name);
        out_last_error = ::GetLastError();
        ::LocalFree(sd_with_il);
        if (h != nullptr || out_last_error == ERROR_ACCESS_DENIED) {
            return h;
        }
    }

    PSECURITY_DESCRIPTOR sd_dacl_only = nullptr;
    if (liteshell::host::ShellHostApp::BuildSameUserSecurityDescriptor(&sd_dacl_only, false)) {
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd_dacl_only, FALSE};
        HANDLE h = ::CreateMutexW(&sa, TRUE, mutex_name);
        out_last_error = ::GetLastError();
        ::LocalFree(sd_dacl_only);
        if (h != nullptr || out_last_error == ERROR_ACCESS_DENIED) {
            return h;
        }
    }

    HANDLE h = ::CreateMutexW(nullptr, TRUE, mutex_name);
    out_last_error = ::GetLastError();
    return h;
}

[[nodiscard]] bool IsWatchdogActiveInSession() noexcept {
    HANDLE h = ::OpenMutexW(SYNCHRONIZE, FALSE, liteshell::kWatchdogMutexName);
    if (h != nullptr) {
        ::CloseHandle(h);
        return true;
    }
    return ::GetLastError() == ERROR_ACCESS_DENIED;
}

void ClearManagedShellRegistryEntriesFromHost() noexcept {
    // 1. Clear HKCU Winlogon\Shell if set to LiteShell
    HKEY hwinlogon = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon",
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            &hwinlogon) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(buf);
        DWORD type = 0;
        if (::RegQueryValueExW(
                hwinlogon,
                L"Shell",
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(buf),
                &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            buf[std::size(buf) - 1] = L'\0';
            std::wstring lower(buf);
            for (wchar_t& ch : lower) ch = static_cast<wchar_t>(::towlower(ch));
            if (lower.find(L"liteshell") != std::wstring::npos) {
                ::RegDeleteValueW(hwinlogon, L"Shell");
            }
        }
        ::RegCloseKey(hwinlogon);
    }

    // 2. Also check HKLM Winlogon\Shell if elevated & set to LiteShell -> reset to explorer.exe
    HKEY hklm_wl = nullptr;
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon",
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY,
            &hklm_wl) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(buf);
        DWORD type = 0;
        if (::RegQueryValueExW(
                hklm_wl,
                L"Shell",
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(buf),
                &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            buf[std::size(buf) - 1] = L'\0';
            std::wstring lower(buf);
            for (wchar_t& ch : lower) ch = static_cast<wchar_t>(::towlower(ch));
            if (lower.find(L"liteshell") != std::wstring::npos) {
                constexpr wchar_t kDefaultShell[] = L"explorer.exe";
                ::RegSetValueExW(
                    hklm_wl,
                    L"Shell",
                    0,
                    REG_SZ,
                    reinterpret_cast<const BYTE*>(kDefaultShell),
                    sizeof(kDefaultShell));
            }
        }
        const DWORD auto_restart = 1;
        (void)::RegSetValueExW(
            hklm_wl,
            L"AutoRestartShell",
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&auto_restart),
            sizeof(auto_restart));
        ::RegCloseKey(hklm_wl);
    }

    // 3. Remove LiteShell-managed shell verb overrides
    auto remove_verb = [](const wchar_t* cmd_sub_key,
                          const wchar_t* shell_sub_key,
                          const wchar_t* verb_name) noexcept {
        bool cmd_was_managed = false;
        HKEY hkey = nullptr;
        if (::RegOpenKeyExW(HKEY_CURRENT_USER, cmd_sub_key, 0, KEY_QUERY_VALUE, &hkey) == ERROR_SUCCESS) {
            DWORD marker = 0;
            DWORD size = sizeof(marker);
            DWORD type = 0;
            const LSTATUS st = ::RegQueryValueExW(
                hkey, L"LiteShellManaged", nullptr, &type, reinterpret_cast<LPBYTE>(&marker), &size);
            ::RegCloseKey(hkey);
            if (st == ERROR_SUCCESS && type == REG_DWORD && marker == 1u) {
                cmd_was_managed = true;
            }
        }
        if (cmd_was_managed) {
            ::RegDeleteTreeW(HKEY_CURRENT_USER, cmd_sub_key);
        }

        HKEY hshell = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                shell_sub_key,
                0,
                KEY_QUERY_VALUE | KEY_SET_VALUE,
                &hshell) == ERROR_SUCCESS) {
            if (cmd_was_managed && verb_name != nullptr && verb_name[0] != L'\0') {
                const std::wstring verb_sub_key = std::wstring(shell_sub_key) + L"\\" + verb_name;
                bool verb_was_managed = false;
                HKEY hverb = nullptr;
                if (::RegOpenKeyExW(
                        HKEY_CURRENT_USER, verb_sub_key.c_str(), 0, KEY_QUERY_VALUE, &hverb) == ERROR_SUCCESS) {
                    DWORD verb_marker = 0;
                    DWORD verb_cb = sizeof(verb_marker);
                    DWORD verb_type = 0;
                    verb_was_managed =
                        (::RegQueryValueExW(
                             hverb,
                             L"LiteShellManaged",
                             nullptr,
                             &verb_type,
                             reinterpret_cast<LPBYTE>(&verb_marker),
                             &verb_cb) == ERROR_SUCCESS &&
                         verb_type == REG_DWORD &&
                         verb_marker == 1u);
                    ::RegCloseKey(hverb);
                }
                if (verb_was_managed) {
                    ::RegDeleteTreeW(HKEY_CURRENT_USER, verb_sub_key.c_str());
                } else {
                    ::RegDeleteKeyW(hshell, verb_name);
                }
            }

            DWORD shell_marker = 0;
            DWORD shell_marker_cb = sizeof(shell_marker);
            DWORD shell_marker_type = 0;
            const bool shell_was_managed =
                (::RegQueryValueExW(
                     hshell,
                     L"LiteShellManaged",
                     nullptr,
                     &shell_marker_type,
                     reinterpret_cast<LPBYTE>(&shell_marker),
                     &shell_marker_cb) == ERROR_SUCCESS &&
                 shell_marker_type == REG_DWORD &&
                 shell_marker == 1u);
            if (shell_was_managed) {
                ::RegDeleteValueW(hshell, nullptr);
                ::RegDeleteValueW(hshell, L"LiteShellManaged");
            }

            bool delete_empty_shell_key = false;
            if (cmd_was_managed || shell_was_managed) {
                DWORD subkey_count = 0;
                DWORD value_count = 0;
                if (::RegQueryInfoKeyW(
                        hshell,
                        nullptr,
                        nullptr,
                        nullptr,
                        &subkey_count,
                        nullptr,
                        nullptr,
                        &value_count,
                        nullptr,
                        nullptr,
                        nullptr,
                        nullptr) == ERROR_SUCCESS &&
                    subkey_count == 0 &&
                    value_count == 0) {
                    delete_empty_shell_key = true;
                }
            }
            ::RegCloseKey(hshell);

            if (delete_empty_shell_key) {
                ::RegDeleteKeyW(HKEY_CURRENT_USER, shell_sub_key);
            }
        }
    };
    remove_verb(
        L"Software\\Classes\\Directory\\shell\\open\\command",
        L"Software\\Classes\\Directory\\shell",
        L"open");
    remove_verb(
        L"Software\\Classes\\Directory\\shell\\explore\\command",
        L"Software\\Classes\\Directory\\shell",
        L"explore");
    remove_verb(
        L"Software\\Classes\\Drive\\shell\\open\\command",
        L"Software\\Classes\\Drive\\shell",
        L"open");
    remove_verb(
        L"Software\\Classes\\Drive\\shell\\explore\\command",
        L"Software\\Classes\\Drive\\shell",
        L"explore");
    remove_verb(
        L"Software\\Classes\\CompressedFolder\\shell\\open\\command",
        L"Software\\Classes\\CompressedFolder\\shell",
        L"open");
    remove_verb(
        L"Software\\Classes\\CompressedFolder\\shell\\explore\\command",
        L"Software\\Classes\\CompressedFolder\\shell",
        L"explore");
    remove_verb(
        L"Software\\Classes\\Windows.IsoFile\\shell\\open\\command",
        L"Software\\Classes\\Windows.IsoFile\\shell",
        L"open");
    remove_verb(
        L"Software\\Classes\\Windows.IsoFile\\shell\\mount\\command",
        L"Software\\Classes\\Windows.IsoFile\\shell",
        L"mount");
    remove_verb(
        L"Software\\Classes\\Windows.VhdFile\\shell\\open\\command",
        L"Software\\Classes\\Windows.VhdFile\\shell",
        L"open");
    remove_verb(
        L"Software\\Classes\\Windows.VhdFile\\shell\\mount\\command",
        L"Software\\Classes\\Windows.VhdFile\\shell",
        L"mount");
    (void)liteshell::ime_compat::RestoreManagedImeAtRoot(HKEY_CURRENT_USER, true);
}

[[nodiscard]] bool IsPidExplorerInSession(DWORD pid, DWORD target_session_id) noexcept {
    if (pid == 0) {
        return false;
    }
    DWORD proc_session = 0;
    if (::ProcessIdToSessionId(pid, &proc_session) != FALSE && proc_session != target_session_id) {
        return false;
    }
    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hproc == nullptr) {
        return false;
    }
    wchar_t img[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(img));
    bool match = false;
    if (::QueryFullProcessImageNameW(hproc, 0, img, &len) != FALSE && len > 0) {
        const std::wstring base = std::filesystem::path(std::wstring_view(img, len)).filename().wstring();
        match = (::_wcsicmp(base.c_str(), L"explorer.exe") == 0);
    }
    ::CloseHandle(hproc);
    return match;
}

[[nodiscard]] bool IsCurrentProcessTokenElevated() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD cb = 0;
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &cb);
    ::CloseHandle(token);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

[[nodiscard]] bool SpawnExplorerProcessMediumIl() noexcept {
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::filesystem::path explorer_path =
        (len > 0 && len < std::size(win_dir))
            ? (std::filesystem::path(win_dir) / L"explorer.exe")
            : std::filesystem::path(L"C:\\Windows\\explorer.exe");

    const DWORD self_session = liteshell::host::ShellHostApp::GetCurrentSessionId();

    if (IsCurrentProcessTokenElevated()) {
        // De-elevate by duplicating the standard interactive user token from sihost.exe / taskhostw.exe
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (::Process32FirstW(snap, &pe) != FALSE) {
                do {
                    DWORD sess = 0;
                    if (pe.th32ProcessID == 0 ||
                        (::ProcessIdToSessionId(pe.th32ProcessID, &sess) != FALSE && sess != self_session)) {
                        continue;
                    }
                    if (::_wcsicmp(pe.szExeFile, L"sihost.exe") != 0 &&
                        ::_wcsicmp(pe.szExeFile, L"taskhostw.exe") != 0 &&
                        ::_wcsicmp(pe.szExeFile, L"ctfmon.exe") != 0) {
                        continue;
                    }
                    HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (hp == nullptr) continue;
                    HANDLE htok = nullptr;
                    if (::OpenProcessToken(hp, TOKEN_DUPLICATE | TOKEN_QUERY, &htok)) {
                        TOKEN_ELEVATION te{};
                        DWORD cb = 0;
                        if (::GetTokenInformation(htok, TokenElevation, &te, sizeof(te), &cb) &&
                            te.TokenIsElevated == 0) {
                            HANDLE primary_tok = nullptr;
                            if (::DuplicateTokenEx(
                                    htok,
                                    TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
                                        TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                                    nullptr,
                                    SecurityImpersonation,
                                    TokenPrimary,
                                    &primary_tok)) {
                                std::wstring cmd = L"\"" + explorer_path.wstring() + L"\"";
                                STARTUPINFOW si{};
                                si.cb = sizeof(si);
                                PROCESS_INFORMATION pi{};
                                const BOOL launched = ::CreateProcessWithTokenW(
                                    primary_tok,
                                    0,
                                    explorer_path.c_str(),
                                    cmd.data(),
                                    0,
                                    nullptr,
                                    win_dir[0] != L'\0' ? win_dir : nullptr,
                                    &si,
                                    &pi);
                                ::CloseHandle(primary_tok);
                                if (launched != FALSE) {
                                    ::CloseHandle(pi.hThread);
                                    ::CloseHandle(pi.hProcess);
                                    ::CloseHandle(htok);
                                    ::CloseHandle(hp);
                                    ::CloseHandle(snap);
                                    return true;
                                }
                            }
                        }
                        ::CloseHandle(htok);
                    }
                    ::CloseHandle(hp);
                } while (::Process32NextW(snap, &pe) != FALSE);
            }
            ::CloseHandle(snap);
        }
    }

    std::wstring cmd = L"\"" + explorer_path.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(
            explorer_path.c_str(),
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            win_dir[0] != L'\0' ? win_dir : nullptr,
            &si,
            &pi) != FALSE) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

void EnsureNativeExplorerTaskbarFromStandaloneHost() noexcept {
    const DWORD self_session = liteshell::host::ShellHostApp::GetCurrentSessionId();

    // Restore full monitor work areas before Explorer starts
    std::vector<RECT> mon_rects;
    ::EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* vec = reinterpret_cast<std::vector<RECT>*>(lp);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hmon, &mi)) vec->push_back(mi.rcMonitor);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&mon_rects));
    for (RECT rc : mon_rects) {
        ::SystemParametersInfoW(SPI_SETWORKAREA, 0, &rc, 0);
    }
    ::SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);

    // Wait until our own Shell_TrayWnd / GetShellWindow are fully released
    for (int i = 0; i < 40; ++i) {
        const HWND tray = ::FindWindowW(L"Shell_TrayWnd", nullptr);
        if (tray != nullptr) {
            DWORD pid = 0;
            ::GetWindowThreadProcessId(tray, &pid);
            if (IsPidExplorerInSession(pid, self_session)) {
                return; // Healthy native Explorer taskbar is already running!
            }
        }
        const HWND shell_wnd = ::GetShellWindow();
        bool shell_clear = (shell_wnd == nullptr);
        if (!shell_clear) {
            DWORD spid = 0;
            ::GetWindowThreadProcessId(shell_wnd, &spid);
            shell_clear = IsPidExplorerInSession(spid, self_session);
        }
        if (tray == nullptr && shell_clear) {
            break;
        }
        ::Sleep(50);
    }

    // Terminate headless explorer.exe (/factory COM surrogates) when Shell_TrayWnd is absent
    for (int pass = 0; pass < 2; ++pass) {
        bool found_headless = false;
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (::Process32FirstW(snap, &pe) != FALSE) {
                do {
                    DWORD sess = 0;
                    if (pe.th32ProcessID == 0 ||
                        (::ProcessIdToSessionId(pe.th32ProcessID, &sess) != FALSE && sess != self_session)) {
                        continue;
                    }
                    if (::_wcsicmp(pe.szExeFile, L"explorer.exe") == 0) {
                        found_headless = true;
                        HANDLE hp = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                        if (hp != nullptr) {
                            ::TerminateProcess(hp, 1);
                            ::WaitForSingleObject(hp, 500);
                            ::CloseHandle(hp);
                        }
                    }
                } while (::Process32NextW(snap, &pe) != FALSE);
            }
            ::CloseHandle(snap);
        }
        if (!found_headless) break;
        ::Sleep(150);
    }

    // Launch Explorer and verify Shell_TrayWnd appears
    for (int attempt = 0; attempt < 2; ++attempt) {
        (void)SpawnExplorerProcessMediumIl();
        for (int wait_i = 0; wait_i < 25; ++wait_i) {
            ::Sleep(100);
            const HWND tray = ::FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray != nullptr) {
                DWORD pid = 0;
                ::GetWindowThreadProcessId(tray, &pid);
                if (IsPidExplorerInSession(pid, self_session)) {
                    return;
                }
            }
        }
    }
}

void RelaunchStandaloneHost() noexcept {
    try {
        wchar_t self_exe[MAX_PATH * 2]{};
        const DWORD len = ::GetModuleFileNameW(nullptr, self_exe, static_cast<DWORD>(std::size(self_exe)));
        if (len == 0 || len >= std::size(self_exe)) {
            return;
        }
        wchar_t sys_dir[MAX_PATH]{};
        ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"open";
        sei.lpFile = self_exe;
        sei.lpParameters = L"--wait-prev-exit";
        sei.lpDirectory = sys_dir[0] != L'\0' ? sys_dir : nullptr;
        sei.nShow = SW_SHOWNORMAL;
        (void)::ShellExecuteExW(&sei);
    } catch (...) {
    }
}

// ============================================================================
// Process-Level Exit Dead-Man's Switch (Zero steady-state overhead)
// Ensures emergency hotkeys (Ctrl+Alt+Shift+E / R) and host shutdowns NEVER
// stall on a black screen even if UI/worker threads deadlock in COM/DCOM/RPC.
// ============================================================================
constexpr DWORD kUrgentExitDeadManTimeoutMs = 1500;
constexpr DWORD kPoliteExitDeadManTimeoutMs = 2500;
constexpr DWORD kFinalRescueGraceTimeoutMs = 8000;
constexpr wchar_t kArgWaitPrevExit[] = L"--wait-prev-exit";

std::atomic<uint32_t> g_deadman_exit_code{
    liteshell::ToExitCodeValue(liteshell::HostExitCode::CleanExit)};
std::atomic<bool> g_deadman_urgent{false};
std::atomic<bool> g_deadman_spawned{false};
std::atomic<HANDLE> g_deadman_wake_event{nullptr};
// 0 = Running or in Shutdown/OleUninitialize
// 1 = Main thread reached final post-shutdown rescue cleanly
// 2 = Dead-man's switch timed out and claimed emergency termination
std::atomic<int> g_final_rescue_stage{0};

[[nodiscard]] constexpr int GetHostExitCodePriority(uint32_t code) noexcept {
    if (code == liteshell::ToExitCodeValue(liteshell::HostExitCode::FallbackToExplorer)) {
        return 3;
    }
    if (code == liteshell::ToExitCodeValue(liteshell::HostExitCode::RestartRequested)) {
        return 2;
    }
    return 1;
}

[[nodiscard]] uint32_t UpgradeExitCodeValue(uint32_t current, uint32_t candidate) noexcept {
    return (GetHostExitCodePriority(candidate) >= GetHostExitCodePriority(current))
               ? candidate
               : current;
}

void UpgradeAtomicExitCode(std::atomic<uint32_t>& target, uint32_t candidate) noexcept {
    uint32_t cur = target.load(std::memory_order_acquire);
    while (GetHostExitCodePriority(candidate) >= GetHostExitCodePriority(cur)) {
        if (cur == candidate) {
            return;
        }
        if (target.compare_exchange_weak(
                cur,
                candidate,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return;
        }
    }
}

[[nodiscard]] bool DoesCurrentProcessStillOwnShellWindows() noexcept {
    const DWORD self_pid = ::GetCurrentProcessId();
    const HWND tray = ::FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray != nullptr) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(tray, &pid);
        if (pid == self_pid) {
            return true;
        }
    }
    const HWND shell_wnd = ::GetShellWindow();
    if (shell_wnd != nullptr) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(shell_wnd, &pid);
        if (pid == self_pid) {
            return true;
        }
    }
    return false;
}

void SpawnDetachedExplorerFallbackFromHungHost() noexcept {
    // 1. Prefer co-located LiteShell.Watchdog.exe --restore-explorer (uiAccess="false", zero COM,
    //    waits out-of-process for our TerminateProcess window teardown before launching Explorer).
    wchar_t self_exe[MAX_PATH * 2]{};
    const DWORD self_len =
        ::GetModuleFileNameW(nullptr, self_exe, static_cast<DWORD>(std::size(self_exe)));
    if (self_len > 0 && self_len < std::size(self_exe)) {
        std::error_code ec;
        const std::filesystem::path wd_path =
            std::filesystem::path(std::wstring_view(self_exe, self_len)).parent_path() /
            liteshell::kWatchdogExecutableName;
        if (std::filesystem::exists(wd_path, ec)) {
            wchar_t sys_dir[MAX_PATH]{};
            ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
            std::wstring cmd = L"\"" + wd_path.wstring() + L"\" " + liteshell::kArgRestoreExplorer;
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (::CreateProcessW(
                    wd_path.c_str(),
                    cmd.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    CREATE_NEW_PROCESS_GROUP,
                    nullptr,
                    sys_dir[0] != L'\0' ? sys_dir : nullptr,
                    &si,
                    &pi) != FALSE) {
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
                return;
            }
        }
    }

    // 2. Standalone fallback without LiteShell.Watchdog.exe:
    //    If our desktop/taskbar windows were already destroyed during Shutdown(), spawn Explorer directly.
    if (!DoesCurrentProcessStillOwnShellWindows()) {
        EnsureNativeExplorerTaskbarFromStandaloneHost();
        return;
    }

    // 3. UI thread is deadlocked while still holding SetShellWindow/Shell_TrayWnd without Watchdog.exe:
    //    Spawn a hidden 1-second delayed explorer.exe launcher so Explorer starts AFTER TerminateProcess.
    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    wchar_t win_dir[MAX_PATH]{};
    const UINT win_len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::filesystem::path cmd_exe =
        (sys_len > 0 && sys_len < std::size(sys_dir))
            ? (std::filesystem::path(sys_dir) / L"cmd.exe")
            : std::filesystem::path(L"C:\\Windows\\System32\\cmd.exe");
    const std::filesystem::path explorer_exe =
        (win_len > 0 && win_len < std::size(win_dir))
            ? (std::filesystem::path(win_dir) / L"explorer.exe")
            : std::filesystem::path(L"C:\\Windows\\explorer.exe");

    std::wstring delayed_cmd =
        L"\"" + cmd_exe.wstring() + L"\" /d /c \"ping -n 2 127.0.0.1 >nul & \"" +
        explorer_exe.wstring() + L"\"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(
            cmd_exe.c_str(),
            delayed_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
            nullptr,
            win_len > 0 ? win_dir : nullptr,
            &si,
            &pi) != FALSE) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
}

DWORD WINAPI ExitDeadManThreadProc(LPVOID /*param*/) noexcept {
    const uint64_t start_ms = ::GetTickCount64();

    while (true) {
        const bool is_urgent = g_deadman_urgent.load(std::memory_order_acquire);
        const uint64_t budget_ms =
            is_urgent ? kUrgentExitDeadManTimeoutMs : kPoliteExitDeadManTimeoutMs;
        const uint64_t now_ms = ::GetTickCount64();
        if (now_ms >= start_ms && (now_ms - start_ms) >= budget_ms) {
            break;
        }
        const DWORD remaining = static_cast<DWORD>(budget_ms - (now_ms - start_ms));
        HANDLE wake_ev = g_deadman_wake_event.load(std::memory_order_acquire);
        if (!is_urgent && wake_ev != nullptr) {
            (void)::WaitForSingleObject(wake_ev, remaining);
        } else {
            ::Sleep(remaining);
        }
    }

    int expected_stage = 0;
    if (!g_final_rescue_stage.compare_exchange_strong(
            expected_stage, 2, std::memory_order_acq_rel)) {
        // Main thread already reached post-shutdown rescue cleanly; allow bounded grace to finish
        ::Sleep(kFinalRescueGraceTimeoutMs);
        ::TerminateProcess(
            ::GetCurrentProcess(),
            g_deadman_exit_code.load(std::memory_order_acquire));
        return 0;
    }

    const uint32_t exit_code = g_deadman_exit_code.load(std::memory_order_acquire);

    if (exit_code == liteshell::ToExitCodeValue(liteshell::HostExitCode::FallbackToExplorer)) {
        (void)liteshell::workspace_recovery::RestoreHostHiddenWindowsNoAlloc();
        ClearManagedShellRegistryEntriesFromHost();
        if (!IsWatchdogActiveInSession()) {
            SpawnDetachedExplorerFallbackFromHungHost();
        }
    } else if (exit_code == liteshell::ToExitCodeValue(liteshell::HostExitCode::RestartRequested)) {
        if (!IsWatchdogActiveInSession()) {
            (void)liteshell::workspace_recovery::RestoreHostHiddenWindowsNoAlloc();
            RelaunchStandaloneHost();
        }
    } else if (exit_code == liteshell::ToExitCodeValue(liteshell::HostExitCode::CleanExit)) {
        liteshell::host::ShellHostApp::SignalWatchdogCleanExitAck();
        (void)liteshell::workspace_recovery::RestoreHostHiddenWindowsNoAlloc();
        if (!liteshell::host::ShellHostApp::ShouldPreserveImeOnCleanExit()) {
            (void)liteshell::ime_compat::RestoreManagedImeAtRoot(HKEY_CURRENT_USER, true);
        }
    } else {
        (void)liteshell::workspace_recovery::RestoreHostHiddenWindowsNoAlloc();
    }

    liteshell::Logger::Instance().WriteCrashSummaryBestEffort(
        "Exit dead-man switch triggered TerminateProcess");
    ::TerminateProcess(::GetCurrentProcess(), exit_code);
    return 0;
}

void ArmProcessExitDeadManSwitch(
    liteshell::HostExitCode exit_code,
    bool urgent_hotkey) noexcept {
    UpgradeAtomicExitCode(g_deadman_exit_code, liteshell::ToExitCodeValue(exit_code));

    if (urgent_hotkey || exit_code != liteshell::HostExitCode::CleanExit) {
        g_deadman_urgent.store(true, std::memory_order_release);
        if (HANDLE ev = g_deadman_wake_event.load(std::memory_order_acquire); ev != nullptr) {
            ::SetEvent(ev);
        }
    }

    if (!g_deadman_spawned.exchange(true, std::memory_order_acq_rel)) {
        HANDLE ev = ::CreateEventW(
            nullptr,
            TRUE,
            g_deadman_urgent.load(std::memory_order_acquire) ? TRUE : FALSE,
            nullptr);
        if (ev != nullptr) {
            g_deadman_wake_event.store(ev, std::memory_order_release);
            if (g_deadman_urgent.load(std::memory_order_acquire)) {
                ::SetEvent(ev);
            }
        }

        HANDLE hthread = ::CreateThread(
            nullptr,
            0,
            &ExitDeadManThreadProc,
            nullptr,
            0,
            nullptr);
        if (hthread != nullptr) {
            ::SetThreadPriority(hthread, THREAD_PRIORITY_HIGHEST);
            ::CloseHandle(hthread);
        } else {
            g_deadman_spawned.store(false, std::memory_order_release);
        }
    }
}

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE /*hInstance*/,
    _In_opt_ HINSTANCE /*hPrevInstance*/,
    _In_ LPWSTR /*lpCmdLine*/,
    _In_ int /*nShowCmd*/) {
    // 0. Harden process-wide DLL search order against CWD / binary planting hijacks
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    // 1. Lock working directory to %SystemRoot%\System32 to never block USB drive ejection
    LockWorkingDirectoryToSystem32();

    // 1.5 One-shot elevated helper mode (`LiteShell.Host.exe --net-apply ...`)
    // Exits immediately after executing the single requested network action (zero UI/mutex/service).
    {
        const LPCWSTR early_cmd_line = ::GetCommandLineW();
        int early_argc = 0;
        LPWSTR* early_argv = ::CommandLineToArgvW(early_cmd_line, &early_argc);
        if (early_argv != nullptr && early_argc >= 2 && early_argv[1] != nullptr) {
            if (::_wcsicmp(early_argv[1], L"--net-apply") == 0) {
                const int rc = liteshell::os::RadioNetworkService::ExecuteElevatedNetApplyCommand(
                    early_argc,
                    early_argv);
                ::LocalFree(early_argv);
                return rc;
            }
            if (::_wcsicmp(early_argv[1], L"--net-adv") == 0) {
                const int rc = liteshell::os::ExecuteElevatedNetAdvCommand(
                    early_argc,
                    early_argv);
                ::LocalFree(early_argv);
                return rc;
            }
            if (::_wcsicmp(early_argv[1], L"--defender-op") == 0) {
                const int rc = liteshell::os::ExecuteElevatedDefenderOpCommand(
                    early_argc,
                    early_argv);
                ::LocalFree(early_argv);
                return rc;
            }
            if (::_wcsicmp(early_argv[1], L"--privacy-op") == 0) {
                const int rc = liteshell::os::PrivacyAccessService::ExecuteElevatedPrivacyOpCommand(
                    early_argc,
                    early_argv);
                ::LocalFree(early_argv);
                return rc;
            }
            if (::_wcsicmp(early_argv[1], L"--wu-op") == 0) {
                const int rc = liteshell::os::ExecuteElevatedWindowsUpdateOpCommand(
                    early_argc,
                    early_argv);
                ::LocalFree(early_argv);
                return rc;
            }
            if (::_wcsicmp(early_argv[1], L"--vdisk-op") == 0) {
                const int rc = liteshell::os::DriveStorageUtils::ExecuteElevatedVirtualDiskOpCommand(
                    early_argc,
                    early_argv);
                ::LocalFree(early_argv);
                return rc;
            }
        }
        if (early_argv != nullptr) {
            ::LocalFree(early_argv);
        }
    }

    // 2. Enable Per-Monitor DPI Awareness V2, Cloud Files placeholder visibility & Crash MiniDump handler
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    (void)liteshell::shell_view::CloudSyncRootManager::EnsurePlaceholderVisibilityEnabled();
    liteshell::Logger::PrepareCrashDumpsDirectory(liteshell::kMaxRetainedMiniDumps);
    ::SetUnhandledExceptionFilter(&HostUnhandledExceptionFilter);

    // 3. Parse CLI arguments
    const LPCWSTR full_cmd_line = ::GetCommandLineW();
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(full_cmd_line, &argc);
    if (argv != nullptr && HasCommandLineSwitch(argc, argv, L"--restore-workspaces-only")) {
        ::LocalFree(argv);
        (void)liteshell::workspace_recovery::RestoreHiddenWindowsFromShmEx();
        return 0;
    }
    const bool wait_prev_exit =
        (argv != nullptr) && HasCommandLineSwitch(argc, argv, kArgWaitPrevExit);
    if (argv != nullptr) {
        ::LocalFree(argv);
    }

    // 4. Acquire Single-Instance Mutex (handling both ERROR_ALREADY_EXISTS and cross-IL ERROR_ACCESS_DENIED).
    const wchar_t* mutex_name = liteshell::kHostMutexName;
    DWORD mutex_err = 0;
    HANDLE instance_mutex = AcquireHostSingleInstanceMutex(mutex_name, mutex_err);
    if (wait_prev_exit) {
        for (int retry = 0;
             retry < 40 &&
             ((instance_mutex != nullptr && mutex_err == ERROR_ALREADY_EXISTS) ||
              (instance_mutex == nullptr && mutex_err == ERROR_ACCESS_DENIED));
             ++retry) {
            if (instance_mutex != nullptr) {
                ::CloseHandle(instance_mutex);
                instance_mutex = nullptr;
            }
            ::Sleep(50);
            instance_mutex = AcquireHostSingleInstanceMutex(mutex_name, mutex_err);
        }
    }
    if ((instance_mutex != nullptr && mutex_err == ERROR_ALREADY_EXISTS) ||
        (instance_mutex == nullptr && mutex_err == ERROR_ACCESS_DENIED)) {
        // Secondary invocation: forward CLI (e.g. /select,<path> or folder path) via Named Pipe IPC
        if (full_cmd_line != nullptr) {
            (void)liteshell::host::ShellHostApp::ForwardCommandLineToPrimaryInstance(
                full_cmd_line);
        }
        if (instance_mutex != nullptr) {
            ::CloseHandle(instance_mutex);
        }
        return static_cast<int>(liteshell::HostExitCode::CleanExit);
    }

    // 5. Initialize per-process lightweight logger (primary Host instance only)
    liteshell::Logger::Instance().Initialize(
        L"LiteShell.Host",
        liteshell::kHostLogFileName,
        liteshell::kMaxHostLogBytes,
        liteshell::Logger::ReadConfiguredLogLevelFromDisk());

    // Register a strictly restricted (PROCESS_TERMINATE | SYNCHRONIZE |
    // PROCESS_QUERY_LIMITED_INFORMATION) handle with the verified co-located Watchdog
    // supervisor while keeping Host's native MediumPlus Mandatory Label intact.
    RegisterRestrictedTerminateHandleWithWatchdog();

    // Normalize any degraded inherited scheduling priority (CPU/IO/Memory/EcoQoS) back to Normal
    // so child processes and background ThreadPool workers inherit clean Normal priority, and
    // elevate only the event-driven main UI thread to AboveNormal (base 9) to stay responsive
    // under 100%-CPU Normal workloads without starving DWM/Audio or hurting ARM64 idle power.
    const liteshell::ProcessPriorityNormalizationResult prio_norm =
        liteshell::EnsureNormalProcessSchedulingPriority();
    if (prio_norm.AnyRepaired()) {
        LS_LOG_INFO(
            "Host",
            "Normalized degraded inherited process priority (prev_cpu=0x{:X}, prev_io={}, prev_mem={}, cpu_fixed={}, io_fixed={}, mem_fixed={}, eco_cleared={})",
            prio_norm.previous_priority_class,
            prio_norm.previous_io_priority,
            prio_norm.previous_memory_priority,
            prio_norm.cpu_restored,
            prio_norm.io_restored,
            prio_norm.memory_restored,
            prio_norm.eco_qos_cleared);
    }
    (void)liteshell::ElevateInteractiveUiThreadPriority();

    // 6. Initialize STA COM & OLE for main UI thread
    const HRESULT ole_hr = ::OleInitialize(nullptr);
    const bool ole_initialized = SUCCEEDED(ole_hr);
    if (!ole_initialized) {
        LS_LOG_WARN("Host", "OleInitialize failed (hr=0x{:08X})", static_cast<uint32_t>(ole_hr));
    }

    // Order system shutdown so user apps terminate before the shell host
    ::SetProcessShutdownParameters(0x100, SHUTDOWN_NORETRY);

    // 7. Initialize & run ShellHostApp
    liteshell::host::ShellHostApp::SetExitDeadManSwitchCallback(&ArmProcessExitDeadManSwitch);
    uint32_t exit_code = liteshell::ToExitCodeValue(liteshell::HostExitCode::CleanExit);
    {
        liteshell::host::ShellHostApp app;
        if (app.Initialize(full_cmd_line != nullptr ? full_cmd_line : L"")) {
            exit_code = app.RunMessageLoop();
            app.Shutdown();
        } else {
            LS_LOG_ERROR("Host", "ShellHostApp::Initialize failed; requesting FallbackToExplorer");
            exit_code = liteshell::ToExitCodeValue(liteshell::HostExitCode::FallbackToExplorer);
        }
    }

    if (ole_initialized) {
        ::OleUninitialize();
    }

    if (instance_mutex != nullptr) {
        ::ReleaseMutex(instance_mutex);
        ::CloseHandle(instance_mutex);
    }

    int expected_rescue_stage = 0;
    if (!g_final_rescue_stage.compare_exchange_strong(
            expected_rescue_stage, 1, std::memory_order_acq_rel)) {
        // Dead-man's switch already claimed emergency exit; do not race post-shutdown recovery.
        ::Sleep(INFINITE);
    }
    exit_code = UpgradeExitCodeValue(
        exit_code, g_deadman_exit_code.load(std::memory_order_acquire));

    // 7. Post-shutdown rescue handling when fallback or restart was requested (e.g. Ctrl+Alt+Shift+E / R)
    if (exit_code == liteshell::ToExitCodeValue(liteshell::HostExitCode::FallbackToExplorer)) {
        ClearManagedShellRegistryEntriesFromHost();
        if (!IsWatchdogActiveInSession()) {
            EnsureNativeExplorerTaskbarFromStandaloneHost();
        }
    } else if (exit_code == liteshell::ToExitCodeValue(liteshell::HostExitCode::RestartRequested)) {
        if (!IsWatchdogActiveInSession()) {
            RelaunchStandaloneHost();
        }
    } else if (exit_code == liteshell::ToExitCodeValue(liteshell::HostExitCode::CleanExit)) {
        liteshell::host::ShellHostApp::SignalWatchdogCleanExitAck();
        if (!liteshell::host::ShellHostApp::ShouldPreserveImeOnCleanExit()) {
            (void)liteshell::ime_compat::RestoreManagedImeAtRoot(HKEY_CURRENT_USER, true);
        }
    }

    LS_LOG_INFO("Host", "Process exiting (exit_code={})", exit_code);
    liteshell::Logger::Instance().Shutdown();

    if (g_deadman_spawned.load(std::memory_order_acquire)) {
        // Bypass CRT exit() / DLL detach hangs when detached LaunchAsync threads are still blocked in DCOM.
        ::TerminateProcess(::GetCurrentProcess(), exit_code);
    }

    return static_cast<int>(exit_code);
}
