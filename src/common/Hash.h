#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace liteshell {

// ============================================================================
// 64-bit FNV-1a Constants
// ============================================================================

inline constexpr uint64_t kFnv1aOffsetBasis64 = 14695981039346656037ULL;
inline constexpr uint64_t kFnv1aPrime64 = 1099511628211ULL;
inline constexpr uint64_t kFnv1aOffsetBasis = kFnv1aOffsetBasis64;

// WIC memory buffer length parameters use UINT/DWORD; validate lossless fit before casting.
[[nodiscard]] inline constexpr bool FitsWicBuffer(size_t size) noexcept {
    return size > 0 && size <= static_cast<size_t>((std::numeric_limits<uint32_t>::max)());
}

// ============================================================================
// Compile-Time & Runtime 64-bit FNV-1a String Hashing
// ============================================================================

[[nodiscard]] constexpr uint64_t HashFnv1a64(
    std::string_view text, uint64_t seed = kFnv1aOffsetBasis64) noexcept {
    uint64_t hash = seed;
    for (char ch : text) {
        hash ^= static_cast<uint64_t>(static_cast<uint8_t>(ch));
        hash *= kFnv1aPrime64;
    }
    return hash;
}

[[nodiscard]] constexpr uint64_t HashFnv1a64(
    std::wstring_view text, uint64_t seed = kFnv1aOffsetBasis64) noexcept {
    uint64_t hash = seed;
    for (wchar_t wch : text) {
        const auto code = static_cast<uint16_t>(wch);
        hash ^= static_cast<uint64_t>(code & 0xFFu);
        hash *= kFnv1aPrime64;
        hash ^= static_cast<uint64_t>((code >> 8) & 0xFFu);
        hash *= kFnv1aPrime64;
    }
    return hash;
}

namespace detail {

[[nodiscard]] constexpr bool IsPathSepW(wchar_t ch) noexcept {
    return ch == L'\\' || ch == L'/';
}

[[nodiscard]] constexpr wchar_t ToLowerAsciiCharW(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
}

[[nodiscard]] constexpr bool EqualsAsciiIgnoreCaseW(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAsciiCharW(a[i]) != ToLowerAsciiCharW(b[i])) {
            return false;
        }
    }
    return true;
}

constexpr void FeedFnv1aWChar(uint64_t& hash, wchar_t wch) noexcept {
    const auto code = static_cast<uint16_t>(wch);
    hash ^= static_cast<uint64_t>(code & 0xFFu);
    hash *= kFnv1aPrime64;
    hash ^= static_cast<uint64_t>((code >> 8) & 0xFFu);
    hash *= kFnv1aPrime64;
}

struct WslPathSplitView {
    std::wstring_view distro;
    std::wstring_view subpath;
    size_t host_end_offset = 0;
    size_t distro_end_offset = 0;
    size_t subpath_start_offset = 0;
};

// Zero-allocation constexpr parser for WSL Plan 9 UNC paths:
//   \\wsl.localhost\<distro>\<subpath>, \\wsl$\<distro>\<subpath>,
//   \\?\UNC\wsl.localhost\<distro>\<subpath>, \\?\UNC\wsl$\<distro>\<subpath>
// (and forward-slash equivalents).
// Fast-rejects 99%+ of ordinary Windows paths ("C:\...", "shell:...") on the first character.
[[nodiscard]] constexpr bool TrySplitWslPathView(
    std::wstring_view path,
    WslPathSplitView& out) noexcept {
    out = {};
    if (path.size() < 6 || !IsPathSepW(path[0]) || !IsPathSepW(path[1])) {
        return false;
    }

    size_t host_start = 2;
    if (path.size() >= 12 &&
        path[2] == L'?' && IsPathSepW(path[3]) &&
        EqualsAsciiIgnoreCaseW(path.substr(4, 3), L"UNC") &&
        IsPathSepW(path[7])) {
        host_start = 8;
    }

    size_t host_end = host_start;
    while (host_end < path.size() && !IsPathSepW(path[host_end])) {
        ++host_end;
    }
    const std::wstring_view host = path.substr(host_start, host_end - host_start);
    if (!EqualsAsciiIgnoreCaseW(host, L"wsl.localhost") &&
        !EqualsAsciiIgnoreCaseW(host, L"wsl$")) {
        return false;
    }

    out.host_end_offset = host_end;
    size_t pos = host_end;
    while (pos < path.size() && IsPathSepW(path[pos])) {
        ++pos;
    }
    if (pos >= path.size()) {
        out.distro_end_offset = host_end;
        out.subpath_start_offset = path.size();
        return true;
    }

    const size_t distro_start = pos;
    while (pos < path.size() && !IsPathSepW(path[pos])) {
        ++pos;
    }
    out.distro = path.substr(distro_start, pos - distro_start);
    out.distro_end_offset = pos;

    while (pos < path.size() && IsPathSepW(path[pos])) {
        ++pos;
    }
    size_t sub_end = path.size();
    while (sub_end > pos && IsPathSepW(path[sub_end - 1])) {
        --sub_end;
    }
    out.subpath_start_offset = pos;
    if (sub_end > pos) {
        out.subpath = path.substr(pos, sub_end - pos);
    }
    return true;
}

