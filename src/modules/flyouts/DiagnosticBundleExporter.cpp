#include "os/pch.h"
#include "DiagnosticBundleExporter.h"

#include "common/Constants.h"
#include "common/Logger.h"
#include "core/config/ConfigCenter.h"
#include "core/render/RenderEngine.h"

#include <dxgi.h>
#include <shellscalingapi.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <format>
#include <vector>

namespace liteshell::modules::flyouts {
namespace {

constexpr uint64_t kMaxSingleDiagnosticFileBytes = 16ULL * 1024ULL * 1024ULL; // 16 MB safety cap

[[nodiscard]] const std::array<uint32_t, 256>& GetCrc32Table() noexcept {
    static const std::array<uint32_t, 256> table = []() noexcept {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    return table;
}

[[nodiscard]] uint32_t ComputeCrc32(const uint8_t* data, size_t size) noexcept {
    const auto& table = GetCrc32Table();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

void EncodeDosDateTime(const SYSTEMTIME& st, uint16_t& out_time, uint16_t& out_date) noexcept {
    const uint16_t year = (st.wYear >= 1980) ? static_cast<uint16_t>(st.wYear - 1980) : 0u;
    out_time = static_cast<uint16_t>(
        ((st.wHour & 0x1Fu) << 11) |
        ((st.wMinute & 0x3Fu) << 5) |
        ((st.wSecond / 2u) & 0x1Fu));
    out_date = static_cast<uint16_t>(
        ((year & 0x7Fu) << 9) |
        ((st.wMonth & 0x0Fu) << 5) |
        (st.wDay & 0x1Fu));
}

void AppendU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void AppendU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

[[nodiscard]] bool WriteAllBytes(HANDLE h, const void* data, size_t size) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(remaining, 4ULL * 1024ULL * 1024ULL));
        DWORD written = 0;
        if (!::WriteFile(h, ptr, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    return true;
}

class SimpleZipWriter final {
public:
    explicit SimpleZipWriter(HANDLE file_handle) noexcept : handle_(file_handle) {
        SYSTEMTIME st{};
        ::GetLocalTime(&st);
        EncodeDosDateTime(st, dos_time_, dos_date_);
    }

    [[nodiscard]] bool AddEntry(
        std::string_view utf8_name,
        const void* data,
        size_t size,
        const SYSTEMTIME* entry_time = nullptr) {
        if (handle_ == INVALID_HANDLE_VALUE || utf8_name.empty() ||
            utf8_name.size() > 0xFFFFu || size > 0xFFFFFFFFULL) {
            return false;
        }
        if (offset_ > 0xFFFFFFFFULL) {
            return false;
        }

        uint16_t dt = dos_time_;
        uint16_t dd = dos_date_;
        if (entry_time != nullptr) {
            EncodeDosDateTime(*entry_time, dt, dd);
        }

        const auto* bytes = static_cast<const uint8_t*>(data);
        const uint32_t crc = (size > 0 && bytes != nullptr) ? ComputeCrc32(bytes, size) : 0u;
        const uint32_t sz32 = static_cast<uint32_t>(size);
        const uint16_t name_len = static_cast<uint16_t>(utf8_name.size());
        constexpr uint16_t kUtf8Flag = 0x0800u;

        std::vector<uint8_t> header;
        header.reserve(30u + name_len);
        AppendU32(header, 0x04034B50u); // Local file header signature
        AppendU16(header, 20u);         // Version needed (2.0)
        AppendU16(header, kUtf8Flag);   // UTF-8 filename flag
        AppendU16(header, 0u);          // Compression method: 0 (Store)
        AppendU16(header, dt);
        AppendU16(header, dd);
        AppendU32(header, crc);
        AppendU32(header, sz32);        // Compressed size
        AppendU32(header, sz32);        // Uncompressed size
        AppendU16(header, name_len);
        AppendU16(header, 0u);          // Extra field length
        header.insert(header.end(), utf8_name.begin(), utf8_name.end());

        const uint32_t local_offset = static_cast<uint32_t>(offset_);
        if (!WriteAllBytes(handle_, header.data(), header.size())) {
            return false;
        }
        offset_ += header.size();

        if (size > 0 && bytes != nullptr) {
            if (!WriteAllBytes(handle_, bytes, size)) {
                return false;
            }
            offset_ += size;
        }

        CentralDirEntry entry{};
        entry.name.assign(utf8_name.begin(), utf8_name.end());
        entry.crc = crc;
        entry.size = sz32;
        entry.local_header_offset = local_offset;
        entry.dos_time = dt;
        entry.dos_date = dd;
        entries_.push_back(std::move(entry));
        return true;
    }

    [[nodiscard]] bool AddTextEntry(std::string_view utf8_name, std::string_view text) {
        return AddEntry(utf8_name, text.data(), text.size());
    }

    [[nodiscard]] bool Finalize() {
        if (handle_ == INVALID_HANDLE_VALUE || entries_.size() > 0xFFFFu ||
            offset_ > 0xFFFFFFFFULL) {
            return false;
        }

        const uint32_t cd_offset = static_cast<uint32_t>(offset_);
        std::vector<uint8_t> cd;
        cd.reserve(entries_.size() * 64u);
        constexpr uint16_t kUtf8Flag = 0x0800u;

        for (const auto& e : entries_) {
            const uint16_t name_len = static_cast<uint16_t>(e.name.size());
            AppendU32(cd, 0x02014B50u); // Central directory file header signature
            AppendU16(cd, 20u);         // Version made by
            AppendU16(cd, 20u);         // Version needed
            AppendU16(cd, kUtf8Flag);
            AppendU16(cd, 0u);          // Store
            AppendU16(cd, e.dos_time);
            AppendU16(cd, e.dos_date);
            AppendU32(cd, e.crc);
            AppendU32(cd, e.size);
            AppendU32(cd, e.size);
            AppendU16(cd, name_len);
            AppendU16(cd, 0u);          // Extra length
            AppendU16(cd, 0u);          // Comment length
            AppendU16(cd, 0u);          // Disk number start
            AppendU16(cd, 0u);          // Internal attrs
            AppendU32(cd, 0u);          // External attrs
            AppendU32(cd, e.local_header_offset);
            cd.insert(cd.end(), e.name.begin(), e.name.end());
        }

        if (!cd.empty() && !WriteAllBytes(handle_, cd.data(), cd.size())) {
            return false;
        }
        offset_ += cd.size();

        std::vector<uint8_t> eocd;
        eocd.reserve(22u);
        const uint16_t count16 = static_cast<uint16_t>(entries_.size());
        AppendU32(eocd, 0x06054B50u); // End of central directory signature
        AppendU16(eocd, 0u);          // Disk number
        AppendU16(eocd, 0u);          // Start disk
        AppendU16(eocd, count16);
        AppendU16(eocd, count16);
        AppendU32(eocd, static_cast<uint32_t>(cd.size()));
        AppendU32(eocd, cd_offset);
        AppendU16(eocd, 0u);          // Zip comment length

        if (!WriteAllBytes(handle_, eocd.data(), eocd.size())) {
            return false;
        }
        offset_ += eocd.size();
        return true;
    }

    [[nodiscard]] uint32_t EntryCount() const noexcept {
        return static_cast<uint32_t>(entries_.size());
    }
    [[nodiscard]] uint64_t TotalBytesWritten() const noexcept {
        return offset_;
    }

private:
    struct CentralDirEntry {
        std::string name;
        uint32_t crc{0};
        uint32_t size{0};
        uint32_t local_header_offset{0};
        uint16_t dos_time{0};
        uint16_t dos_date{0};
    };

    HANDLE handle_{INVALID_HANDLE_VALUE};
    uint16_t dos_time_{0};
    uint16_t dos_date_{0};
    uint64_t offset_{0};
    std::vector<CentralDirEntry> entries_;
};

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

[[nodiscard]] bool ReadFileShared(
    const std::wstring& path,
    std::vector<uint8_t>& out_bytes,
    SYSTEMTIME* out_mtime = nullptr) {
    out_bytes.clear();
    HANDLE h = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (out_mtime != nullptr && ::GetFileInformationByHandle(h, &bhfi)) {
        FILETIME local_ft{};
        if (::FileTimeToLocalFileTime(&bhfi.ftLastWriteTime, &local_ft)) {
            (void)::FileTimeToSystemTime(&local_ft, out_mtime);
        }
    }

    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        ::CloseHandle(h);
        return false;
    }

    const uint64_t to_read =
        (std::min<uint64_t>)(static_cast<uint64_t>(sz.QuadPart), kMaxSingleDiagnosticFileBytes);
    out_bytes.resize(static_cast<size_t>(to_read));

    size_t total_read = 0;
    while (total_read < out_bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(
            (std::min<size_t>)(out_bytes.size() - total_read, 1024ULL * 1024ULL));
        DWORD read_now = 0;
        if (!::ReadFile(h, out_bytes.data() + total_read, chunk, &read_now, nullptr) ||
            read_now == 0) {
            break;
        }
        total_read += read_now;
    }
    ::CloseHandle(h);
    out_bytes.resize(total_read);
    return true;
}

[[nodiscard]] std::string EscapeTomlBackslashes(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char ch : input) {
        if (ch == '\\') {
            out += "\\\\";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

void ReplaceAllAsciiIcase(std::string& text, std::string_view needle, std::string_view repl) {
    if (needle.empty() || text.size() < needle.size()) {
        return;
    }
    auto lower = [](unsigned char c) noexcept -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
    };

    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        bool match = false;
        if (i + needle.size() <= text.size()) {
            match = true;
            for (size_t j = 0; j < needle.size(); ++j) {
                if (lower(static_cast<unsigned char>(text[i + j])) !=
                    lower(static_cast<unsigned char>(needle[j]))) {
                    match = false;
                    break;
                }
            }
        }
        if (match) {
            out.append(repl.data(), repl.size());
            i += needle.size();
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    text.swap(out);
}

void RedactUsersPathSegments(std::string& text) {
    // Redact patterns like \Users\<name> or \\Users\\<name> or /Users/<name>
    auto is_sep = [](char c) noexcept { return c == '\\' || c == '/'; };
    auto lower = [](unsigned char c) noexcept -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
    };

    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (is_sep(text[i])) {
            size_t sep1_end = i + 1;
            if (text[i] == '\\' && sep1_end < text.size() && text[sep1_end] == '\\') {
                ++sep1_end;
            }
            if (sep1_end + 5 <= text.size() &&
                lower(static_cast<unsigned char>(text[sep1_end + 0])) == 'u' &&
                lower(static_cast<unsigned char>(text[sep1_end + 1])) == 's' &&
                lower(static_cast<unsigned char>(text[sep1_end + 2])) == 'e' &&
                lower(static_cast<unsigned char>(text[sep1_end + 3])) == 'r' &&
                lower(static_cast<unsigned char>(text[sep1_end + 4])) == 's') {
                const size_t after_users = sep1_end + 5;
                if (after_users < text.size() && is_sep(text[after_users])) {
                    size_t sep2_end = after_users + 1;
                    if (text[after_users] == '\\' && sep2_end < text.size() &&
                        text[sep2_end] == '\\') {
                        ++sep2_end;
                    }
                    size_t name_end = sep2_end;
                    while (name_end < text.size() && !is_sep(text[name_end]) &&
                           text[name_end] != '"' && text[name_end] != '\'' &&
                           text[name_end] != '\r' && text[name_end] != '\n') {
                        ++name_end;
                    }
                    if (name_end > sep2_end) {
                        const std::string_view seg(text.data() + sep2_end, name_end - sep2_end);
                        const bool is_public =
                            (seg.size() == 6 &&
                             lower(static_cast<unsigned char>(seg[0])) == 'p' &&
                             lower(static_cast<unsigned char>(seg[1])) == 'u' &&
                             lower(static_cast<unsigned char>(seg[2])) == 'b' &&
                             lower(static_cast<unsigned char>(seg[3])) == 'l' &&
                             lower(static_cast<unsigned char>(seg[4])) == 'i' &&
                             lower(static_cast<unsigned char>(seg[5])) == 'c');
                        if (!is_public && seg != "<USER>") {
                            out.append(text.data() + i, sep2_end - i);
                            out += "<USER>";
                            i = name_end;
                            continue;
                        }
                    }
                }
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    text.swap(out);
}

[[nodiscard]] std::string BuildSanitizedConfigToml(const core::ConfigCenter* config_center) {
    std::wstring config_path;
    if (config_center != nullptr) {
        const auto cfg_dir = config_center->GetConfigDir();
        if (!cfg_dir.empty()) {
            config_path = (cfg_dir / kConfigTomlFileName).wstring();
        }
    }
    if (config_path.empty()) {
        const std::wstring roaming = GetEnvVarW(L"APPDATA");
        if (!roaming.empty()) {
            config_path = roaming + L"\\" + kAppDataDirName + L"\\" + kConfigSubDirName + L"\\" +
                          kConfigTomlFileName;
        }
    }

    std::vector<uint8_t> raw;
    if (config_path.empty() || !ReadFileShared(config_path, raw)) {
        return "# config.toml not found or unreadable\r\n";
    }

    std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());

    // Replace known user-specific directory prefixes (both single-slash and TOML-escaped forms).
    const std::pair<const wchar_t*, const char*> env_redactions[] = {
        {L"LOCALAPPDATA", "<LOCALAPPDATA>"},
        {L"APPDATA", "<APPDATA>"},
        {L"USERPROFILE", "<USERPROFILE>"},
    };
    for (const auto& [env_name, token] : env_redactions) {
        const std::wstring val_w = GetEnvVarW(env_name);
        if (val_w.empty()) {
            continue;
        }
        const std::string val_utf8 = Logger::WideToUtf8(val_w);
        if (val_utf8.empty()) {
            continue;
        }
        ReplaceAllAsciiIcase(text, EscapeTomlBackslashes(val_utf8), token);
        ReplaceAllAsciiIcase(text, val_utf8, token);
    }

    RedactUsersPathSegments(text);

    return "# Sanitized config.toml exported by LiteShell Diagnostics (user paths redacted)\r\n" +
           text;
}

[[nodiscard]] std::string BuildDumpsListText() {
    const std::wstring dumps_dir = Logger::ResolveDumpsDirectory();
    if (dumps_dir.empty()) {
        return "Dumps directory could not be resolved.\r\n";
    }

    struct DumpRow {
        std::wstring name;
        uint64_t size_bytes{0};
        uint64_t mtime_100ns{0};
        SYSTEMTIME local_time{};
    };

    std::vector<DumpRow> rows;
    const std::wstring pattern = dumps_dir + L"\\*.dmp";
    WIN32_FIND_DATAW ffd{};
    HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &ffd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                continue;
            }
            DumpRow r{};
            r.name = ffd.cFileName;
            r.size_bytes =
                (static_cast<uint64_t>(ffd.nFileSizeHigh) << 32) | ffd.nFileSizeLow;
            r.mtime_100ns =
                (static_cast<uint64_t>(ffd.ftLastWriteTime.dwHighDateTime) << 32) |
                ffd.ftLastWriteTime.dwLowDateTime;
            FILETIME local_ft{};
            if (::FileTimeToLocalFileTime(&ffd.ftLastWriteTime, &local_ft)) {
                (void)::FileTimeToSystemTime(&local_ft, &r.local_time);
            }
            rows.push_back(std::move(r));
        } while (::FindNextFileW(hFind, &ffd));
        ::FindClose(hFind);
    }

    std::sort(rows.begin(), rows.end(), [](const DumpRow& a, const DumpRow& b) {
        if (a.mtime_100ns != b.mtime_100ns) {
            return a.mtime_100ns > b.mtime_100ns;
        }
        return a.name < b.name;
    });

    std::string out = "=== LiteShell Crash Dumps Inventory (metadata only, raw .dmp excluded) ===\r\n";
    if (rows.empty()) {
        out += "(no crash dumps found)\r\n";
        return out;
    }

    uint64_t total_bytes = 0;
    for (const auto& r : rows) {
        total_bytes += r.size_bytes;
        out += std::format(
            "{:04}-{:02}-{:02} {:02}:{:02}:{:02}  {:>8.2f} MB  {}\r\n",
            r.local_time.wYear,
            r.local_time.wMonth,
            r.local_time.wDay,
            r.local_time.wHour,
            r.local_time.wMinute,
            r.local_time.wSecond,
            static_cast<double>(r.size_bytes) / (1024.0 * 1024.0),
            Logger::WideToUtf8(r.name));
    }
    out += std::format(
        "\r\nTotal: {} dump file(s), {:.2f} MB\r\n",
        rows.size(),
        static_cast<double>(total_bytes) / (1024.0 * 1024.0));
    return out;
}

[[nodiscard]] std::string ReadRegStringUtf8(HKEY root, const wchar_t* subkey, const wchar_t* value) {
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegGetValueW(root, subkey, value, RRF_RT_REG_SZ, &type, nullptr, &cb) != ERROR_SUCCESS ||
        cb <= sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(cb / sizeof(wchar_t), L'\0');
    if (::RegGetValueW(root, subkey, value, RRF_RT_REG_SZ, &type, buf.data(), &cb) != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return Logger::WideToUtf8(buf);
}

[[nodiscard]] std::optional<DWORD> ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* value) {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (::RegGetValueW(root, subkey, value, RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val;
    }
    return std::nullopt;
}

[[nodiscard]] std::string FormatTzOffset() {
    TIME_ZONE_INFORMATION tzi{};
    const DWORD id = ::GetTimeZoneInformation(&tzi);
    if (id == TIME_ZONE_ID_INVALID) {
        return "+00:00";
    }
    LONG bias = tzi.Bias;
    if (id == TIME_ZONE_ID_DAYLIGHT) {
        bias += tzi.DaylightBias;
    } else if (id == TIME_ZONE_ID_STANDARD) {
        bias += tzi.StandardBias;
    }
    const int offset_min = -static_cast<int>(bias);
    const char sign = (offset_min >= 0) ? '+' : '-';
    const int abs_min = (offset_min >= 0) ? offset_min : -offset_min;
    return std::format("{}{:02}:{:02}", sign, abs_min / 60, abs_min % 60);
}

[[nodiscard]] std::string BuildSystemAndGpuInfoText(const core::RenderEngine* render_engine) {
    std::string out;
    out.reserve(4096);

    SYSTEMTIME now{};
    ::GetLocalTime(&now);

#ifdef LITESHELL_VERSION_STR
    const char* version_str = LITESHELL_VERSION_STR;
#else
    const char* version_str = "0.0.0";
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
    const char* arch_str = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    const char* arch_str = "x64";
#else
    const char* arch_str = "x86";
#endif

    out += "=== LiteShell Diagnostic System Info ===\r\n";
    out += std::format(
        "Generated: {:04}-{:02}-{:02} {:02}:{:02}:{:02} (tz={})\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, FormatTzOffset());
    out += std::format(
        "LiteShell: v{} ({}) log_level={} env_override={}\r\n",
        version_str,
        arch_str,
        LogLevelToString(Logger::Instance().GetLevel()),
        Logger::Instance().HasEnvLevelOverride() ? 1 : 0);

    // Token flags
    bool uiaccess = false;
    bool elevated = false;
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) && token != nullptr) {
        DWORD ua = 0;
        DWORD ret = 0;
        if (::GetTokenInformation(token, TokenUIAccess, &ua, sizeof(ua), &ret)) {
            uiaccess = (ua != 0);
        }
        TOKEN_ELEVATION elev{};
        if (::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret)) {
            elevated = (elev.TokenIsElevated != 0);
        }
        ::CloseHandle(token);
    }
    out += std::format(
        "Process: pid={} uiaccess={} elevated={}\r\n",
        static_cast<unsigned long>(::GetCurrentProcessId()),
        uiaccess ? 1 : 0,
        elevated ? 1 : 0);

