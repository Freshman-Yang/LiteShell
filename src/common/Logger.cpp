#include "Logger.h"

#include "Constants.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <vector>

namespace liteshell {
namespace {

struct LoggerState {
    SRWLOCK lock = SRWLOCK_INIT;
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    HANDLE rotate_mutex = nullptr;
    std::wstring process_name;
    std::wstring log_file_name;
    std::wstring log_path;
    uint64_t max_file_bytes = kMaxHostLogBytes;
    uint64_t current_bytes = 0;
    bool initialized = false;
    bool banner_written = false;
};

wchar_t g_cached_crash_dumps_dir[1024]{};
std::atomic<bool> g_cached_crash_dumps_dir_ready{false};
thread_local uint32_t g_slow_op_suppress_depth = 0;

[[nodiscard]] double QueryQpcMsPerTick() noexcept {
    static const double ms_per_tick = []() noexcept -> double {
        LARGE_INTEGER freq{};
        if (!::QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
            return 0.0;
        }
        return 1000.0 / static_cast<double>(freq.QuadPart);
    }();
    return ms_per_tick;
}

[[nodiscard]] DWORD CurrentProcessIdCached() noexcept {
    static const DWORD pid = ::GetCurrentProcessId();
    return pid;
}

[[nodiscard]] std::string_view ExtractSourceBasename(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0') {
        return {};
    }
    const std::string_view sv(path);
    const size_t slash = sv.find_last_of("\\/");
    return (slash != std::string_view::npos) ? sv.substr(slash + 1) : sv;
}

[[nodiscard]] std::string FormatLocalTimezoneOffset() {
    TIME_ZONE_INFORMATION tzi{};
    const DWORD tz_id = ::GetTimeZoneInformation(&tzi);
    if (tz_id == TIME_ZONE_ID_INVALID) {
        return "+00:00";
    }
    LONG bias_min = tzi.Bias;
    if (tz_id == TIME_ZONE_ID_DAYLIGHT) {
        bias_min += tzi.DaylightBias;
    } else if (tz_id == TIME_ZONE_ID_STANDARD) {
        bias_min += tzi.StandardBias;
    }
    // Win32 Bias satisfies: UTC = local + bias => local offset from UTC = -bias.
    const int offset_min = -static_cast<int>(bias_min);
    const char sign = (offset_min >= 0) ? '+' : '-';
    const int abs_min = (offset_min >= 0) ? offset_min : -offset_min;
    return std::format("{}{:02}:{:02}", sign, abs_min / 60, abs_min % 60);
}

[[nodiscard]] HANDLE CreateRotateMutexForFile(std::wstring_view log_file_name) noexcept {
    if (log_file_name.empty()) {
        return nullptr;
    }
    std::wstring mutex_name = L"Local\\LiteShell_LogRotate_";
    for (wchar_t ch : log_file_name) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-' || ch == L'.') {
            mutex_name.push_back(static_cast<wchar_t>(::towlower(ch)));
        } else {
            mutex_name.push_back(L'_');
        }
    }

    // Build Same-User + Medium-IL security descriptor so Medium-IL Watchdog/Worker,
    // UIAccess Host, and Elevated CLI invocations can synchronize on the same mutex.
    PSECURITY_DESCRIPTOR sd = nullptr;
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) && token != nullptr) {
        DWORD needed = 0;
        (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (needed > 0) {
            std::vector<uint8_t> buf(needed);
            if (::GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
                const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
                LPWSTR sid_str = nullptr;
                if (user->User.Sid != nullptr && ::ConvertSidToStringSidW(user->User.Sid, &sid_str)) {
                    std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;";
                    sddl += sid_str;
                    sddl += L")S:(ML;;NW;;;ME)";
                    ::LocalFree(sid_str);
                    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                            sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
                        sd = nullptr;
                    }
                }
            }
        }
        ::CloseHandle(token);
    }

    HANDLE h = nullptr;
    if (sd != nullptr) {
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
        h = ::CreateMutexW(&sa, FALSE, mutex_name.c_str());
        ::LocalFree(sd);
    }
    if (h == nullptr) {
        h = ::CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    }
    return h;
}

LoggerState& State() noexcept {
    static LoggerState s;
    return s;
}

[[nodiscard]] char AsciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] bool EqualsAsciiI(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string_view TrimAscii(std::string_view sv) noexcept {
    size_t start = 0;
    while (start < sv.size() &&
           (sv[start] == ' ' || sv[start] == '\t' || sv[start] == '\r' || sv[start] == '\n')) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start &&
           (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n')) {
        --end;
    }
    return sv.substr(start, end - start);
}

[[nodiscard]] std::wstring GetExecutableDirectory() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    const size_t slash = buf.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        buf.resize(slash);
    }
    return buf;
}

