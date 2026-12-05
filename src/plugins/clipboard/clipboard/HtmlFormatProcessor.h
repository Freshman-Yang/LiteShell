#pragma once

#include "os/pch.h"
#include "plugins/clipboard/ui/ThemeAndLayout.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::plugins::clipboard {

enum class ClipPayloadKind : uint8_t {
    Empty = 0,
    PlainText = 1,
    RichText = 2,
    Image = 3,
    Files = 4,
};

struct RawClipboardPayload {
    ClipPayloadKind kind = ClipPayloadKind::Empty;
    uint64_t content_hash = 0;
    DWORD clipboard_seq_num = 0;

    std::wstring plain_text;
    std::vector<uint8_t> rtf_bytes;
    std::vector<uint8_t> html_bytes;
    std::vector<std::wstring> html_local_asset_files;
    std::vector<std::wstring> file_paths;

    std::vector<uint8_t> png_bytes;
    std::vector<uint8_t> thumb_png_bytes;
    uint32_t img_width = 0;
    uint32_t img_height = 0;
    bool image_before_text = false;
};

[[nodiscard]] bool IsSafeLocalFixedDriveFile(std::wstring_view path) noexcept;
[[nodiscard]] bool IsAllWhitespace(std::wstring_view str) noexcept;
[[nodiscard]] bool ExtractFirstRtfPictBytes(
    const std::vector<uint8_t>& rtf_bytes,
    std::vector<uint8_t>& out_image_bytes,
    size_t max_image_bytes = 32ULL * 1024ULL * 1024ULL,
    bool* out_image_before_text = nullptr);

[[nodiscard]] size_t FindIgnoreCase(
    std::string_view haystack,
    std::string_view needle,
    size_t start_pos = 0) noexcept;

[[nodiscard]] std::wstring Utf8OrAcpToWide(std::string_view str);
[[nodiscard]] bool IsWordAuxiliaryHtmlFile(std::wstring_view lower_file_name) noexcept;

[[nodiscard]] std::filesystem::path DetectHtmlBaseDir(
    std::string_view html,
    size_t* out_base_tag_start = nullptr,
    size_t* out_base_tag_end = nullptr);

void NormalizeWordHtmlForClipboardRestore(std::vector<uint8_t>& html_bytes);
[[nodiscard]] std::wstring ExtractPlainTextFromCfHtml(const std::vector<uint8_t>& bytes);
[[nodiscard]] bool TryBuildTabularPreviewFromCfHtml(
    const std::vector<uint8_t>& bytes,
    std::wstring& out_preview,
    size_t max_rows = 7,
    size_t max_chars_per_row = 80);

[[nodiscard]] uint64_t ComputeCanonicalHtmlFragmentHash(std::string_view html, uint64_t seed) noexcept;
[[nodiscard]] uint64_t ComputeCanonicalRtfHash(const std::vector<uint8_t>& rtf_bytes, uint64_t seed) noexcept;

class HtmlFormatProcessor {
public:
    static void AnalyzeAndPrepareHtmlResources(
        std::vector<uint8_t>& html_bytes,
        std::vector<std::wstring>& out_asset_files,
        std::vector<uint8_t>* out_first_image_bytes = nullptr,
        uint64_t* out_asset_feature_hash = nullptr,
        size_t max_asset_file_bytes = 32ULL * 1024ULL * 1024ULL,
        bool* out_first_image_before_text = nullptr);

    static bool PersistHtmlAssetsAndRewriteUris(
        std::vector<uint8_t>& html_bytes,
        const std::vector<std::wstring>& source_asset_files,
        const std::filesystem::path& target_asset_dir,
        size_t max_asset_file_bytes = 32ULL * 1024ULL * 1024ULL);

    static void RewriteStoredHtmlForClipboard(std::vector<uint8_t>& html_bytes);
};

} // namespace liteshell::plugins::clipboard
