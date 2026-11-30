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

// Case-insensitive & slash-normalized 64-bit FNV-1a hash for Windows file paths and targets.
[[nodiscard]] constexpr uint64_t HashNormalizedPathFnv1a64(
    std::wstring_view path, uint64_t seed = kFnv1aOffsetBasis64) noexcept {
    uint64_t hash = seed;
    for (wchar_t wch : path) {
        if (wch == L'/') {
            wch = L'\\';
        } else if (wch >= L'A' && wch <= L'Z') {
            wch = static_cast<wchar_t>(wch - L'A' + L'a');
        }
        const auto code = static_cast<uint16_t>(wch);
        hash ^= static_cast<uint64_t>(code & 0xFFu);
        hash *= kFnv1aPrime64;
        hash ^= static_cast<uint64_t>((code >> 8) & 0xFFu);
        hash *= kFnv1aPrime64;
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