struct WpdPathSplitView {
    std::wstring_view device_token;
    std::wstring_view subpath;
    size_t token_end_offset = 0;
    size_t subpath_start_offset = 0;
};

// Zero-allocation constexpr parser for WPD portable device virtual paths:
//   wpd:\<device_token>  or  wpd:\<device_token>\<storage>\<subpath>
[[nodiscard]] constexpr bool TrySplitWpdPathView(
    std::wstring_view path,
    WpdPathSplitView& out) noexcept {
    out = {};
    if (path.size() < 6 ||
        (path[0] != L'w' && path[0] != L'W') ||
        !EqualsAsciiIgnoreCaseW(path.substr(0, 4), L"wpd:") ||
        !IsPathSepW(path[4])) {
        return false;
    }

    size_t pos = 5;
    while (pos < path.size() && IsPathSepW(path[pos])) {
        ++pos;
    }
    if (pos >= path.size()) {
        return false;
    }

    const size_t token_start = pos;
    while (pos < path.size() && !IsPathSepW(path[pos])) {
        ++pos;
    }
    out.device_token = path.substr(token_start, pos - token_start);
    out.token_end_offset = pos;
    if (out.device_token.empty()) {
        return false;
    }

    while (pos < path.size() && IsPathSepW(path[pos])) {
        ++pos;
    }
    size_t sub_end = path.size();
    while (sub_end > pos && IsPathSepW(path[sub_end - 1])) {
        --sub_end;
    }
    out.subpath_start_offset = pos;
    if (sub_end > pos) {
        out.subpath = path.substr(pos, sub_end - pos);
    }
    return true;
}

} // namespace detail

// Checks whether a path is a WPD portable device virtual path ("wpd:\<token>...").
[[nodiscard]] constexpr bool IsWpdPathView(std::wstring_view path) noexcept {
    detail::WpdPathSplitView split{};
    return detail::TrySplitWpdPathView(path, split);
}

// WPD-aware equality for portable device virtual paths:
// - Scheme ("wpd:\") and device token are ASCII case-insensitive.
// - Storage & subpath components are strictly case-sensitive (Android/Linux MTP/PTP semantics).
[[nodiscard]] constexpr bool AreWpdNormalizedPathsEqual(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    detail::WpdPathSplitView sa{};
    detail::WpdPathSplitView sb{};
    if (!detail::TrySplitWpdPathView(a, sa) || !detail::TrySplitWpdPathView(b, sb)) {
        return false;
    }
    if (!detail::EqualsAsciiIgnoreCaseW(sa.device_token, sb.device_token)) {
        return false;
    }
    size_t ia = 0;
    size_t ib = 0;
    while (ia < sa.subpath.size() && ib < sb.subpath.size()) {
        const bool sep_a = detail::IsPathSepW(sa.subpath[ia]);
        const bool sep_b = detail::IsPathSepW(sb.subpath[ib]);
        if (sep_a != sep_b) {
            return false;
        }
        if (sep_a) {
            while (ia < sa.subpath.size() && detail::IsPathSepW(sa.subpath[ia])) {
                ++ia;
            }
            while (ib < sb.subpath.size() && detail::IsPathSepW(sb.subpath[ib])) {
                ++ib;
            }
        } else {
            if (sa.subpath[ia] != sb.subpath[ib]) {
                return false;
            }
            ++ia;
            ++ib;
        }
    }
    return ia == sa.subpath.size() && ib == sb.subpath.size();
}