    // OS version
    std::string os_ver = "unknown";
    if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
        if (const auto fn = reinterpret_cast<RtlGetVersionFn>(
                ::GetProcAddress(ntdll, "RtlGetVersion"))) {
            RTL_OSVERSIONINFOW osvi{};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (fn(&osvi) == 0) {
                os_ver = std::format("{}.{}.{}", osvi.dwMajorVersion, osvi.dwMinorVersion, osvi.dwBuildNumber);
            }
        }
    }
    const auto ubr = ReadRegDword(
        HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR");
    const std::string display_ver = ReadRegStringUtf8(
        HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"DisplayVersion");
    const std::string edition = ReadRegStringUtf8(
        HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"EditionID");
    out += std::format(
        "OS: Windows {}.{} ({}, {})\r\n",
        os_ver,
        ubr.value_or(0),
        display_ver.empty() ? "unknown" : display_ver,
        edition.empty() ? "unknown" : edition);

    // CPU & RAM
    const std::string cpu_name = ReadRegStringUtf8(
        HKEY_LOCAL_MACHINE,
        L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
        L"ProcessorNameString");
    const DWORD logical_cpus = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    out += std::format(
        "CPU: {} ({} logical processors)\r\n",
        cpu_name.empty() ? "unknown" : cpu_name,
        static_cast<unsigned long>(logical_cpus));

    MEMORYSTATUSEX msx{};
    msx.dwLength = sizeof(msx);
    if (::GlobalMemoryStatusEx(&msx)) {
        out += std::format(
            "Memory: {:.1f} GB total, {:.1f} GB available ({}% in use)\r\n",
            static_cast<double>(msx.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0),
            static_cast<double>(msx.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0),
            static_cast<unsigned long>(msx.dwMemoryLoad));
    }

    // Monitors
    out += "\r\n[Monitors]\r\n";
    struct MonCtx {
        std::string* out;
        uint32_t idx;
    } mon_ctx{&out, 0};

    ::EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* ctx = reinterpret_cast<MonCtx*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (!::GetMonitorInfoW(hmon, &mi)) {
                return TRUE;
            }
            UINT dpi_x = 96;
            UINT dpi_y = 96;
            (void)::GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y);