[[nodiscard]] bool PathExistsW(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    return ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

[[nodiscard]] bool IsPortableMode() {
    const std::wstring exe_dir = GetExecutableDirectory();
    if (exe_dir.empty()) {
        return false;
    }
    return PathExistsW(exe_dir + L"\\" + kPortableFlagFileName);
}

[[nodiscard]] std::wstring GetEnvVarW(const wchar_t* name) {
    const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1) {
        return {};
    }
    std::wstring val(needed, L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, val.data(), needed);
    if (written == 0 || written >= needed) {
        return {};
    }
    val.resize(written);
    return val;
}

bool EnsureDirectoryRecursive(const std::wstring& dir) {
    if (dir.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }

    size_t pos = 0;
    // Skip drive prefix like "C:\" or UNC prefix "\\server\share\"
    if (dir.size() >= 3 && dir[1] == L':' && (dir[2] == L'\\' || dir[2] == L'/')) {
        pos = 3;
    } else if (dir.size() >= 2 && dir[0] == L'\\' && dir[1] == L'\\') {
        pos = dir.find(L'\\', 2);
        if (pos != std::wstring::npos) {
            pos = dir.find(L'\\', pos + 1);
            if (pos != std::wstring::npos) {
                ++pos;
            }
        }
    }

    while (pos != std::wstring::npos && pos <= dir.size()) {
        const size_t next = dir.find_first_of(L"\\/", pos);
        const std::wstring sub = (next == std::wstring::npos) ? dir : dir.substr(0, next);
        if (!sub.empty()) {
            const DWORD sub_attrs = ::GetFileAttributesW(sub.c_str());
            if (sub_attrs == INVALID_FILE_ATTRIBUTES) {
                if (!::CreateDirectoryW(sub.c_str(), nullptr)) {
                    const DWORD err = ::GetLastError();
                    if (err != ERROR_ALREADY_EXISTS) {
                        return false;
                    }
                }
            }
        }
        if (next == std::wstring::npos) {
            break;
        }
        pos = next + 1;
    }

    const DWORD final_attrs = ::GetFileAttributesW(dir.c_str());
    return final_attrs != INVALID_FILE_ATTRIBUTES && (final_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

[[nodiscard]] const char* LevelTag(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Error: return "ERROR";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Off:
        default:              return "OFF  ";
    }
}

[[nodiscard]] const char* CurrentArchName() noexcept {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    return "x64";
#else
    return "x86";
#endif
}

[[nodiscard]] std::string QueryOsVersionString() {
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr) {
        const auto rtl_get_version =
            reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
        if (rtl_get_version != nullptr) {
            RTL_OSVERSIONINFOW osvi{};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (rtl_get_version(&osvi) == 0) {
                return std::format(
                    "{}.{}.{}",
                    osvi.dwMajorVersion,
                    osvi.dwMinorVersion,
                    osvi.dwBuildNumber);
            }
        }
    }
    return "unknown";
}

void QueryTokenFlags(bool& out_uiaccess, bool& out_elevated) noexcept {
    out_uiaccess = false;
    out_elevated = false;
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return;
    }
    DWORD uiaccess = 0;
    DWORD ret_len = 0;
    if (::GetTokenInformation(token, TokenUIAccess, &uiaccess, sizeof(uiaccess), &ret_len)) {
        out_uiaccess = (uiaccess != 0);
    }
    TOKEN_ELEVATION elev{};
    if (::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret_len)) {
        out_elevated = (elev.TokenIsElevated != 0);
    }
    ::CloseHandle(token);
}

void CloseFileLocked(LoggerState& st) noexcept {
    if (st.file_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(st.file_handle);
        st.file_handle = INVALID_HANDLE_VALUE;
    }
}

void WriteRawBytesLocked(LoggerState& st, const char* data, size_t size, bool flush) noexcept {
    if (st.file_handle == INVALID_HANDLE_VALUE || data == nullptr || size == 0) {
        return;
    }
    DWORD written = 0;
    if (::WriteFile(st.file_handle, data, static_cast<DWORD>(size), &written, nullptr)) {
        st.current_bytes += written;
    }
    if (flush) {
        ::FlushFileBuffers(st.file_handle);
    }
}