// WPD-aware equal-or-descendant check for portable device virtual paths.
[[nodiscard]] constexpr bool IsWpdPathEqualOrDescendant(
    std::wstring_view candidate,
    std::wstring_view ancestor,
    size_t* out_matched_prefix_len = nullptr) noexcept {
    detail::WpdPathSplitView sc{};
    detail::WpdPathSplitView sa{};
    if (!detail::TrySplitWpdPathView(candidate, sc) || !detail::TrySplitWpdPathView(ancestor, sa)) {
        return false;
    }
    if (!detail::EqualsAsciiIgnoreCaseW(sc.device_token, sa.device_token)) {
        return false;
    }
    if (sa.subpath.empty()) {
        if (out_matched_prefix_len != nullptr) {
            *out_matched_prefix_len = sc.token_end_offset;
        }
        return true;
    }
    size_t ic = 0;
    size_t ia = 0;
    while (ia < sa.subpath.size()) {
        if (ic >= sc.subpath.size()) {
            return false;
        }
        const bool sep_a = detail::IsPathSepW(sa.subpath[ia]);
        const bool sep_c = detail::IsPathSepW(sc.subpath[ic]);
        if (sep_a != sep_c) {
            return false;
        }
        if (sep_a) {
            while (ia < sa.subpath.size() && detail::IsPathSepW(sa.subpath[ia])) {
                ++ia;
            }
            while (ic < sc.subpath.size() && detail::IsPathSepW(sc.subpath[ic])) {
                ++ic;
            }
        } else {
            if (sc.subpath[ic] != sa.subpath[ia]) {
                return false;
            }
            ++ic;
            ++ia;
        }
    }
    if (ic < sc.subpath.size() && !detail::IsPathSepW(sc.subpath[ic])) {
        return false;
    }
    if (out_matched_prefix_len != nullptr) {
        *out_matched_prefix_len = sc.subpath_start_offset + ic;
    }
    return true;
}

// Checks whether a path is a WSL Plan 9 UNC path ("\\wsl.localhost\..." / "\\wsl$\..." / "\\?\UNC\wsl...").
[[nodiscard]] constexpr bool IsWslUncPathView(std::wstring_view path) noexcept {
    detail::WslPathSplitView split{};
    return detail::TrySplitWslPathView(path, split);
}

// WSL-aware equality for Plan 9 UNC paths:
// - Host ("wsl.localhost" / "wsl$") and distribution name are case-insensitive & alias-canonicalized.
// - Linux VFS subpath components are strictly case-sensitive with collapsed '/'/'\' separators.
[[nodiscard]] constexpr bool AreWslNormalizedPathsEqual(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    detail::WslPathSplitView sa{};
    detail::WslPathSplitView sb{};
    if (!detail::TrySplitWslPathView(a, sa) || !detail::TrySplitWslPathView(b, sb)) {
        return false;
    }
    if (!detail::EqualsAsciiIgnoreCaseW(sa.distro, sb.distro)) {
        return false;
    }
    size_t ia = 0;
    size_t ib = 0;
    while (ia < sa.subpath.size() && ib < sb.subpath.size()) {
        const bool sep_a = detail::IsPathSepW(sa.subpath[ia]);
        const bool sep_b = detail::IsPathSepW(sb.subpath[ib]);
        if (sep_a != sep_b) {
            return false;
        }
        if (sep_a) {
            while (ia < sa.subpath.size() && detail::IsPathSepW(sa.subpath[ia])) {
                ++ia;
            }
            while (ib < sb.subpath.size() && detail::IsPathSepW(sb.subpath[ib])) {
                ++ib;
            }
        } else {
            if (sa.subpath[ia] != sb.subpath[ib]) {
                return false;
            }
            ++ia;
            ++ib;
        }
    }
    return ia == sa.subpath.size() && ib == sb.subpath.size();
}

