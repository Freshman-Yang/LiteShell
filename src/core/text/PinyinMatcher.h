#pragma once

#include "os/pch.h"

namespace liteshell::core {

// ============================================================================
// Single-Instance Static Pinyin & Polyphone Bitmask Matcher
// Note: GeneratedPinyinMap.inc is compiled strictly once inside PinyinMatcher.cpp.
// ============================================================================

class PinyinMatcher {
public:
    // Converts mixed Chinese/English text into CamelCase full Pinyin
    // (e.g., "微信" -> "WeiXin", "百度cloud" -> "BaiDuCloud", "WPS文字" -> "WpsWenZi").
    // Returns an empty wstring if text contains no CJK Unified Ideographs (U+4E00..U+9FA5).
    [[nodiscard]] static std::wstring GetCamelPinyin(std::wstring_view text);

    // Returns the primary CamelCase Pinyin syllable for a single Hanzi (or "" if non-Hanzi).
    [[nodiscard]] static const char* GetHanziSyllable(wchar_t ch) noexcept;

    // Returns the 32-bit initial bitmask for a character:
    // - Hanzi (U+4E00..U+9FA5): bit 0..25 ('a'..'z') including polyphone initials (e.g. '重' -> C|Z, '行' -> X|H).
    // - ASCII letter ('a'..'z' / 'A'..'Z'): bit (tolower(ch) - 'a').
    // - Other characters: 0.
    [[nodiscard]] static uint32_t GetCharInitialMask(wchar_t ch) noexcept;

    // Zero-allocation O(N) initial bitmask substring matching.
    // Supports polyphone Hanzi initials and case-insensitive ASCII letters/digits
    // (e.g., query "xtgh" matches "系统规划.docx", "cz" matches "重庆").
    [[nodiscard]] static bool MatchInitials(
        std::wstring_view text,
        std::wstring_view query_initials,
        size_t* out_match_pos = nullptr) noexcept;

    [[nodiscard]] static bool MatchInitials(
        std::wstring_view text,
        std::string_view query_initials,
        size_t* out_match_pos = nullptr) noexcept;

    // Zero-allocation O(M) prefix-only initial bitmask matching (for Desktop Type-Ahead).
    [[nodiscard]] static bool MatchInitialsPrefix(
        std::wstring_view text,
        std::wstring_view query_initials) noexcept;

    // Zero-allocation 64-bit bitmask DP matcher supporting full Pinyin syllables,
    // partial final syllable prefixes, polyphone initials, and mixed ASCII/Hanzi substrings
    // (e.g., "weixin" / "weix" / "wx" -> "微信", "chongq" / "cq" -> "重庆").
    [[nodiscard]] static bool MatchPinyin(
        std::wstring_view text,
        std::wstring_view query,
        size_t* out_match_pos = nullptr,
        size_t* out_match_len = nullptr) noexcept;
};

} // namespace liteshell::core

namespace liteshell {
using core::PinyinMatcher;
} // namespace liteshell

using liteshell::core::PinyinMatcher;