std::string BuildSessionBanner(const LoggerState& st, LogLevel current_level) {
    SYSTEMTIME now{};
    ::GetLocalTime(&now);

    bool uiaccess = false;
    bool elevated = false;
    QueryTokenFlags(uiaccess, elevated);
    const bool portable = IsPortableMode();
    const std::string proc_utf8 = Logger::WideToUtf8(st.process_name);
    const std::string os_ver = QueryOsVersionString();
    const std::string tz_offset = FormatLocalTimezoneOffset();

#ifdef LITESHELL_VERSION_STR
    const char* version_str = LITESHELL_VERSION_STR;
#else
    const char* version_str = "0.0.0";
#endif

    return std::format(
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} === Session Start: {} v{} ({}) pid={} os={} tz={} uiaccess={} elevated={} portable={} level={} ===\r\n",
        now.wYear,
        now.wMonth,
        now.wDay,
        now.wHour,
        now.wMinute,
        now.wSecond,
        now.wMilliseconds,
        proc_utf8,
        version_str,
        CurrentArchName(),
        static_cast<unsigned long>(CurrentProcessIdCached()),
        os_ver,
        tz_offset,
        uiaccess ? 1 : 0,
        elevated ? 1 : 0,
        portable ? 1 : 0,
        LogLevelToString(current_level));
}

bool OpenLogFileLocked(LoggerState& st) {
    if (st.log_path.empty()) {
        return false;
    }
    const size_t slash = st.log_path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        (void)EnsureDirectoryRecursive(st.log_path.substr(0, slash));
    }

    HANDLE h = ::CreateFileW(
        st.log_path.c_str(),
        FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER sz{};
    if (::GetFileSizeEx(h, &sz) && sz.QuadPart >= 0) {
        st.current_bytes = static_cast<uint64_t>(sz.QuadPart);
    } else {
        st.current_bytes = 0;
    }
    st.file_handle = h;
    return true;
}

// Detects whether the currently open handle was unlinked or renamed away (e.g. rotated to .old
// by a peer process sharing watchdog.log or worker.log) and refreshes st.current_bytes from disk.
[[nodiscard]] bool IsOpenLogHandleStaleLocked(LoggerState& st) noexcept {
    if (st.file_handle == INVALID_HANDLE_VALUE || st.log_file_name.empty()) {
        return false;
    }

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!::GetFileInformationByHandle(st.file_handle, &bhfi)) {
        return true;
    }
    if (bhfi.nNumberOfLinks == 0) {
        return true;
    }
    st.current_bytes =
        (static_cast<uint64_t>(bhfi.nFileSizeHigh) << 32) | static_cast<uint64_t>(bhfi.nFileSizeLow);

    wchar_t final_path[1024]{};
    const DWORD len = ::GetFinalPathNameByHandleW(
        st.file_handle,
        final_path,
        static_cast<DWORD>(std::size(final_path)),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (len == 0 || len >= std::size(final_path)) {
        return false;
    }
    const std::wstring_view path_view(final_path, len);
    const size_t slash = path_view.find_last_of(L"\\/");
    const std::wstring_view leaf =
        (slash != std::wstring_view::npos) ? path_view.substr(slash + 1) : path_view;
    return !EqualsCaseInsensitiveAsciiW(leaf, st.log_file_name);
}

void ReopenIfHandleStaleLocked(LoggerState& st) {
    if (st.file_handle != INVALID_HANDLE_VALUE && IsOpenLogHandleStaleLocked(st)) {
        CloseFileLocked(st);
        st.current_bytes = 0;
        (void)OpenLogFileLocked(st);
    }
}