// WSL-aware equal-or-descendant check for Plan 9 UNC paths.
// When matched and out_matched_prefix_len != nullptr, writes the exact offset in `candidate`
// immediately after the matched ancestor component (before any trailing separator).
[[nodiscard]] constexpr bool IsWslPathEqualOrDescendant(
    std::wstring_view candidate,
    std::wstring_view ancestor,
    size_t* out_matched_prefix_len = nullptr) noexcept {
    detail::WslPathSplitView sc{};
    detail::WslPathSplitView sa{};
    if (!detail::TrySplitWslPathView(candidate, sc) || !detail::TrySplitWslPathView(ancestor, sa)) {
        return false;
    }
    if (sa.distro.empty()) {
        if (out_matched_prefix_len != nullptr) {
            *out_matched_prefix_len = sc.host_end_offset;
        }
        return true;
    }
    if (!detail::EqualsAsciiIgnoreCaseW(sc.distro, sa.distro)) {
        return false;
    }
    if (sa.subpath.empty()) {
        if (out_matched_prefix_len != nullptr) {
            *out_matched_prefix_len = sc.distro_end_offset;
        }
        return true;
    }
    size_t ic = 0;
    size_t ia = 0;
    while (ia < sa.subpath.size()) {
        if (ic >= sc.subpath.size()) {
            return false;
        }
        const bool sep_a = detail::IsPathSepW(sa.subpath[ia]);
        const bool sep_c = detail::IsPathSepW(sc.subpath[ic]);
        if (sep_a != sep_c) {
            return false;
        }
        if (sep_a) {
            while (ia < sa.subpath.size() && detail::IsPathSepW(sa.subpath[ia])) {
                ++ia;
            }
            while (ic < sc.subpath.size() && detail::IsPathSepW(sc.subpath[ic])) {
                ++ic;
            }
        } else {
            if (sc.subpath[ic] != sa.subpath[ia]) {
                return false;
            }
            ++ic;
            ++ia;
        }
    }
    if (ic < sc.subpath.size() && !detail::IsPathSepW(sc.subpath[ic])) {
        return false;
    }
    if (out_matched_prefix_len != nullptr) {
        *out_matched_prefix_len = sc.subpath_start_offset + ic;
    }
    return true;
}

// Slash-normalized 64-bit FNV-1a hash for Windows & WSL file paths and targets.
// - Ordinary Windows paths & virtual identifiers: ASCII case-insensitive, '/' normalized to '\'.
// - WSL Plan 9 UNC paths ("\\wsl.localhost\...", "\\wsl$\...", "\\?\UNC\wsl..."):
//   host canonicalized to "\\wsl.localhost", distro name ASCII-lowercased, and Linux VFS subpath
//   hashed strictly case-sensitively with collapsed separators.
[[nodiscard]] constexpr uint64_t HashNormalizedPathFnv1a64(
    std::wstring_view path, uint64_t seed = kFnv1aOffsetBasis64) noexcept {
    detail::WslPathSplitView wsl{};
    if (detail::TrySplitWslPathView(path, wsl)) {
        uint64_t hash = seed;
        constexpr std::wstring_view kCanonWslHost = L"\\\\wsl.localhost";
        for (const wchar_t wch : kCanonWslHost) {
            detail::FeedFnv1aWChar(hash, wch);
        }
        if (!wsl.distro.empty()) {
            detail::FeedFnv1aWChar(hash, L'\\');
            for (const wchar_t wch : wsl.distro) {
                detail::FeedFnv1aWChar(hash, detail::ToLowerAsciiCharW(wch));
            }
        }
        if (!wsl.subpath.empty()) {
            detail::FeedFnv1aWChar(hash, L'\\');
            bool prev_sep = false;
            for (const wchar_t wch : wsl.subpath) {
                if (detail::IsPathSepW(wch)) {
                    if (!prev_sep) {
                        detail::FeedFnv1aWChar(hash, L'\\');
                        prev_sep = true;
                    }
                } else {
                    detail::FeedFnv1aWChar(hash, wch);
                    prev_sep = false;
                }
            }
        }
        return hash;
    }

    detail::WpdPathSplitView wpd{};
    if (detail::TrySplitWpdPathView(path, wpd)) {
        uint64_t hash = seed;
        constexpr std::wstring_view kCanonWpdPrefix = L"wpd:\\";
        for (const wchar_t wch : kCanonWpdPrefix) {
            detail::FeedFnv1aWChar(hash, wch);
        }
        for (const wchar_t wch : wpd.device_token) {
            detail::FeedFnv1aWChar(hash, detail::ToLowerAsciiCharW(wch));
        }
        if (!wpd.subpath.empty()) {
            detail::FeedFnv1aWChar(hash, L'\\');
            bool prev_sep = false;
            for (const wchar_t wch : wpd.subpath) {
                if (detail::IsPathSepW(wch)) {
                    if (!prev_sep) {
                        detail::FeedFnv1aWChar(hash, L'\\');
                        prev_sep = true;
                    }
                } else {
                    detail::FeedFnv1aWChar(hash, wch);
                    prev_sep = false;
                }
            }
        }
        return hash;
    }

    uint64_t hash = seed;
    for (wchar_t wch : path) {
        if (wch == L'/') {
            wch = L'\\';
        } else if (wch >= L'A' && wch <= L'Z') {
            wch = static_cast<wchar_t>(wch - L'A' + L'a');
        }
        detail::FeedFnv1aWChar(hash, wch);
    }
    return hash;
}

