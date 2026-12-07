#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::modules::file_manager {

struct ZipVirtualPath {
    std::wstring archive_path; // e.g., L"C:\\Downloads\\demo.zip"
    std::wstring inner_path;   // e.g., L"" (root) or L"docs/sub" (forward slashes, no leading/trailing slash)
};

struct ZipDirectoryItem {
    std::wstring name;          // direct child name (no slashes)
    std::wstring inner_path;    // full normalized inner path with '/' (no leading/trailing slash)
    bool is_directory{false};
    bool is_encrypted{false};
    uint64_t uncompressed_size{0};
    uint64_t last_write_time_100ns{0};
};

enum class ZipOpenError : uint8_t {
    None = 0,
    InvalidArchive = 1,
    FileNotFound = 2,
    AccessDenied = 3,
    IoError = 4,
    NotADirectory = 5,
};

class ZipArchiveReader {
public:
    // Returns true if path ends with ".zip" (case-insensitive).
    [[nodiscard]] static bool HasZipExtension(std::wstring_view path) noexcept;

    // Splits a path like "C:\a\b.zip" or "C:\a\b.zip\sub\file.txt" into archive_path + inner_path.
    // Verifies that archive_path exists on disk as a regular file (not a directory).
    [[nodiscard]] static std::optional<ZipVirtualPath> SplitZipVirtualPath(std::wstring_view raw_path);

    // Lists direct child files and folders under inner_dir ("" for archive root, or "dir/sub").
    [[nodiscard]] static bool ListDirectory(
        const std::wstring& archive_path,
        std::wstring_view inner_dir,
        std::vector<ZipDirectoryItem>& out_items,
        ZipOpenError* out_error = nullptr,
        uint32_t* out_win32_error = nullptr);

    // Extracts a single file or entire subtree (inner_target = "" extracts whole archive) into dest_root.
    // Returns true if at least one item was extracted cleanly (or empty dir created).
    [[nodiscard]] static bool ExtractToDirectory(
        const std::wstring& archive_path,
        std::wstring_view inner_target,
        const std::wstring& dest_root,
        bool preserve_target_name = false);

    // Extracts a single virtual file path (e.g., "C:\a\b.zip\dir\hello.txt") into a deterministic
    // per-archive temp folder and returns the extracted real filesystem path.
    [[nodiscard]] static std::wstring ExtractVirtualFileToTemp(
        const std::wstring& archive_path,
        std::wstring_view inner_file_path);

    // Extracts multiple virtual zip paths (files or folders) into a fresh temp staging folder
    // suitable for clipboard copy or outbound OLE drag-and-drop.
    [[nodiscard]] static std::vector<std::wstring> ExtractVirtualPathsToTempStage(
        const std::vector<std::wstring>& virtual_paths);

    // Returns true when `.zip` should be browsed natively inside LiteShell File Manager
    // (i.e. no explicit user override in HKCU\Software\LiteShell\FileAssociations\.zip, and
    // Windows default association is CompressedFolder / LiteShell / unassociated).
    [[nodiscard]] static bool ShouldBrowseZipInLiteShell() noexcept;
};

} // namespace liteshell::modules::file_manager