void RotateIfOversizedLocked(LoggerState& st) {
    if (st.file_handle == INVALID_HANDLE_VALUE || st.max_file_bytes == 0) {
        return;
    }
    if (st.current_bytes < st.max_file_bytes) {
        return;
    }

    bool mutex_held = false;
    if (st.rotate_mutex != nullptr) {
        const DWORD wait_res = ::WaitForSingleObject(st.rotate_mutex, 1000);
        mutex_held = (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_ABANDONED);
    }

    auto release_mutex = [&]() noexcept {
        if (mutex_held && st.rotate_mutex != nullptr) {
            (void)::ReleaseMutex(st.rotate_mutex);
            mutex_held = false;
        }
    };

    // Re-check whether a peer process already rotated/replaced the file while we waited.
    if (IsOpenLogHandleStaleLocked(st)) {
        CloseFileLocked(st);
        st.current_bytes = 0;
        (void)OpenLogFileLocked(st);
        release_mutex();
        return;
    }

    // Re-check actual file size on disk in case another process truncated or rotated the log.
    LARGE_INTEGER actual_sz{};
    if (::GetFileSizeEx(st.file_handle, &actual_sz) && actual_sz.QuadPart >= 0) {
        st.current_bytes = static_cast<uint64_t>(actual_sz.QuadPart);
        if (st.current_bytes < st.max_file_bytes) {
            release_mutex();
            return;
        }
    }

    CloseFileLocked(st);
    const std::wstring old_path = st.log_path + L".old";
    const BOOL moved = ::MoveFileExW(
        st.log_path.c_str(),
        old_path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!moved) {
        // Fallback if an idle peer process still holds an old handle on .old:
        // truncate the active log in-place so disk usage never grows unbounded.
        HANDLE trunc_h = ::CreateFileW(
            st.log_path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (trunc_h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER zero{};
            (void)::SetFilePointerEx(trunc_h, zero, nullptr, FILE_BEGIN);
            (void)::SetEndOfFile(trunc_h);
            ::CloseHandle(trunc_h);
        }
    }

    st.current_bytes = 0;
    (void)OpenLogFileLocked(st);
    release_mutex();
}

void EnsureReadyAndBannerLocked(LoggerState& st, LogLevel current_level) {
    if (st.file_handle == INVALID_HANDLE_VALUE) {
        if (!OpenLogFileLocked(st)) {
            return;
        }
    } else {
        ReopenIfHandleStaleLocked(st);
    }
    RotateIfOversizedLocked(st);
    if (!st.banner_written && st.file_handle != INVALID_HANDLE_VALUE) {
        const std::string banner = BuildSessionBanner(st, current_level);
        WriteRawBytesLocked(st, banner.data(), banner.size(), false);
        st.banner_written = true;
    }
}

void MirrorToDebuggerIfPresent(std::string_view line) noexcept {
    if (!::IsDebuggerPresent() || line.empty()) {
        return;
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
    if (needed <= 0) {
        return;
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (::MultiByteToWideChar(
            CP_UTF8, 0, line.data(), static_cast<int>(line.size()), wide.data(), needed) > 0) {
        ::OutputDebugStringW(wide.c_str());
    }
}

bool TryDeleteFileWithSize(const std::wstring& path, ClearLogsResult& result) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    const uint64_t sz =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    if (::DeleteFileW(path.c_str())) {
        ++result.removed_files;
        result.freed_bytes += sz;
        return true;
    }
    return false;
}

void DeleteOrTruncatePossiblySharedLog(const std::wstring& path, ClearLogsResult& result) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return;
    }
    const uint64_t sz =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);

    // Probe exclusive access first: if no peer process holds the file, delete cleanly.
    HANDLE exclusive = ::CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (exclusive != INVALID_HANDLE_VALUE) {
        ::CloseHandle(exclusive);
        if (::DeleteFileW(path.c_str())) {
            ++result.removed_files;
            result.freed_bytes += sz;
        }
        return;
    }

    // Peer process (e.g., Watchdog) currently holds it open with FILE_SHARE_WRITE:
    // truncate in-place so its FILE_APPEND_DATA handle seamlessly resumes at offset 0.
    HANDLE shared = ::CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (shared != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER zero{};
        if (::SetFilePointerEx(shared, zero, nullptr, FILE_BEGIN) && ::SetEndOfFile(shared)) {
            if (sz > 0) {
                ++result.truncated_files;
                result.freed_bytes += sz;
            }
        }
        ::CloseHandle(shared);
    }
}

} // namespace

LogLevel ParseLogLevel(std::string_view text) noexcept {
    const std::string_view t = TrimAscii(text);
    if (EqualsAsciiI(t, "off") || EqualsAsciiI(t, "none") || EqualsAsciiI(t, "disabled")) {
        return LogLevel::Off;
    }
    if (EqualsAsciiI(t, "error") || EqualsAsciiI(t, "err")) {
        return LogLevel::Error;
    }
    if (EqualsAsciiI(t, "warn") || EqualsAsciiI(t, "warning")) {
        return LogLevel::Warn;
    }
    if (EqualsAsciiI(t, "debug") || EqualsAsciiI(t, "trace")) {
        return LogLevel::Debug;
    }
    return LogLevel::Info;
}

std::string NormalizeLogLevelString(std::string_view text) {
    return LogLevelToString(ParseLogLevel(text));
}

const char* LogLevelToString(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Off:   return "off";
        case LogLevel::Error: return "error";
        case LogLevel::Warn:  return "warn";
        case LogLevel::Info:  return "info";
        case LogLevel::Debug: return "debug";
        default:              return "info";
    }
}

Logger& Logger::Instance() noexcept {
    static Logger instance;
    return instance;
}

