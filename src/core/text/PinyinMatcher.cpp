#include "os/pch.h"
#include "core/text/PinyinMatcher.h"
#include "core/text/GeneratedPinyinMap.inc"
#include <bit>

namespace liteshell::core {

namespace {

[[nodiscard]] constexpr wchar_t FoldAsciiLower(wchar_t ch) noexcept {
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ch;
}

[[nodiscard]] constexpr bool MatchSingleCharInitial(wchar_t text_ch, wchar_t query_ch) noexcept {
    const wchar_t q_lower = FoldAsciiLower(query_ch);
    if (q_lower >= L'a' && q_lower <= L'z') {
        const uint32_t q_bit = 1u << static_cast<unsigned>(q_lower - L'a');
        if (text_ch >= 0x4E00 && text_ch <= 0x9FA5) {
            return (GetHanziInitialMask(text_ch) & q_bit) != 0;
        }
        return FoldAsciiLower(text_ch) == q_lower;
    }
    return FoldAsciiLower(text_ch) == q_lower;
}

} // namespace

std::wstring PinyinMatcher::GetCamelPinyin(std::wstring_view text) {
    // 1. 极速预检：若文本中不包含任何汉字（纯英文/数字软件名），直接返回空串！
    //    既节省近一半应用的堆内存，又避免 Search 时对纯英文名在 Name 和 Pinyin 通道重复跑两次 DFS。
    bool hasHanzi = false;
    for (wchar_t ch : text) {
        if (ch >= 0x4E00 && ch <= 0x9FA5) {
            hasHanzi = true;
            break;
        }
    }
    if (!hasHanzi) {
        return {};
    }

    std::wstring result;
    result.reserve(text.size() * 4);

    // 标记下一个遇到的英文字母是否处于新词起点（词首、汉字后、数字后或分隔符后）
    bool is_word_start = true;
    wchar_t prev_raw_char = 0;

    for (wchar_t ch : text) {
        // 1. 处理标准汉字范围 (CJK Unified Ideographs 0x4E00 - 0x9FA5)
        if (ch >= 0x4E00 && ch <= 0x9FA5) {
            const char* syllable = GetHanziCamelPinyin(ch);
            if (syllable != nullptr && syllable[0] != '\0') {
                for (const char* p = syllable; *p != '\0'; ++p) {
                    result.push_back(static_cast<wchar_t>(*p));
                }
            }
            is_word_start = true;
        }
        // 2. 处理 ASCII 英文字母（规范化为标准驼峰，防止 "WPS文字" -> "WPSWenZi" 或 "DirectX诊断" -> "DirectXZhen" 发生大写粘连）
        else if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')) {
            const bool is_upper = (ch >= L'A' && ch <= L'Z');
            const bool prev_was_lower = (prev_raw_char >= L'a' && prev_raw_char <= L'z');

            // 仅当处于新词起点，或者原本就是“小写转大写”的标准驼峰边界（如 WeChat 的 C）时，才输出大写；
            // 连续大写字母（如 WPS、QQ、DirectX 的 X）后续字母转为小写（Wps、Qq、Directx），确保每个词只有一个大写锚点！
            if (is_word_start || (is_upper && prev_was_lower)) {
                result.push_back(is_upper ? ch : static_cast<wchar_t>(ch - 32));
            } else {
                result.push_back(is_upper ? static_cast<wchar_t>(ch + 32) : ch);
            }
            is_word_start = false;
        }
        // 3. 处理 ASCII 数字
        else if (ch >= L'0' && ch <= L'9') {
            result.push_back(ch);
            is_word_start = true;
        }
        // 4. 空白符、标点符号及其他非索引字符
        else {
            is_word_start = true;
        }

        prev_raw_char = ch;
    }

    return result;
}

const char* PinyinMatcher::GetHanziSyllable(wchar_t ch) noexcept {
    return GetHanziCamelPinyin(ch);
}

uint32_t PinyinMatcher::GetCharInitialMask(wchar_t ch) noexcept {
    if (ch >= 0x4E00 && ch <= 0x9FA5) {
        return GetHanziInitialMask(ch);
    }
    const wchar_t lower = FoldAsciiLower(ch);
    if (lower >= L'a' && lower <= L'z') {
        return 1u << static_cast<unsigned>(lower - L'a');
    }
    return 0u;
}

bool PinyinMatcher::MatchInitials(
    std::wstring_view text,
    std::wstring_view query_initials,
    size_t* out_match_pos) noexcept {
    if (query_initials.empty()) {
        if (out_match_pos != nullptr) {
            *out_match_pos = 0;
        }
        return true;
    }

    if (query_initials.size() > text.size()) {
        return false;
    }

    const size_t max_start = text.size() - query_initials.size();
    for (size_t start = 0; start <= max_start; ++start) {
        bool all_matched = true;
        for (size_t j = 0; j < query_initials.size(); ++j) {
            if (!MatchSingleCharInitial(text[start + j], query_initials[j])) {
                all_matched = false;
                break;
            }
        }
        if (all_matched) {
            if (out_match_pos != nullptr) {
                *out_match_pos = start;
            }
            return true;
        }
    }
    return false;
}

