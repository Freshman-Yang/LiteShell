#pragma once

#include "os/pch.h"
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace liteshell::plugins::clipboard {

namespace TierLimits {
    inline constexpr uint64_t kSafeDocFileBytes              = 20ULL * 1024ULL * 1024ULL;

    // Green zone (saved source document <= 20 MB)
    inline constexpr size_t   kGreenLargePlainTextBytes      = 512ULL * 1024ULL;
    inline constexpr size_t   kGreenLargeTotalLines          = 5000;
    inline constexpr size_t   kGreenSmallMaxEmptyLines       = 10;
    inline constexpr size_t   kGreenSmallMaxPlainTextBytes   = 50ULL * 1024ULL;

    // Alert zone (unsaved document or source document > 20 MB)
    inline constexpr size_t   kAlertSmallMaxEmptyLines       = 8;
    inline constexpr size_t   kAlertSmallMaxTotalLines       = 40;
    inline constexpr size_t   kAlertSmallMaxPlainTextBytes   = 30ULL * 1024ULL;

    inline constexpr size_t   kAlertMediumMaxEmptyLines      = 18;
    inline constexpr size_t   kAlertMediumMaxTotalLines      = 90;
    inline constexpr size_t   kAlertMediumMaxPlainTextBytes  = 80ULL * 1024ULL;

    // Post-HTML fetch verification before touching CF_RTF
    // Beyond ~12 MB of compressed source images, hex-encoded CF_RTF inevitably exceeds the 32 MB cap.
    inline constexpr uint64_t kMaxHtmlFetchMsForRtf          = 800;
    inline constexpr size_t   kSmallMaxHtmlBytes             = 2ULL * 1024ULL * 1024ULL;
    inline constexpr size_t   kSmallMaxImageCount            = 8;
    inline constexpr uint64_t kSmallMaxTotalImgBytes         = 12ULL * 1024ULL * 1024ULL;
} // namespace TierLimits

struct PlainTextMetrics {
    size_t total_lines = 0;
    size_t empty_lines = 0;
};

class OfficePolicy {
public:
    // Checks privacy/cloud exclusion formats assuming the caller ALREADY holds OpenClipboard:
    // - ExcludeClipboardContentFromMonitorProcessing
    // - CanIncludeInClipboardHistory == 0 (fail-closed if unreadable)
    // - ClipboardViewerIgnore
    [[nodiscard]] static bool IsPrivacyExcludedInOpenClipboard() noexcept;

    // Checks whether the current clipboard owner is Excel / WPS Spreadsheets (ET).
    [[nodiscard]] static bool IsSpreadsheetClipboardOwner() noexcept;

    // Estimates whether an Office/WPS spreadsheet selection would delay-render an oversized
    // bitmap exceeding max_office_bytes using already-captured text/HTML sizes without touching CF_DIB.
    [[nodiscard]] static bool ShouldSkipOversizedOfficeImage(
        std::wstring_view unicode_text,
        size_t html_bytes_len,
        size_t max_office_bytes = 16ULL * 1024ULL * 1024ULL) noexcept;

    // Fast O(N) paragraph & empty-line metrics for Word image-paragraph pre-estimation.
    [[nodiscard]] static PlainTextMetrics AnalyzePlainTextMetrics(std::wstring_view text) noexcept;

    // Side-effect-free Word source .docx file size sniffer: checks Object Descriptor and
    // resolves saved Word documents via ROT / process / MRU without touching delay-rendered
    // ObjectLink (which would otherwise force Word to inject OLE_LINK bookmarks).
    [[nodiscard]] static uint64_t SniffWordDocumentSizeFromClipboard(
        UINT cf_object_descriptor,
        UINT cf_object_link) noexcept;

    // Post-HTML fetch evaluation to decide whether CF_RTF is safe to read without stalling Word.
    [[nodiscard]] static bool EvaluateHtmlForSmallTier(
        const std::vector<uint8_t>& html_bytes,
        uint64_t max_total_img_bytes = TierLimits::kSmallMaxTotalImgBytes);
};

} // namespace liteshell::plugins::clipboard
