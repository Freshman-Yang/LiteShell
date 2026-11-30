#include "os/pch.h"
#include "os/system/FileSystemUtils.h"

namespace liteshell::os {

std::wstring FileSystemUtils::ToExtendedLengthPath(
    std::wstring_view path, bool always_prefix) {
    if (path.empty()) {
        return {};
    }

    // Already has extended-length or device prefix
    if (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\")) {
        return std::wstring(path);
    }

    std::wstring src(path);
    for (wchar_t& ch : src) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }

    DWORD full_len = ::GetFullPathNameW(src.c_str(), 0, nullptr, nullptr);
    std::wstring resolved = src;
    if (full_len > 0) {
        resolved.resize(static_cast<size_t>(full_len));
        const DWORD copied =
            ::GetFullPathNameW(src.c_str(), full_len, resolved.data(), nullptr);
        if (copied > 0 && copied < full_len) {
            resolved.resize(static_cast<size_t>(copied));
        } else {
            resolved = src;
        }
    }

    if (!always_prefix && resolved.size() < 240) {
        return resolved;
    }

    if (resolved.starts_with(L"\\\\")) {
        // UNC path "\\server\share" -> "\\?\UNC\server\share"
        return L"\\\\?\\UNC\\" + resolved.substr(2);
    }
    if (resolved.size() >= 2 && resolved[1] == L':') {
        return L"\\\\?\\" + resolved;
    }
    return resolved;
}

std::wstring FileSystemUtils::StripExtendedLengthPrefix(std::wstring_view path) {
    if (path.starts_with(L"\\\\?\\UNC\\") || path.starts_with(L"\\\\?\\unc\\")) {
        std::wstring result = L"\\\\";
        result.append(path.substr(8));
        return result;
    }
    if (path.starts_with(L"\\\\?\\")) {
        return std::wstring(path.substr(4));
    }
    return std::wstring(path);
}

std::filesystem::path FileSystemUtils::GetExecutableDirectory() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD len = ::GetModuleFileNameW(
            nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return std::filesystem::current_path();
        }
        if (len < buf.size() - 1) {
            buf.resize(static_cast<size_t>(len));
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return std::filesystem::path(buf).parent_path();
}

namespace {

[[nodiscard]] std::filesystem::path QueryKnownOrEnvAppDataRoot(
    REFKNOWNFOLDERID folder_id,
    const wchar_t* env_fallback,
    const std::filesystem::path& exe_dir) {
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(folder_id, KF_FLAG_CREATE, nullptr, &raw_path)) &&
        raw_path != nullptr) {
        std::filesystem::path root =
            std::filesystem::path(raw_path) / kAppDataDirName;
        ::CoTaskMemFree(raw_path);
        return root;
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
    }

    if (env_fallback != nullptr) {
        wchar_t buf[MAX_PATH * 2]{};
        const DWORD len = ::GetEnvironmentVariableW(
            env_fallback, buf, static_cast<DWORD>(std::size(buf)));
        if (len > 0 && len < std::size(buf)) {
            return std::filesystem::path(buf) / kAppDataDirName;
        }
    }
    return exe_dir;
}

} // namespace

bool FileSystemUtils::IsPortableModeEnabled() noexcept {
    std::error_code ec;
    const std::filesystem::path exe_dir = GetExecutableDirectory();
    return !exe_dir.empty() && std::filesystem::exists(exe_dir / kPortableFlagFileName, ec);
}

std::filesystem::path FileSystemUtils::ResolveConfigRootDirectory(bool* out_is_portable) {
    const std::filesystem::path exe_dir = GetExecutableDirectory();
    std::error_code ec;
    if (!exe_dir.empty() && std::filesystem::exists(exe_dir / kPortableFlagFileName, ec)) {
        if (out_is_portable != nullptr) {
            *out_is_portable = true;
        }
        return exe_dir;
    }

    if (out_is_portable != nullptr) {
        *out_is_portable = false;
    }

    return QueryKnownOrEnvAppDataRoot(FOLDERID_RoamingAppData, L"APPDATA", exe_dir);
}

std::filesystem::path FileSystemUtils::ResolveLocalStateRootDirectory(bool* out_is_portable) {
    const std::filesystem::path exe_dir = GetExecutableDirectory();
    std::error_code ec;
    if (!exe_dir.empty() && std::filesystem::exists(exe_dir / kPortableFlagFileName, ec)) {
        if (out_is_portable != nullptr) {
            *out_is_portable = true;
        }
        return exe_dir;
    }

    if (out_is_portable != nullptr) {
        *out_is_portable = false;
    }

    return QueryKnownOrEnvAppDataRoot(FOLDERID_LocalAppData, L"LOCALAPPDATA", exe_dir);
}

std::filesystem::path FileSystemUtils::ResolveDataRootDirectory(bool* out_is_portable) {
    return ResolveLocalStateRootDirectory(out_is_portable);
}