void Logger::Initialize(
    std::wstring_view process_name,
    std::wstring_view log_file_name,
    uint64_t max_file_bytes,
    LogLevel initial_level) {
    const std::optional<LogLevel> env_override = ReadEnvLogLevelOverride();
    const LogLevel effective_level = env_override.value_or(initial_level);

    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    CloseFileLocked(st);
    if (st.rotate_mutex != nullptr) {
        ::CloseHandle(st.rotate_mutex);
        st.rotate_mutex = nullptr;
    }

    st.process_name.assign(process_name.begin(), process_name.end());
    st.log_file_name.assign(log_file_name.begin(), log_file_name.end());
    st.max_file_bytes = (max_file_bytes > 0) ? max_file_bytes : kMaxHostLogBytes;
    st.current_bytes = 0;
    st.banner_written = false;
    st.initialized = true;
    st.rotate_mutex = CreateRotateMutexForFile(st.log_file_name);

    const std::wstring logs_dir = ResolveLogsDirectory();
    if (!logs_dir.empty() && !st.log_file_name.empty()) {
        st.log_path = logs_dir + L"\\" + st.log_file_name;
    } else {
        st.log_path.clear();
    }

    env_level_override_.store(env_override.has_value(), std::memory_order_relaxed);
    level_.store(static_cast<uint8_t>(effective_level), std::memory_order_relaxed);
    if (effective_level != LogLevel::Off) {
        EnsureReadyAndBannerLocked(st, effective_level);
    }
    ::ReleaseSRWLockExclusive(&st.lock);
}

void Logger::SetLevel(LogLevel level) {
    level_.store(static_cast<uint8_t>(level), std::memory_order_relaxed);
    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    if (level == LogLevel::Off) {
        CloseFileLocked(st);
    }
    ::ReleaseSRWLockExclusive(&st.lock);
}

bool Logger::ApplyConfigLevel(LogLevel level) {
    if (HasEnvLevelOverride()) {
        return false;
    }
    if (GetLevel() == level) {
        return false;
    }
    SetLevel(level);
    return true;
}

void Logger::Log(LogLevel level, std::string_view tag, std::string_view message) {
    if (!IsEnabled(level)) {
        return;
    }

    SYSTEMTIME now{};
    ::GetLocalTime(&now);
    const DWORD pid = CurrentProcessIdCached();
    const DWORD tid = ::GetCurrentThreadId();

    // Format single-line entry outside the lock; sanitize embedded newlines.
    std::string clean_msg;
    clean_msg.reserve(message.size());
    for (char ch : message) {
        if (ch == '\r' || ch == '\n') {
            if (!clean_msg.empty() && clean_msg.back() != ' ') {
                clean_msg.push_back(' ');
            }
        } else {
            clean_msg.push_back(ch);
        }
    }

    const std::string line = std::format(
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} [{}] [pid:{} tid:{}] [{}] {}\r\n",
        now.wYear,
        now.wMonth,
        now.wDay,
        now.wHour,
        now.wMinute,
        now.wSecond,
        now.wMilliseconds,
        LevelTag(level),
        static_cast<unsigned long>(pid),
        static_cast<unsigned long>(tid),
        tag.empty() ? std::string_view("App") : tag,
        clean_msg);

    MirrorToDebuggerIfPresent(line);

    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    if (st.initialized && IsEnabled(level)) {
        EnsureReadyAndBannerLocked(st, GetLevel());
        const bool should_flush = (level == LogLevel::Error);
        WriteRawBytesLocked(st, line.data(), line.size(), should_flush);
    }
    ::ReleaseSRWLockExclusive(&st.lock);
}

void Logger::LogW(LogLevel level, std::string_view tag, std::wstring_view message) {
    if (!IsEnabled(level)) {
        return;
    }
    Log(level, tag, WideToUtf8(message));
}

void Logger::LogWithLocation(
    LogLevel level,
    std::string_view tag,
    std::source_location loc,
    std::string_view message) {
    if (!IsEnabled(level)) {
        return;
    }
    const std::string_view file = ExtractSourceBasename(loc.file_name());
    if (file.empty() || loc.line() == 0) {
        Log(level, tag, message);
        return;
    }
    Log(level, tag, std::format("({}:{}) {}", file, loc.line(), message));
}

void Logger::LogWWithLocation(
    LogLevel level,
    std::string_view tag,
    std::source_location loc,
    std::wstring_view message) {
    if (!IsEnabled(level)) {
        return;
    }
    LogWithLocation(level, tag, loc, WideToUtf8(message));
}

void Logger::Flush() {
    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    if (st.file_handle != INVALID_HANDLE_VALUE) {
        ::FlushFileBuffers(st.file_handle);
    }
    ::ReleaseSRWLockExclusive(&st.lock);
}

