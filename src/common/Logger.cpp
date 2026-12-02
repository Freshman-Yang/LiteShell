#include "Logger.h"

#include "Constants.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace liteshell {
namespace {

struct LoggerState {
    SRWLOCK lock = SRWLOCK_INIT;
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    std::wstring process_name;
    std::wstring log_file_name;
    std::wstring log_path;
    uint64_t max_file_bytes = kMaxHostLogBytes;
    uint64_t current_bytes = 0;
    bool initialized = false;
    bool banner_written = false;
};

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

#ifdef LITESHELL_VERSION_STR
    const char* version_str = LITESHELL_VERSION_STR;
#else
    const char* version_str = "0.0.0";
#endif

    return std::format(
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} === Session Start: {} v{} ({}) pid={} os={} uiaccess={} elevated={} portable={} level={} ===\r\n",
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
        static_cast<unsigned long>(::GetCurrentProcessId()),
        os_ver,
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
        FILE_APPEND_DATA | SYNCHRONIZE,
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

void RotateIfOversizedLocked(LoggerState& st) {
    if (st.file_handle == INVALID_HANDLE_VALUE || st.max_file_bytes == 0) {
        return;
    }
    if (st.current_bytes < st.max_file_bytes) {
        return;
    }

    // Re-check actual file size on disk in case another process truncated the log in-place.
    LARGE_INTEGER actual_sz{};
    if (::GetFileSizeEx(st.file_handle, &actual_sz) && actual_sz.QuadPart >= 0) {
        st.current_bytes = static_cast<uint64_t>(actual_sz.QuadPart);
        if (st.current_bytes < st.max_file_bytes) {
            return;
        }
    }

    CloseFileLocked(st);
    const std::wstring old_path = st.log_path + L".old";
    (void)::MoveFileExW(
        st.log_path.c_str(),
        old_path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    st.current_bytes = 0;
    (void)OpenLogFileLocked(st);
}

void EnsureReadyAndBannerLocked(LoggerState& st, LogLevel current_level) {
    if (st.file_handle == INVALID_HANDLE_VALUE) {
        if (!OpenLogFileLocked(st)) {
            return;
        }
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
    auto& st = State();
    ::AcquireSRWLockExclusive(&st.lock);
    CloseFileLocked(st);

    st.process_name.assign(process_name.begin(), process_name.end());
    st.log_file_name.assign(log_file_name.begin(), log_file_name.end());
    st.max_file_bytes = (max_file_bytes > 0) ? max_file_bytes : kMaxHostLogBytes;
    st.current_bytes = 0;
    st.banner_written = false;
    st.initialized = true;

    const std::wstring logs_dir = ResolveLogsDirectory();
    if (!logs_dir.empty() && !st.log_file_name.empty()) {
        st.log_path = logs_dir + L"\\" + st.log_file_name;
    } else {
        st.log_path.clear();
    }

    level_.store(static_cast<uint8_t>(initial_level), std::memory_order_relaxed);
    if (initial_level != LogLevel::Off) {
        EnsureReadyAndBannerLocked(st, initial_level);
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

void Logger::Log(LogLevel level, std::string_view tag, std::string_view message) {
    if (!IsEnabled(level)) {
        return;
    }

    SYSTEMTIME now{};
    ::GetLocalTime(&now);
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
        "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} [{}] [tid:{}] [{}] {}\r\n",
        now.wYear,
        now.wMonth,
        now.wDay,
        now.wHour,
        now.wMinute,
        now.wSecond,
        now.wMilliseconds,
        LevelTag(level),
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
            "%04u-%02u-%02u %02u:%02u:%02u.%03u [ERROR] [tid:%lu] [Crash] ",
            static_cast<unsigned>(now.wYear),
            static_cast<unsigned>(now.wMonth),
            static_cast<unsigned>(now.wDay),
            static_cast<unsigned>(now.wHour),
            static_cast<unsigned>(now.wMinute),
            static_cast<unsigned>(now.wSecond),
            static_cast<unsigned>(now.wMilliseconds),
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
        if (host_log != st.log_path) {
            DeleteOrTruncatePossiblySharedLog(host_log, result);
            (void)TryDeleteFileWithSize(host_log + L".old", result);
        }
        if (watchdog_log != st.log_path) {
            DeleteOrTruncatePossiblySharedLog(watchdog_log, result);
            (void)TryDeleteFileWithSize(watchdog_log + L".old", result);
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

LogLevel Logger::ReadConfiguredLogLevelFromDisk() {
    const std::wstring env_override = GetEnvVarW(L"LITESHELL_LOG_LEVEL");
    if (!env_override.empty()) {
        return ParseLogLevel(WideToUtf8(env_override));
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