bool FileSystemUtils::EnsureDirectoryExists(
    const std::filesystem::path& dir_path) noexcept {
    if (dir_path.empty()) {
        return false;
    }
    std::error_code ec;
    const std::filesystem::path ext_path(ToExtendedLengthPath(dir_path.wstring()));
    if (std::filesystem::exists(ext_path, ec)) {
        return std::filesystem::is_directory(ext_path, ec);
    }
    return std::filesystem::create_directories(ext_path, ec) ||
           std::filesystem::is_directory(ext_path, ec);
}

bool FileSystemUtils::IsSafeFileName(std::wstring_view file_name) noexcept {
    if (file_name.empty() || file_name.size() > 255 || file_name == L"." ||
        file_name == L"..") {
        return false;
    }

    for (wchar_t ch : file_name) {
        if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            return false;
        }
    }

    if (file_name.back() == L' ' || file_name.back() == L'.') {
        return false;
    }
    return true;
}

bool FileSystemUtils::WriteFileAtomic(
    const std::filesystem::path& file_path,
    const void* data,
    size_t size_in_bytes) noexcept {
    if (file_path.empty() || (size_in_bytes > 0 && data == nullptr)) {
        ::SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }

    const std::filesystem::path parent_dir = file_path.parent_path();
    if (!parent_dir.empty() && !EnsureDirectoryExists(parent_dir)) {
        return false;
    }

    static std::atomic<uint32_t> s_tmp_seq{0};
    const uint32_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    const DWORD tid = ::GetCurrentThreadId();

    const std::wstring dest_ext = ToExtendedLengthPath(file_path.wstring(), true);
    const std::wstring tmp_ext =
        dest_ext + L"." + std::to_wstring(tid) + L"_" + std::to_wstring(seq) + L".tmp";

    HANDLE hfile = ::CreateFileW(
        tmp_ext.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (hfile == INVALID_HANDLE_VALUE) {
        return false;
    }

    const auto* byte_ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size_in_bytes;
    bool write_ok = true;
    DWORD saved_err = ERROR_SUCCESS;

    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(
            (std::min)(remaining, static_cast<size_t>(64u * 1024u * 1024u)));
        DWORD written = 0;
        if (!::WriteFile(hfile, byte_ptr, chunk, &written, nullptr)) {
            saved_err = ::GetLastError();
            write_ok = false;
            break;
        }
        if (written != chunk) {
            saved_err = ERROR_HANDLE_DISK_FULL;
            write_ok = false;
            break;
        }
        byte_ptr += written;
        remaining -= written;
    }

    if (write_ok && !::FlushFileBuffers(hfile)) {
        saved_err = ::GetLastError();
        write_ok = false;
    }
    ::CloseHandle(hfile);

    if (!write_ok) {
        ::DeleteFileW(tmp_ext.c_str());
        ::SetLastError(saved_err != ERROR_SUCCESS ? saved_err : ERROR_WRITE_FAULT);
        return false;
    }

    // Retry MoveFileExW briefly to survive transient antivirus / SearchIndexer locks
    for (uint32_t attempt = 0; attempt < 4; ++attempt) {
        if (::MoveFileExW(
                tmp_ext.c_str(),
                dest_ext.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
        saved_err = ::GetLastError();
        if (saved_err != ERROR_ACCESS_DENIED &&
            saved_err != ERROR_SHARING_VIOLATION &&
            saved_err != ERROR_LOCK_VIOLATION) {
            break;
        }
        if (attempt + 1 < 4) {
            ::Sleep(10u * (attempt + 1u));
        }
    }

    ::DeleteFileW(tmp_ext.c_str());
    ::SetLastError(saved_err != ERROR_SUCCESS ? saved_err : ERROR_ACCESS_DENIED);
    return false;
}

bool FileSystemUtils::WriteTextFileAtomic(
    const std::filesystem::path& file_path, std::string_view utf8_text) noexcept {
    return WriteFileAtomic(file_path, utf8_text.data(), utf8_text.size());
}

bool FileSystemUtils::WriteBinaryFile(
    const std::filesystem::path& file_path,
    const void* data,
    size_t size_in_bytes) noexcept {
    return WriteFileAtomic(file_path, data, size_in_bytes);
}

bool FileSystemUtils::ReadBinaryFile(
    const std::filesystem::path& file_path, std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    if (file_path.empty()) {
        return false;
    }

    const std::wstring ext_path = ToExtendedLengthPath(file_path.wstring(), true);
    HANDLE hfile = ::CreateFileW(
        ext_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);

    if (hfile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER file_size{};
    if (!::GetFileSizeEx(hfile, &file_size) || file_size.QuadPart < 0) {
        ::CloseHandle(hfile);
        return false;
    }

    const auto total_bytes = static_cast<size_t>(file_size.QuadPart);
    out_bytes.resize(total_bytes);

    uint8_t* dst = out_bytes.data();
    size_t remaining = total_bytes;
    bool read_ok = true;

    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(
            (std::min)(remaining, static_cast<size_t>(64u * 1024u * 1024u)));
        DWORD bytes_read = 0;
        if (!::ReadFile(hfile, dst, chunk, &bytes_read, nullptr) ||
            bytes_read != chunk) {
            read_ok = false;
            break;
        }
        dst += bytes_read;
        remaining -= bytes_read;
    }

    ::CloseHandle(hfile);
    if (!read_ok) {
        out_bytes.clear();
    }
    return read_ok;
}

bool FileSystemUtils::ReadTextFileUtf8(
    const std::filesystem::path& file_path, std::string& out_utf8) {
    std::vector<uint8_t> bytes;
    if (!ReadBinaryFile(file_path, bytes)) {
        out_utf8.clear();
        return false;
    }

    size_t offset = 0;
    // Strip UTF-8 BOM if present
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        offset = 3;
    }

    out_utf8.assign(
        reinterpret_cast<const char*>(bytes.data() + offset), bytes.size() - offset);
    return true;
}

bool FileSystemUtils::ReadUtf16File(
    const std::filesystem::path& file_path, std::wstring& out_text) {
    std::vector<uint8_t> bytes;
    if (!ReadBinaryFile(file_path, bytes) || (bytes.size() % sizeof(wchar_t)) != 0) {
        out_text.clear();
        return false;
    }

    size_t byte_offset = 0;
    // Strip UTF-16 LE BOM if present
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        byte_offset = 2;
    }

    const size_t char_count = (bytes.size() - byte_offset) / sizeof(wchar_t);
    out_text.resize(char_count);
    if (char_count > 0) {
        std::memcpy(
            out_text.data(), bytes.data() + byte_offset, char_count * sizeof(wchar_t));
    }
    while (!out_text.empty() && out_text.back() == L'\0') {
        out_text.pop_back();
    }
    return true;
}