void Logger::Shutdown() {
    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    if (st.file_handle != INVALID_HANDLE_VALUE && st.banner_written) {
        SYSTEMTIME now{};
        ::GetLocalTime(&now);
        const std::string footer = std::format(
            "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} === Session End: {} pid={} ===\r\n",
            now.wYear,
            now.wMonth,
            now.wDay,
            now.wHour,
            now.wMinute,
            now.wSecond,
            now.wMilliseconds,
            WideToUtf8(st.process_name),
            static_cast<unsigned long>(::GetCurrentProcessId()));
        WriteRawBytesLocked(st, footer.data(), footer.size(), true);
    }
    CloseFileLocked(st);
    if (st.rotate_mutex != nullptr) {
        ::CloseHandle(st.rotate_mutex);
        st.rotate_mutex = nullptr;
    }
    st.initialized = false;
    st.banner_written = false;
    ::ReleaseSRWLockExclusive(&st.lock);
}

void Logger::WriteCrashSummaryBestEffort(std::string_view message) noexcept {
    if (message.empty()) {
        return;
    }
    auto& st = State();
    if (!::TryAcquireSRWLockExclusive(&st.lock)) {
        return;
    }

    if (st.file_handle != INVALID_HANDLE_VALUE) {
        SYSTEMTIME now{};
        ::GetLocalTime(&now);

        char buf[512]{};
        const int prefix_len = std::snprintf(
            buf,
            sizeof(buf),
            "%04u-%02u-%02u %02u:%02u:%02u.%03u [ERROR] [pid:%lu tid:%lu] [Crash] ",
            static_cast<unsigned>(now.wYear),
            static_cast<unsigned>(now.wMonth),
            static_cast<unsigned>(now.wDay),
            static_cast<unsigned>(now.wHour),
            static_cast<unsigned>(now.wMinute),
            static_cast<unsigned>(now.wSecond),
            static_cast<unsigned>(now.wMilliseconds),
            static_cast<unsigned long>(CurrentProcessIdCached()),
            static_cast<unsigned long>(::GetCurrentThreadId()));

        if (prefix_len > 0 && static_cast<size_t>(prefix_len) < sizeof(buf) - 4) {
            size_t pos = static_cast<size_t>(prefix_len);
            const size_t max_msg = sizeof(buf) - pos - 3;
            const size_t copy_len = (message.size() < max_msg) ? message.size() : max_msg;
            for (size_t i = 0; i < copy_len; ++i) {
                const char ch = message[i];
                buf[pos++] = (ch == '\r' || ch == '\n') ? ' ' : ch;
            }
            buf[pos++] = '\r';
            buf[pos++] = '\n';

            DWORD written = 0;
            (void)::WriteFile(st.file_handle, buf, static_cast<DWORD>(pos), &written, nullptr);
            (void)::FlushFileBuffers(st.file_handle);
        }
    }

    ::ReleaseSRWLockExclusive(&st.lock);
}

ClearLogsResult Logger::ClearLogsAndDumps() {
    ClearLogsResult result{};
    const std::wstring logs_dir = ResolveLogsDirectory();
    const std::wstring dumps_dir = ResolveDumpsDirectory();

    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    CloseFileLocked(st);
    st.current_bytes = 0;
    st.banner_written = false;

    if (!logs_dir.empty()) {
        // Delete own log and all rotated backups.
        if (!st.log_path.empty()) {
            (void)TryDeleteFileWithSize(st.log_path, result);
            (void)TryDeleteFileWithSize(st.log_path + L".old", result);
        }

        const std::wstring host_log = logs_dir + L"\\" + kHostLogFileName;
        const std::wstring watchdog_log = logs_dir + L"\\" + kWatchdogLogFileName;
        const std::wstring worker_log = logs_dir + L"\\" + kWorkerLogFileName;
        if (host_log != st.log_path) {
            DeleteOrTruncatePossiblySharedLog(host_log, result);
            (void)TryDeleteFileWithSize(host_log + L".old", result);
        }
        if (watchdog_log != st.log_path) {
            DeleteOrTruncatePossiblySharedLog(watchdog_log, result);
            (void)TryDeleteFileWithSize(watchdog_log + L".old", result);
        }
        if (worker_log != st.log_path) {
            DeleteOrTruncatePossiblySharedLog(worker_log, result);
            (void)TryDeleteFileWithSize(worker_log + L".old", result);
        }
    }

    if (!dumps_dir.empty()) {
        // Remove legacy watchdog_recovery.log if present from older builds.
        (void)TryDeleteFileWithSize(dumps_dir + L"\\watchdog_recovery.log", result);
        (void)TryDeleteFileWithSize(dumps_dir + L"\\watchdog_recovery.log.old", result);

        // Remove all *.dmp crash dumps.
        const std::wstring pattern = dumps_dir + L"\\*.dmp";
        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &ffd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    (void)TryDeleteFileWithSize(dumps_dir + L"\\" + ffd.cFileName, result);
                }
            } while (::FindNextFileW(hFind, &ffd));
            ::FindClose(hFind);
        }
    }

    ::ReleaseSRWLockExclusive(&st.lock);
    return result;
}

