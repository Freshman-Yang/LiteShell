#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Long-Path Normalization, Atomic File Write & Binary Stream Utilities
// ============================================================================

inline constexpr uint32_t kMaxSerializedStringChars = 4096;

[[nodiscard]] inline constexpr bool IsHighSurrogateChar(wchar_t ch) noexcept {
    return ch >= 0xD800 && ch <= 0xDBFF;
}

class FileSystemUtils {
public:
    // Converts a Windows path into extended-length "\\?\" or "\\?\UNC\" form when needed
    // so paths exceeding MAX_PATH (260 chars) up to 32,767 chars work seamlessly.
    [[nodiscard]] static std::wstring ToExtendedLengthPath(
        std::wstring_view path, bool always_prefix = false);

    // Strips leading "\\?\" or "\\?\UNC\" for UI display or shell APIs that dislike "\\?\".
    [[nodiscard]] static std::wstring StripExtendedLengthPrefix(std::wstring_view path);

    // Resolves the directory containing the currently running executable.
    [[nodiscard]] static std::filesystem::path GetExecutableDirectory();

    // Returns true iff "<ExeDir>\portable.flag" exists.
    [[nodiscard]] static bool IsPortableModeEnabled() noexcept;

    // Resolves the LiteShell user configuration root directory:
    // - Portable mode (<ExeDir>\portable.flag): <ExeDir>
    // - Standard mode: %APPDATA%\LiteShell (Roaming)
    [[nodiscard]] static std::filesystem::path ResolveConfigRootDirectory(
        bool* out_is_portable = nullptr);

    // Resolves the LiteShell local state/cache/logs/dumps root directory:
    // - Portable mode (<ExeDir>\portable.flag): <ExeDir>
    // - Standard mode: %LOCALAPPDATA%\LiteShell (Local)
    [[nodiscard]] static std::filesystem::path ResolveLocalStateRootDirectory(
        bool* out_is_portable = nullptr);

    // Alias for ResolveLocalStateRootDirectory (used for logs, dumps, and machine-local data).
    [[nodiscard]] static std::filesystem::path ResolveDataRootDirectory(
        bool* out_is_portable = nullptr);

    // Ensures directory hierarchy exists (supports extended-length paths).
    [[nodiscard]] static bool EnsureDirectoryExists(const std::filesystem::path& dir_path) noexcept;

    // Validates that a single filename segment contains no path traversal or illegal Win32 characters.
    [[nodiscard]] static bool IsSafeFileName(std::wstring_view file_name) noexcept;

    // Atomic file write: writes to "<path>.tmp", flushes OS buffers via FlushFileBuffers,
    // and atomically replaces the destination via MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH).
    [[nodiscard]] static bool WriteFileAtomic(
        const std::filesystem::path& file_path,
        const void* data,
        size_t size_in_bytes) noexcept;

    [[nodiscard]] static bool AtomicWriteFile(
        const std::filesystem::path& file_path,
        const void* data,
        size_t size_in_bytes) noexcept {
        return WriteFileAtomic(file_path, data, size_in_bytes);
    }

    [[nodiscard]] static bool WriteTextFileAtomic(
        const std::filesystem::path& file_path,
        std::string_view utf8_text) noexcept;

    // Direct binary & text read/write helpers (compatible with LiteClip FileUtils)
    [[nodiscard]] static bool WriteBinaryFile(
        const std::filesystem::path& file_path,
        const void* data,
        size_t size_in_bytes) noexcept;

    [[nodiscard]] static bool ReadBinaryFile(
        const std::filesystem::path& file_path,
        std::vector<uint8_t>& out_bytes);

    [[nodiscard]] static bool ReadTextFileUtf8(
        const std::filesystem::path& file_path,
        std::string& out_utf8);

    [[nodiscard]] static bool ReadUtf16File(
        const std::filesystem::path& file_path,
        std::wstring& out_text);

    // Chunked byte-for-byte comparison against an on-disk file (used after sampled hash match).
    [[nodiscard]] static bool FileEqualsBytes(
        const std::filesystem::path& file_path,
        const void* data,
        size_t size_in_bytes) noexcept;

    // UTF-8 <-> UTF-16 lossless conversion helpers
    [[nodiscard]] static std::wstring Utf8ToWide(std::string_view utf8);
    [[nodiscard]] static std::string WideToUtf8(std::wstring_view wide);
};

// Binary stream POD & WString serialization helpers (from LiteClip FileUtils.h)
template <typename T>
[[nodiscard]] bool WritePod(std::ofstream& ofs, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>, "WritePod requires trivially copyable type");
    ofs.write(reinterpret_cast<const char*>(&value), sizeof(T));
    return ofs.good();
}

template <typename T>
[[nodiscard]] bool ReadPod(std::ifstream& ifs, T& out_value) {
    static_assert(std::is_trivially_copyable_v<T>, "ReadPod requires trivially copyable type");
    ifs.read(reinterpret_cast<char*>(&out_value), sizeof(T));
    return ifs.good() && static_cast<size_t>(ifs.gcount()) == sizeof(T);
}

[[nodiscard]] bool WriteWString(std::ofstream& ofs, std::wstring_view str);
[[nodiscard]] bool ReadWString(std::ifstream& ifs, std::wstring& out_str);

} // namespace liteshell::os

namespace liteshell {
using os::FileSystemUtils;
using os::IsHighSurrogateChar;
using os::kMaxSerializedStringChars;
using os::ReadPod;
using os::ReadWString;
using os::WritePod;
using os::WriteWString;
} // namespace liteshell