bool FileSystemUtils::FileEqualsBytes(
    const std::filesystem::path& file_path,
    const void* data,
    size_t size_in_bytes) noexcept {
    if (file_path.empty() || (size_in_bytes > 0 && data == nullptr)) {
        return false;
    }

    const std::wstring ext_path = ToExtendedLengthPath(file_path.wstring(), true);
    HANDLE hfile = ::CreateFileW(
        ext_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);

    if (hfile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER file_size{};
    if (!::GetFileSizeEx(hfile, &file_size) ||
        static_cast<uint64_t>(file_size.QuadPart) != size_in_bytes) {
        ::CloseHandle(hfile);
        return false;
    }

    constexpr size_t kChunkSize = 64u * 1024u;
    std::array<uint8_t, kChunkSize> buffer{};
    const auto* expected_ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size_in_bytes;
    bool matches = true;

    while (remaining > 0) {
        const DWORD to_read =
            static_cast<DWORD>((std::min)(remaining, buffer.size()));
        DWORD bytes_read = 0;
        if (!::ReadFile(hfile, buffer.data(), to_read, &bytes_read, nullptr) ||
            bytes_read != to_read ||
            std::memcmp(buffer.data(), expected_ptr, bytes_read) != 0) {
            matches = false;
            break;
        }
        expected_ptr += bytes_read;
        remaining -= bytes_read;
    }

    ::CloseHandle(hfile);
    return matches;
}

std::wstring FileSystemUtils::Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string FileSystemUtils::WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string utf8(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        utf8.data(),
        needed,
        nullptr,
        nullptr);
    return utf8;
}

bool WriteWString(std::ofstream& ofs, std::wstring_view str) {
    uint32_t len = static_cast<uint32_t>(
        (std::min)(str.size(), static_cast<size_t>(kMaxSerializedStringChars)));
    if (len > 0 && len < str.size() && IsHighSurrogateChar(str[len - 1])) {
        --len;
    }
    if (!WritePod(ofs, len)) {
        return false;
    }
    if (len > 0) {
        ofs.write(
            reinterpret_cast<const char*>(str.data()),
            static_cast<std::streamsize>(len * sizeof(wchar_t)));
    }
    return ofs.good();
}

bool ReadWString(std::ifstream& ifs, std::wstring& out_str) {
    uint32_t len = 0;
    if (!ReadPod(ifs, len) || len > kMaxSerializedStringChars) {
        out_str.clear();
        return false;
    }
    out_str.resize(len);
    if (len > 0) {
        const auto byte_count = static_cast<std::streamsize>(len * sizeof(wchar_t));
        ifs.read(reinterpret_cast<char*>(out_str.data()), byte_count);
        if (!ifs.good() || ifs.gcount() != byte_count) {
            out_str.clear();
            return false;
        }
    }
    return true;
}

} // namespace liteshell::os