std::wstring Logger::ResolveLocalStateDirectory() {
    const std::wstring exe_dir = GetExecutableDirectory();
    if (!exe_dir.empty() && PathExistsW(exe_dir + L"\\" + kPortableFlagFileName)) {
        return exe_dir;
    }
    const std::wstring local_app_data = GetEnvVarW(L"LOCALAPPDATA");
    if (!local_app_data.empty()) {
        return local_app_data + L"\\" + kAppDataDirName;
    }
    return exe_dir;
}

std::wstring Logger::ResolveLogsDirectory() {
    const std::wstring root = ResolveLocalStateDirectory();
    if (root.empty()) {
        return {};
    }
    return root + L"\\" + kLogsSubDirName;
}

std::wstring Logger::ResolveDumpsDirectory() {
    const std::wstring root = ResolveLocalStateDirectory();
    if (root.empty()) {
        return {};
    }
    return root + L"\\" + kDumpsSubDirName;
}

std::wstring Logger::EnsureLogsDirectory() {
    const std::wstring dir = ResolveLogsDirectory();
    if (!dir.empty()) {
        (void)EnsureDirectoryRecursive(dir);
    }
    return dir;
}

std::wstring Logger::EnsureDumpsDirectory() {
    const std::wstring dir = ResolveDumpsDirectory();
    if (!dir.empty()) {
        (void)EnsureDirectoryRecursive(dir);
    }
    return dir;
}

std::optional<LogLevel> Logger::ReadEnvLogLevelOverride() {
    const std::wstring env_override = GetEnvVarW(L"LITESHELL_LOG_LEVEL");
    if (env_override.empty()) {
        return std::nullopt;
    }
    const std::string utf8 = WideToUtf8(env_override);
    if (TrimAscii(utf8).empty()) {
        return std::nullopt;
    }
    return ParseLogLevel(utf8);
}

LogLevel Logger::ReadConfiguredLogLevelFromDisk() {
    if (const std::optional<LogLevel> env_override = ReadEnvLogLevelOverride();
        env_override.has_value()) {
        return *env_override;
    }

    std::wstring config_path;
    const std::wstring exe_dir = GetExecutableDirectory();
    if (!exe_dir.empty() && PathExistsW(exe_dir + L"\\" + kPortableFlagFileName)) {
        config_path = exe_dir + L"\\" + kConfigSubDirName + L"\\" + kConfigTomlFileName;
    } else {
        const std::wstring roaming = GetEnvVarW(L"APPDATA");
        if (!roaming.empty()) {
            config_path = roaming + L"\\" + kAppDataDirName + L"\\" + kConfigSubDirName + L"\\" +
                          kConfigTomlFileName;
        }
    }
    if (config_path.empty()) {
        return LogLevel::Info;
    }

    HANDLE h = ::CreateFileW(
        config_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return LogLevel::Info;
    }

    constexpr DWORD kMaxScanBytes = 65536;
    std::string content(kMaxScanBytes, '\0');
    DWORD bytes_read = 0;
    const BOOL ok = ::ReadFile(h, content.data(), kMaxScanBytes, &bytes_read, nullptr);
    ::CloseHandle(h);
    if (!ok || bytes_read == 0) {
        return LogLevel::Info;
    }
    content.resize(bytes_read);

    bool in_general = false;
    size_t pos = 0;
    while (pos < content.size()) {
        size_t eol = content.find('\n', pos);
        if (eol == std::string::npos) {
            eol = content.size();
        }
        std::string_view line = TrimAscii(std::string_view(content).substr(pos, eol - pos));
        pos = (eol < content.size()) ? (eol + 1) : content.size();

        // Strip UTF-8 BOM if present on first line.
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line = TrimAscii(line.substr(3));
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line.front() == '[') {
            const size_t close = line.find(']');
            if (close != std::string_view::npos) {
                const std::string_view sec = TrimAscii(line.substr(1, close - 1));
                in_general = EqualsAsciiI(sec, "general");
            }
            continue;
        }
        if (!in_general) {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = TrimAscii(line.substr(0, eq));
        if (!EqualsAsciiI(key, "log_level")) {
            continue;
        }
        std::string_view val = line.substr(eq + 1);
        const size_t comment = val.find('#');
        if (comment != std::string_view::npos) {
            val = val.substr(0, comment);
        }
        val = TrimAscii(val);
        if (val.size() >= 2 &&
            ((val.front() == '"' && val.back() == '"') ||
             (val.front() == '\'' && val.back() == '\''))) {
            val = val.substr(1, val.size() - 2);
        }
        return ParseLogLevel(val);
    }

    return LogLevel::Info;
}