bool PinyinMatcher::MatchInitials(
    std::wstring_view text,
    std::string_view query_initials,
    size_t* out_match_pos) noexcept {
    if (query_initials.empty()) {
        if (out_match_pos != nullptr) {
            *out_match_pos = 0;
        }
        return true;
    }

    if (query_initials.size() > text.size()) {
        return false;
    }

    const size_t max_start = text.size() - query_initials.size();
    for (size_t start = 0; start <= max_start; ++start) {
        bool all_matched = true;
        for (size_t j = 0; j < query_initials.size(); ++j) {
            const auto q_ch = static_cast<wchar_t>(static_cast<uint8_t>(query_initials[j]));
            if (!MatchSingleCharInitial(text[start + j], q_ch)) {
                all_matched = false;
                break;
            }
        }
        if (all_matched) {
            if (out_match_pos != nullptr) {
                *out_match_pos = start;
            }
            return true;
        }
    }
    return false;
}

bool PinyinMatcher::MatchInitialsPrefix(
    std::wstring_view text,
    std::wstring_view query_initials) noexcept {
    if (query_initials.empty()) {
        return true;
    }
    if (query_initials.size() > text.size()) {
        return false;
    }
    for (size_t j = 0; j < query_initials.size(); ++j) {
        if (!MatchSingleCharInitial(text[j], query_initials[j])) {
            return false;
        }
    }
    return true;
}

bool PinyinMatcher::MatchPinyin(
    std::wstring_view text,
    std::wstring_view query,
    size_t* out_match_pos,
    size_t* out_match_len) noexcept {
    if (query.empty()) {
        if (out_match_pos != nullptr) {
            *out_match_pos = 0;
        }
        if (out_match_len != nullptr) {
            *out_match_len = 0;
        }
        return true;
    }

    if (text.empty()) {
        return false;
    }

    if (query.size() > 63) {
        size_t pos = 0;
        if (MatchInitials(text, query, &pos)) {
            if (out_match_pos != nullptr) {
                *out_match_pos = pos;
            }
            if (out_match_len != nullptr) {
                *out_match_len = query.size();
            }
            return true;
        }
        return false;
    }

    const size_t q_len = query.size();
    wchar_t q_lower[63];
    for (size_t i = 0; i < q_len; ++i) {
        q_lower[i] = FoldAsciiLower(query[i]);
    }

    for (size_t start = 0; start < text.size(); ++start) {
        uint64_t active_mask = 1ULL;

        for (size_t idx = start; idx < text.size(); ++idx) {
            const wchar_t ch = text[idx];
            uint64_t next_mask = 0ULL;

            if (ch >= 0x4E00 && ch <= 0x9FA5) {
                const char* const syllable = GetHanziCamelPinyin(ch);
                wchar_t syl_lower[8];
                size_t syl_len = 0;
                if (syllable != nullptr) {
                    while (syllable[syl_len] != '\0' && syl_len < 8) {
                        const auto sc = static_cast<unsigned char>(syllable[syl_len]);
                        syl_lower[syl_len] = (sc >= 'A' && sc <= 'Z')
                            ? static_cast<wchar_t>(sc - 'A' + L'a')
                            : static_cast<wchar_t>(sc);
                        ++syl_len;
                    }
                }
                const uint32_t init_mask = GetHanziInitialMask(ch);

                uint64_t m = active_mask;
                while (m != 0ULL) {
                    const size_t q_pos = static_cast<size_t>(std::countr_zero(m));
                    m &= (m - 1ULL);

                    // 1. Full Pinyin syllable & partial prefix match
                    if (syl_len > 0) {
                        size_t k = 0;
                        const size_t max_k = (std::min)(syl_len, q_len - q_pos);
                        for (; k < max_k; ++k) {
                            if (syl_lower[k] != q_lower[q_pos + k]) {
                                break;
                            }
                            if (q_pos + k + 1 == q_len) {
                                if (out_match_pos != nullptr) {
                                    *out_match_pos = start;
                                }
                                if (out_match_len != nullptr) {
                                    *out_match_len = idx - start + 1;
                                }
                                return true;
                            }
                        }
                        if (syl_len >= 2 && k == syl_len && q_pos + syl_len < q_len) {
                            next_mask |= (1ULL << (q_pos + syl_len));
                        }
                    }

                    // 2. Polyphone initial bitmask match (or literal Hanzi match in mixed queries)
                    const wchar_t qc = q_lower[q_pos];
                    bool single_matched = (ch == qc);
                    if (!single_matched && qc >= L'a' && qc <= L'z') {
                        const uint32_t q_bit = 1u << static_cast<unsigned>(qc - L'a');
                        single_matched = ((init_mask & q_bit) != 0u);
                    }
                    if (single_matched) {
                        if (q_pos + 1 == q_len) {
                            if (out_match_pos != nullptr) {
                                *out_match_pos = start;
                            }
                            if (out_match_len != nullptr) {
                                *out_match_len = idx - start + 1;
                            }
                            return true;
                        }
                        next_mask |= (1ULL << (q_pos + 1));
                    }
                }
            } else {
                const wchar_t c_lower = FoldAsciiLower(ch);
                uint64_t m = active_mask;
                while (m != 0ULL) {
                    const size_t q_pos = static_cast<size_t>(std::countr_zero(m));
                    m &= (m - 1ULL);

                    if (c_lower == q_lower[q_pos]) {
                        if (q_pos + 1 == q_len) {
                            if (out_match_pos != nullptr) {
                                *out_match_pos = start;
                            }
                            if (out_match_len != nullptr) {
                                *out_match_len = idx - start + 1;
                            }
                            return true;
                        }
                        next_mask |= (1ULL << (q_pos + 1));
                    }
                }
            }

            if (next_mask == 0ULL) {
                break;
            }
            active_mask = next_mask;
        }
    }

    return false;
}

} // namespace liteshell::core