// ============================================================================
// Sampled Binary Buffer FNV-1a Hash (for Clipboard / Large Blobs)
// ============================================================================

// Computes 64-bit FNV-1a candidate hash over arbitrary memory buffers.
// Full hash up to 2 MB; samples head, middle, and tail 256 KB chunks for larger payloads.
[[nodiscard]] inline uint64_t ComputeFnv1aHash(
    const void* data, size_t size, uint64_t seed = kFnv1aOffsetBasis64) noexcept {
    if (data == nullptr || size == 0) {
        return seed;
    }

    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = seed ^ static_cast<uint64_t>(size);
    hash *= kFnv1aPrime64;

    constexpr size_t kFullHashThreshold = 2ULL * 1024ULL * 1024ULL; // 2 MB
    constexpr size_t kSampleChunkSize = 256ULL * 1024ULL;           // 256 KB

    if (size <= kFullHashThreshold) {
        for (size_t i = 0; i < size; ++i) {
            hash ^= static_cast<uint64_t>(bytes[i]);
            hash *= kFnv1aPrime64;
        }
    } else {
        const size_t offsets[3] = {0, (size - kSampleChunkSize) / 2, size - kSampleChunkSize};
        for (size_t offset : offsets) {
            for (size_t i = 0; i < kSampleChunkSize; ++i) {
                hash ^= static_cast<uint64_t>(bytes[offset + i]);
                hash *= kFnv1aPrime64;
            }
        }
    }
    return hash;
}

// ============================================================================
// 64-bit Short Hex ID Formatting (7.3.3 pinned.toml 16-char Hex ID)
// ============================================================================

[[nodiscard]] constexpr std::array<char, 16> FormatHashHex64Chars(uint64_t hash) noexcept {
    constexpr char kHexDigits[] = "0123456789abcdef";
    std::array<char, 16> out{};
    for (size_t i = 0; i < 16; ++i) {
        const unsigned shift = static_cast<unsigned>((15 - i) * 4);
        out[i] = kHexDigits[(hash >> shift) & 0x0Fu];
    }
    return out;
}

[[nodiscard]] inline std::string FormatHashHex64(uint64_t hash) {
    const auto chars = FormatHashHex64Chars(hash);
    return std::string(chars.data(), chars.size());
}

[[nodiscard]] inline std::wstring FormatHashHex64W(uint64_t hash) {
    const auto chars = FormatHashHex64Chars(hash);
    std::wstring result(16, L'0');
    for (size_t i = 0; i < 16; ++i) {
        result[i] = static_cast<wchar_t>(chars[i]);
    }
    return result;
}

// Generates a deterministic 16-character lowercase hex short ID from a target path/URI.
[[nodiscard]] inline std::string ComputeShortHashId(std::wstring_view target) {
    return FormatHashHex64(HashNormalizedPathFnv1a64(target));
}

[[nodiscard]] inline std::wstring ComputeShortHashIdW(std::wstring_view target) {
    return FormatHashHex64W(HashNormalizedPathFnv1a64(target));
}

namespace literals {

[[nodiscard]] constexpr uint64_t operator""_fnv1a(const char* str, size_t len) noexcept {
    return HashFnv1a64(std::string_view{str, len});
}

[[nodiscard]] constexpr uint64_t operator""_fnv1a(const wchar_t* str, size_t len) noexcept {
    return HashFnv1a64(std::wstring_view{str, len});
}

} // namespace literals

} // namespace liteshell
