#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace liteshell::plugins::screen_capture {

// Resolves Screen Recordings save directory (custom_dir when valid, else <FOLDERID_Videos>\屏幕录制).
[[nodiscard]] std::filesystem::path ResolveScreenRecordingsSaveDir(
    std::wstring_view custom_dir = {},
    bool ensure_exists = true);

// Builds a collision-free timestamped path: "<dir>\<prefix>_YYYYMMDD_HHMMSS[_N]<extension_with_dot>".
[[nodiscard]] std::filesystem::path BuildUniqueTimestampedFilePath(
    const std::filesystem::path& dir,
    std::wstring_view prefix,
    std::wstring_view extension_with_dot);

// Sanitizes an arbitrary app/device display name for safe inclusion in a Windows filename.
[[nodiscard]] std::wstring SanitizeFileComponent(std::wstring_view raw_name);

} // namespace liteshell::plugins::screen_capture