            DWORD hz = 0;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (::EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0)) {
                hz = dm.dmDisplayFrequency;
            }

            const int w = mi.rcMonitor.right - mi.rcMonitor.left;
            const int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
            const bool primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            *ctx->out += std::format(
                "  #{}: {}x{} @{}Hz dpi={} ({}%){} rect=({},{},{},{})\r\n",
                ctx->idx++,
                w,
                h,
                static_cast<unsigned long>(hz),
                dpi_x,
                (dpi_x * 100u + 48u) / 96u,
                primary ? " [Primary]" : "",
                mi.rcMonitor.left,
                mi.rcMonitor.top,
                mi.rcMonitor.right,
                mi.rcMonitor.bottom);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&mon_ctx));

    // RenderEngine & DXGI GPU adapters
    out += "\r\n[GPU / RenderEngine]\r\n";
    if (render_engine != nullptr) {
        out += std::format(
            "  RenderEngine: initialized={} warp={} software={} device_gen={}\r\n",
            render_engine->IsInitialized() ? 1 : 0,
            render_engine->IsUsingWarpFallback() ? 1 : 0,
            render_engine->IsUsingSoftwareRendering() ? 1 : 0,
            render_engine->GetDeviceGenerationId());
    }

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr) {
        for (UINT i = 0;; ++i) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (!adapter) {
                continue;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                const bool is_sw = ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) ||
                                   (desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu);
                out += std::format(
                    "  Adapter #{}: \"{}\" vid=0x{:04X} did=0x{:04X} vram={:.0f}MB shared={:.0f}MB software={}\r\n",
                    i,
                    Logger::WideToUtf8(desc.Description),
                    desc.VendorId,
                    desc.DeviceId,
                    static_cast<double>(desc.DedicatedVideoMemory) / (1024.0 * 1024.0),
                    static_cast<double>(desc.SharedSystemMemory) / (1024.0 * 1024.0),
                    is_sw ? 1 : 0);
            }
        }
    } else {
        out += "  DXGI adapter enumeration failed.\r\n";
    }

    return out;
}