void Logger::PrepareCrashDumpsDirectory(size_t max_retained) noexcept {
    try {
        const std::wstring dir = EnsureDumpsDirectory();
        if (!dir.empty() && dir.size() < std::size(g_cached_crash_dumps_dir)) {
            std::wmemcpy(g_cached_crash_dumps_dir, dir.data(), dir.size());
            g_cached_crash_dumps_dir[dir.size()] = L'\0';
            g_cached_crash_dumps_dir_ready.store(true, std::memory_order_release);
            PruneOldMiniDumps(dir, max_retained);
        }
    } catch (...) {
    }
}

const wchar_t* Logger::GetCachedCrashDumpsDirectory() noexcept {
    if (!g_cached_crash_dumps_dir_ready.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return g_cached_crash_dumps_dir[0] != L'\0' ? g_cached_crash_dumps_dir : nullptr;
}

void Logger::PruneOldMiniDumps(std::wstring_view dumps_dir, size_t max_retained) noexcept {
    if (dumps_dir.empty()) {
        return;
    }

    try {
        std::wstring dir(dumps_dir.begin(), dumps_dir.end());
        const std::wstring pattern = dir + L"\\*.dmp";

        struct DumpEntry {
            uint64_t mtime = 0;
            std::wstring path;
        };
        std::vector<DumpEntry> entries;

        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &ffd);
        if (hFind == INVALID_HANDLE_VALUE) {
            return;
        }
        do {
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                continue;
            }
            const uint64_t mtime =
                (static_cast<uint64_t>(ffd.ftLastWriteTime.dwHighDateTime) << 32) |
                static_cast<uint64_t>(ffd.ftLastWriteTime.dwLowDateTime);
            entries.push_back(DumpEntry{mtime, dir + L"\\" + ffd.cFileName});
        } while (::FindNextFileW(hFind, &ffd));
        ::FindClose(hFind);

        if (entries.size() <= max_retained) {
            return;
        }

        std::sort(
            entries.begin(),
            entries.end(),
            [](const DumpEntry& a, const DumpEntry& b) {
                if (a.mtime != b.mtime) {
                    return a.mtime < b.mtime;
                }
                return a.path < b.path;
            });

        const size_t remove_count = entries.size() - max_retained;
        for (size_t i = 0; i < remove_count; ++i) {
            (void)::DeleteFileW(entries[i].path.c_str());
        }
    } catch (...) {
    }
}

std::string Logger::WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    (void)::WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        out.data(),
        needed,
        nullptr,
        nullptr);
    return out;
}

uint64_t Logger::NowTickMs() noexcept {
    return ::GetTickCount64();
}

int64_t Logger::NowQpcTicks() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double Logger::QpcElapsedMs(int64_t start_ticks, int64_t end_ticks) noexcept {
    if (end_ticks <= start_ticks) {
        return 0.0;
    }
    return static_cast<double>(end_ticks - start_ticks) * QueryQpcMsPerTick();
}

Logger::ScopedSlowOpSuppress::ScopedSlowOpSuppress() noexcept {
    ++g_slow_op_suppress_depth;
}

Logger::ScopedSlowOpSuppress::~ScopedSlowOpSuppress() noexcept {
    if (g_slow_op_suppress_depth > 0) {
        --g_slow_op_suppress_depth;
    }
}

bool Logger::IsSlowOpSuppressed() noexcept {
    return g_slow_op_suppress_depth > 0;
}

bool LogRateLimiter::Allow(uint32_t& out_suppressed) noexcept {
    out_suppressed = 0;
    const uint64_t now = Logger::NowTickMs();
    uint64_t start = window_start_ms_.load(std::memory_order_relaxed);
    if (start == 0 || now - start >= window_ms_) {
        if (window_start_ms_.compare_exchange_strong(start, now, std::memory_order_relaxed)) {
            count_in_window_.store(1, std::memory_order_relaxed);
            out_suppressed = suppressed_count_.exchange(0, std::memory_order_relaxed);
            return true;
        }
    }

    const uint32_t count = count_in_window_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= max_per_window_) {
        return true;
    }
    suppressed_count_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

} // namespace liteshell