[[nodiscard]] std::wstring ResolveExportFolder() {
    PWSTR desktop_raw = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &desktop_raw)) &&
        desktop_raw != nullptr) {
        std::wstring desktop(desktop_raw);
        ::CoTaskMemFree(desktop_raw);
        if (!desktop.empty()) {
            const DWORD attrs = ::GetFileAttributesW(desktop.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                return desktop;
            }
        }
    }
    return Logger::EnsureLogsDirectory();
}

} // namespace

DiagnosticExportResult ExportDiagnosticBundleZip(
    const core::ConfigCenter* config_center,
    const core::RenderEngine* render_engine) {
    DiagnosticExportResult result{};

    // Flush active process log so the latest diagnostic lines are captured.
    Logger::Instance().Flush();

    const std::wstring dest_dir = ResolveExportFolder();
    if (dest_dir.empty()) {
        result.error_message = L"Failed to resolve destination folder";
        return result;
    }

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const std::wstring file_name = std::format(
        L"LiteShell_Diagnostics_{:04}{:02}{:02}_{:02}{:02}{:02}.zip",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond);
    const std::wstring final_path = dest_dir + L"\\" + file_name;
    const std::wstring temp_path = final_path + L".tmp";

    HANDLE hZip = ::CreateFileW(
        temp_path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hZip == INVALID_HANDLE_VALUE) {
        result.error_message = std::format(
            L"CreateFileW failed (err={})", static_cast<unsigned long>(::GetLastError()));
        return result;
    }

    SimpleZipWriter zip(hZip);
    bool ok = true;

    // 1. system_info.txt
    const std::string sys_info = BuildSystemAndGpuInfoText(render_engine);
    ok = ok && zip.AddTextEntry("system_info.txt", sys_info);

    // 2. dumps_list.txt
    const std::string dumps_list = BuildDumpsListText();
    ok = ok && zip.AddTextEntry("dumps_list.txt", dumps_list);

    // 3. config.sanitized.toml
    const std::string sanitized_cfg = BuildSanitizedConfigToml(config_center);
    ok = ok && zip.AddTextEntry("config.sanitized.toml", sanitized_cfg);

    // 4. logs/*.log*
    const std::wstring logs_dir = Logger::ResolveLogsDirectory();
    if (ok && !logs_dir.empty()) {
        const std::wstring pattern = logs_dir + L"\\*.log*";
        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &ffd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    continue;
                }
                const std::wstring full_log = logs_dir + L"\\" + ffd.cFileName;
                std::vector<uint8_t> bytes;
                SYSTEMTIME mtime{};
                if (ReadFileShared(full_log, bytes, &mtime)) {
                    const std::string entry_name = "logs/" + Logger::WideToUtf8(ffd.cFileName);
                    if (!zip.AddEntry(entry_name, bytes.data(), bytes.size(), &mtime)) {
                        ok = false;
                        break;
                    }
                }
            } while (::FindNextFileW(hFind, &ffd));
            ::FindClose(hFind);
        }
    }

    ok = ok && zip.Finalize();
    (void)::FlushFileBuffers(hZip);
    ::CloseHandle(hZip);

    if (!ok) {
        (void)::DeleteFileW(temp_path.c_str());
        result.error_message = L"Failed to write diagnostic ZIP archive";
        return result;
    }

    if (!::MoveFileExW(temp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD err = ::GetLastError();
        (void)::DeleteFileW(temp_path.c_str());
        result.error_message = std::format(L"MoveFileExW failed (err={})", static_cast<unsigned long>(err));
        return result;
    }

    result.ok = true;
    result.zip_path = final_path;
    result.folder_path = dest_dir;
    result.file_name = file_name;
    result.file_count = zip.EntryCount();
    result.total_bytes = zip.TotalBytesWritten();

    LS_LOG_INFO(
        "Diagnostics",
        "Exported diagnostic bundle: {} ({} entries, {} bytes)",
        Logger::WideToUtf8(result.file_name),
        result.file_count,
        result.total_bytes);
    return result;
}

} // namespace liteshell::modules::flyouts
