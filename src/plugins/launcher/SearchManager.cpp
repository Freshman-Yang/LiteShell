#include "plugins/launcher/SearchManager.h"

#include "common/I18n.h"
#include "core/config/ConfigCenter.h"
#include "core/render/BrushAndFontCache.h"
#include "core/text/PinyinMatcher.h"
#include "os/pch.h"
#include "os/system/ProcessLauncher.h"
#include <winrt/base.h>
#include "plugins/launcher/providers/UwpProvider.h"
#include "plugins/launcher/providers/Win32Provider.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <KnownFolders.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <thread>
#include <unordered_set>

namespace liteshell::plugins::launcher {

namespace {

[[nodiscard]] inline wchar_t ToLowerCharFast(wchar_t c) noexcept {
    if (c < 0x80) {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
    }
    if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3000 && c <= 0x4DBF)) {
        return c;
    }
    return static_cast<wchar_t>(reinterpret_cast<uintptr_t>(
        ::CharLowerW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(c)))));
}

[[nodiscard]] inline std::wstring ToLowerString(std::wstring_view str) {
    if (str.empty()) {
        return {};
    }
    std::wstring lower;
    lower.resize(str.size());
    for (size_t i = 0; i < str.size(); ++i) {
        lower[i] = ToLowerCharFast(str[i]);
    }
    return lower;
}

[[nodiscard]] constexpr uint64_t HashStringFNV1a(
    std::wstring_view sv, uint64_t basis = 14695981039346656037ULL) noexcept {
    uint64_t hash = basis;
    for (wchar_t c : sv) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] inline uint64_t HashStringCaseInsensitiveFNV1a(
    std::wstring_view sv, uint64_t basis = 14695981039346656037ULL) noexcept {
    uint64_t hash = basis;
    for (wchar_t c : sv) {
        c = ToLowerCharFast(c);
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] inline bool EndsWithCaseInsensitive(
    std::wstring_view sv, std::wstring_view suffix) noexcept {
    if (sv.size() < suffix.size()) {
        return false;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               sv.data() + (sv.size() - suffix.size()),
               static_cast<int>(suffix.size()),
               suffix.data(),
               static_cast<int>(suffix.size()),
               TRUE) == 0;
}

[[nodiscard]] inline int FindSubstringCaseInsensitive(
    std::wstring_view text, std::wstring_view pattern) noexcept {
    if (pattern.empty()) {
        return 0;
    }
    if (text.size() < pattern.size()) {
        return -1;
    }
    return ::FindStringOrdinal(
        FIND_FROMSTART,
        text.data(),
        static_cast<int>(text.size()),
        pattern.data(),
        static_cast<int>(pattern.size()),
        TRUE);
}

// 计算字符串的 64 位 ASCII 字母数字位图掩码 (a-z -> bit 0..25, 0-9 -> bit 26..35)
[[nodiscard]] constexpr uint64_t ComputeAsciiMask(
    std::wstring_view sv, uint64_t seed = 0) noexcept {
    uint64_t mask = seed;
    for (wchar_t c : sv) {
        if (c >= L'a' && c <= L'z') {
            mask |= (1ULL << (c - L'a'));
        } else if (c >= L'A' && c <= L'Z') {
            mask |= (1ULL << (c - L'A'));
        } else if (c >= L'0' && c <= L'9') {
            mask |= (1ULL << (26 + (c - L'0')));
        }
    }
    return mask;
}

// 将源 Item 内容原地赋值给目标 Item，复用目标原有的 wstring 堆缓冲区，且不拷贝 UI 渲染无关的 Pinyin 与 ExtraKeywords
inline void CopyItemReuseCapacity(SearchItem& dst, const SearchItem& src) {
    dst.name.assign(src.name);
    dst.pinyin.clear();
    dst.action_path.assign(src.action_path);
    dst.target_exe_path.assign(src.target_exe_path);
    dst.extra_keywords.clear();
    dst.alt_name = src.alt_name;
    dst.action_args = src.action_args;
    dst.keywords = src.keywords;
    dst.icon_path = src.icon_path;
    dst.icon_id = src.icon_id;
    dst.type = src.type;
    dst.source_tag = src.source_tag;
    dst.score_bias = src.score_bias;
}

// 判断 text[index] 是否为“单词/音节首字母或驼峰锚点”
// 区分是“全新单词/音节的起点”（用于计算跳词惩罚），还是“全大写缩写词内部的字母”（如 OBS 中的 B）
inline bool IsSubsequenceAnchor(
    std::wstring_view text, size_t index, bool& outIsNewWord) noexcept {
    outIsNewWord = false;
    if (index >= text.size()) {
        return false;
    }

    const wchar_t curr = text[index];

    // 分隔符本身绝不作为匹配锚点
    if (curr == L' ' || curr == L'-' || curr == L'_' || curr == L'.' ||
        curr == L'/' || curr == L'\\' || curr == L'(' || curr == L')' ||
        curr == L'[' || curr == L']' || curr == L':') {
        return false;
    }

    if (index == 0) {
        outIsNewWord = true;
        return true;
    }

    const wchar_t prev = text[index - 1];

    // 1. 紧跟在分隔符之后的字符，必然是新单词首字母
    if (prev == L' ' || prev == L'-' || prev == L'_' || prev == L'.' ||
        prev == L'/' || prev == L'\\' || prev == L'(' || prev == L'[') {
        outIsNewWord = true;
        return true;
    }

    // 2. 驼峰边界：小写字母后紧跟大写字母（如 PowerShell 的 S，WeiXin 的 X）
    if (curr >= L'A' && curr <= L'Z' && prev >= L'a' && prev <= L'z') {
        outIsNewWord = true;
        return true;
    }

    // 3. 连续大写字母缩写（如 OBS Studio 或 LLVMCompiler）：
    if (curr >= L'A' && curr <= L'Z' && prev >= L'A' && prev <= L'Z') {
        if (index + 1 < text.size() && text[index + 1] >= L'a' && text[index + 1] <= L'z') {
            outIsNewWord = true;
        }
        return true;
    }

    // 4. 字母与数字交界，或 ASCII 与中文字符交界
    auto charClass = [](wchar_t ch) noexcept -> int {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')) {
            return 1; // 英文
        }
        if (ch >= L'0' && ch <= L'9') {
            return 2; // 数字
        }
        if (ch >= 0x80) {
            return 3; // 中文/Unicode
        }
        return 0; // 符号
    };

    const int prevClass = charClass(prev);
    const int currClass = charClass(curr);
    if (currClass != 0 && prevClass != currClass) {
        outIsNewWord = true;
        return true;
    }

    return false;
}

// 统计文本中锚点（新单词/驼峰音节）的总数，用于判断缩写是否完整覆盖了所有音节
inline int CountTotalNewWords(std::wstring_view text) noexcept {
    int count = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        bool isNewWord = false;
        if (IsSubsequenceAnchor(text, i, isNewWord) && isNewWord) {
            ++count;
        }
    }
    return count;
}

// 混合子序列状态机打分算法（零内存分配）
// 参数说明：
//   - allowInternalJumps: 是否允许同词内部辅音骨架跳字（英文主名称为 true，拼音与关键词为 false）
//   - allowSingleAnchorPrefix: 是否允许单锚点连续命中（拼音通道为 true，支持单声母 "w" 或单字全拼 "xun" -> "XunLei"）
int EvaluateWordSubsequence(
    std::wstring_view text,
    std::wstring_view lowerQuery,
    bool allowInternalJumps,
    bool allowSingleAnchorPrefix) noexcept {
    const size_t qLen = lowerQuery.size();
    const size_t tLen = text.size();
    if (qLen == 0 || qLen > tLen) {
        return 0;
    }
    if (qLen < 2 && !allowSingleAnchorPrefix) {
        return 0;
    }

    const int maxAllowedJumps = allowInternalJumps
        ? static_cast<int>((std::min)(static_cast<size_t>(3), qLen > 1 ? qLen - 1 : 0))
        : 0;
    const int totalNewWords = CountTotalNewWords(text);
    int remainingBudget = 160;

    auto dfs = [&](auto& self,
                   size_t qIdx,
                   size_t tIdx,
                   int lastMatchedIdx,
                   int anchorHits,
                   int consecutiveHits,
                   int internalJumps,
                   int internalGapChars,
                   int skippedNewWords,
                   int firstHitIdx) noexcept -> int {
        if (--remainingBudget < 0) {
            return 0;
        }

        if (qIdx == qLen) {
            // 检查最后一个匹配字符是否恰好完整闭合了一个单词/音节
            bool dummyNewWord = false;
            const size_t nextPos = static_cast<size_t>(lastMatchedIdx + 1);
            const bool isWordCompleted =
                (nextPos == tLen) ||
                (text[nextPos] == L' ' || text[nextPos] == L'-' || text[nextPos] == L'_' ||
                 text[nextPos] == L'.' || text[nextPos] == L')' || text[nextPos] == L']') ||
                IsSubsequenceAnchor(text, nextPos, dummyNewWord);

            // 【梯队 A】：零内部跳字（跨词/跨音节首字母缩写、驼峰缩写、音节前缀组合，如 vsc / vscode / wx / weixin / xun）
            if (internalJumps == 0) {
                if (anchorHits < 2) {
                    // 单锚点连续命中（仅在拼音通道开启 allowSingleAnchorPrefix 时放行，解决单声母 'w' 或单字全拼 'xun'）
                    if (!allowSingleAnchorPrefix || anchorHits < 1) {
                        return 0;
                    }

                    int score = 365;
                    score += consecutiveHits * 20;
                    if (isWordCompleted) {
                        score += 35;
                    }

                    if (firstHitIdx == 0) {
                        score += 45;
                    } else {
                        score -= firstHitIdx * 5 + skippedNewWords * 22;
                    }

                    score -= static_cast<int>(tLen - qLen);
                    return (std::max)(score, 150);
                }

                int score = 340;
                score += anchorHits * 45;      // 单词/音节首字母强奖励
                score += consecutiveHits * 18; // 单词/音节前缀连续命中奖励

                // 纯首字母缩写大奖（如 "vsc" 或 "wx" 每个字母都是首字母锚点！）
                if (anchorHits == static_cast<int>(qLen)) {
                    score += 55;
                    if (firstHitIdx == 0 && skippedNewWords == 0) {
                        score += 35; // 从第 1 个词/音节起连续命中首字母

                        // 若恰好一字不落地命中了所有单词/音节的首字母（如 "wx" -> "WeiXin" 2/2, "kzmb" -> "KongZhiMianBan" 4/4）
                        if (static_cast<int>(qLen) == totalNewWords) {
                            score = (std::max)(score, 860 - static_cast<int>(tLen - qLen));
                        }
                    }
                }
                // 前缀 + 尾词/尾音节完整闭合奖励（如 "vscode" 拼完 "Code"，或 "weixin" / "wxin" 拼完最后一个音节）
                else if (isWordCompleted && consecutiveHits >= 1) {
                    score += 30;
                    if (firstHitIdx == 0 && skippedNewWords == 0 && anchorHits == totalNewWords) {
                        score += 60;
                    }
                }

                if (firstHitIdx == 0) {
                    score += 35;
                } else {
                    score -= firstHitIdx * 4;
                }

                score -= skippedNewWords * 18;
                score -= static_cast<int>(tLen - qLen);
                return (std::max)(score, 160);
            }

            // 【梯队 B】：包含同词内部跳字（辅音骨架/遗漏元音，如 stll -> Stellarium, tlg / tlgm -> Telegram）
            if (!allowInternalJumps || anchorHits < 1) {
                return 0;
            }

            if (consecutiveHits == 0 && anchorHits == 1 &&
                internalGapChars > static_cast<int>(qLen * 2)) {
                return 0;
            }

            int score = 200;
            score += anchorHits * 30;
            score += consecutiveHits * 24;
            if (isWordCompleted) {
                score += 15;
            }

            score -= internalJumps * 28;
            score -= internalGapChars * 7;
            score -= skippedNewWords * 20;

            if (firstHitIdx == 0) {
                score += 25;
            } else {
                score -= firstHitIdx * 5;
            }

            score -= static_cast<int>(tLen - qLen);

            return (score >= 100) ? score : 0;
        }

        const wchar_t target = lowerQuery[qIdx];
        int best = 0;
        int localSkippedWords = 0;
        bool crossedWordBoundary = false;
        bool foundValidInternalJumpAtThisLevel = false;

        for (size_t i = tIdx; i < tLen; ++i) {
            if (tLen - i < qLen - qIdx) {
                break;
            }

            bool isNewWord = false;
            const bool isAnchor = IsSubsequenceAnchor(text, i, isNewWord);
            const bool isConsecutive =
                (lastMatchedIdx >= 0 && static_cast<int>(i) == lastMatchedIdx + 1);

            if (isNewWord && firstHitIdx != -1) {
                crossedWordBoundary = true;
            }

            if (ToLowerCharFast(text[i]) == target) {
                // 路径 1：命中单词/音节首字母锚点，或紧邻上一个字符连续延伸（正规路径）
                if (isAnchor || isConsecutive) {
                    const int nextFirstHit =
                        (firstHitIdx == -1) ? static_cast<int>(i) : firstHitIdx;
                    const int subScore = self(
                        self,
                        qIdx + 1,
                        i + 1,
                        static_cast<int>(i),
                        anchorHits + (isAnchor ? 1 : 0),
                        consecutiveHits + (!isAnchor && isConsecutive ? 1 : 0),
                        internalJumps,
                        internalGapChars,
                        skippedNewWords + localSkippedWords,
                        nextFirstHit);
                    if (subScore > best) {
                        best = subScore;
                    }
                }
                // 路径 2：同词内部辅音骨架跳字（仅限英文主名称开启 allowInternalJumps 时生效）
                else if (
                    allowInternalJumps && !foundValidInternalJumpAtThisLevel &&
                    firstHitIdx != -1 && qLen >= 3 && !crossedWordBoundary &&
                    internalJumps < maxAllowedJumps) {
                    const int gap = static_cast<int>(i) - lastMatchedIdx - 1;
                    if (gap >= 1 && gap <= 4) {
                        const int subScore = self(
                            self,
                            qIdx + 1,
                            i + 1,
                            static_cast<int>(i),
                            anchorHits,
                            consecutiveHits,
                            internalJumps + 1,
                            internalGapChars + gap,
                            skippedNewWords + localSkippedWords,
                            firstHitIdx);
                        if (subScore > 0) {
                            foundValidInternalJumpAtThisLevel = true;
                            if (subScore > best) {
                                best = subScore;
                            }
                        }
                    }
                }
            }

            if (isNewWord && firstHitIdx != -1) {
                ++localSkippedWords;
            }
        }

        return best;
    };

    return dfs(dfs, 0, 0, -1, 0, 0, 0, 0, 0, -1);
}

// 评估以空格分隔的关键词列表（支持保留驼峰大小写的 Keywords 与 ExtraKeywords）
int EvaluateKeywordList(
    std::wstring_view kwList,
    std::wstring_view rawQuery,
    std::wstring_view lowerQuery,
    int nameLen) noexcept {
    if (kwList.empty()) {
        return 0;
    }

    int bestKwScore = 0;
    const int qLen = static_cast<int>(lowerQuery.size());

    size_t pos = 0;
    while (pos < kwList.size()) {
        while (pos < kwList.size() && kwList[pos] == L' ') {
            ++pos;
        }
        if (pos >= kwList.size()) {
            break;
        }

        size_t end = kwList.find(L' ', pos);
        if (end == std::wstring_view::npos) {
            end = kwList.size();
        }

        const std::wstring_view token = kwList.substr(pos, end - pos);
        const int tokenLen = static_cast<int>(token.size());

        // 1. 连续子串/前缀匹配（大小写不敏感）
        const int tokenMatch = FindSubstringCaseInsensitive(token, rawQuery);
        if (tokenMatch == 0) {
            if (tokenLen == qLen) {
                const int kwExact = (std::max)(500, 850 - nameLen);
                bestKwScore = (std::max)(bestKwScore, kwExact);
            } else {
                const int kwPrefix =
                    (std::max)(250, 480 - (tokenLen - qLen) * 3 - nameLen);
                bestKwScore = (std::max)(bestKwScore, kwPrefix);
            }
        } else if (tokenMatch > 0) {
            bool isNewWord = false;
            const bool isBoundary =
                IsSubsequenceAnchor(token, static_cast<size_t>(tokenMatch), isNewWord);
            if (isBoundary || qLen >= 3) {
                const int bonus = isBoundary ? 80 : 0;
                const int kwSub = (std::max)(
                    15, 200 + bonus - tokenMatch * 4 - (tokenLen - qLen) - nameLen);
                bestKwScore = (std::max)(bestKwScore, kwSub);
            }
        }

        // 2. 驼峰首字母与音节前缀子序列匹配（如 WeChat -> wc, WindowsTerminal -> wt, XiTongBanBen -> xtbb）
        //    关闭内部跳字 (allowInternalJumps = false)，防止拼音型 Keyword 产生音节内跳字误报
        if (bestKwScore < 750 && qLen >= 2 && tokenLen > qLen) {
            const int subseq = EvaluateWordSubsequence(token, lowerQuery, false, false);
            if (subseq > 0) {
                const int adjusted = (std::max)(80, subseq - 35 - nameLen);
                bestKwScore = (std::max)(bestKwScore, adjusted);
            }
        }

        pos = end + 1;
    }

    return bestKwScore;
}

// 核心主名称匹配（连续子串/前缀匹配 + 跨词首字母与同词辅音骨架子序列匹配）
int EvaluatePrimaryNameMatch(
    std::wstring_view primaryName,
    std::wstring_view rawQuery,
    std::wstring_view lowerQuery) noexcept {
    if (primaryName.empty()) {
        return 0;
    }

    int bestScore = 0;
    const int qLen = static_cast<int>(lowerQuery.size());
    const int nameLen = static_cast<int>(primaryName.size());

    // 1. 匹配核心主名称连续子串 (大小写不敏感)
    const int namePos = FindSubstringCaseInsensitive(primaryName, rawQuery);
    if (namePos == 0) {
        if (nameLen == qLen) {
            return 1000;
        } else {
            const int prefixScore = (std::max)(400, 650 - (nameLen - qLen) * 2);
            bestScore = (std::max)(bestScore, prefixScore);
        }
    } else if (namePos > 0) {
        bool isNewWord = false;
        const int boundaryBonus =
            IsSubsequenceAnchor(primaryName, static_cast<size_t>(namePos), isNewWord)
            ? 90
            : 0;
        const int subStrScore =
            (std::max)(20, 300 + boundaryBonus - namePos * 3 - (nameLen - qLen));
        bestScore = (std::max)(bestScore, subStrScore);
    }

    // 2. 匹配核心主名称的子序列（高分跨词首字母 vsc/vscode + 低分同词辅音跳字 stll/tlgm）
    if (bestScore < 600 && qLen >= 2) {
        const int subseqScore = EvaluateWordSubsequence(primaryName, lowerQuery, true, false);
        bestScore = (std::max)(bestScore, subseqScore);
    }

    return bestScore;
}

// 主打分函数：直接基于紧凑的 HotSearchEntry 进行零内存分配评估
int EvaluateItemMatch(
    const SearchManager::HotSearchEntry& item,
    std::wstring_view rawQuery,
    std::wstring_view lowerQuery) noexcept {
    const int qLen = static_cast<int>(lowerQuery.size());
    constexpr int kExactFullScore = 1000;

    // 1. 匹配当前展示主名称 Name（连续子串/前缀 + 跨词首字母/同词辅音跳字子序列）
    int bestScore = EvaluatePrimaryNameMatch(item.Name, rawQuery, lowerQuery);

    // 2. 双语核心名称同权匹配：若条目拥有另一语言核心主名称 AltName，以完全相同的 Primary Name 级别参与匹配
    if (bestScore < kExactFullScore && !item.AltName.empty()) {
        const int altScore = EvaluatePrimaryNameMatch(item.AltName, rawQuery, lowerQuery);
        bestScore = (std::max)(bestScore, altScore);
    }

    if (bestScore < kExactFullScore) {
        // 3. 大一统匹配驼峰全拼 Pinyin（仅含汉字的条目 Pinyin 非空，如 "WeiXin"、"KongZhiMianBan"）
        //    - 严禁音节内部跳字 (allowInternalJumps = false)
        //    - 允许单音节前缀/单声母匹配 (allowSingleAnchorPrefix = true)
        if (!item.Pinyin.empty()) {
            const int pyLen = static_cast<int>(item.Pinyin.size());

            // 3.1 快速检测全拼完全相等（如输入 "weixin" 匹配 "WeiXin"）
            if (pyLen == qLen && FindSubstringCaseInsensitive(item.Pinyin, rawQuery) == 0) {
                bestScore = (std::max)(bestScore, 920);
            } else {
                const int pyScore = EvaluateWordSubsequence(item.Pinyin, lowerQuery, false, true);
                bestScore = (std::max)(bestScore, pyScore);
            }
        }

        // 4. 匹配静态关键词 Keywords 与动态提取关键词 ExtraKeywords
        const int nameLen = item.AltName.empty()
            ? static_cast<int>(item.Name.size())
            : static_cast<int>((std::min)(item.Name.size(), item.AltName.size()));
        if (!item.Keywords.empty()) {
            const int kwScore = EvaluateKeywordList(item.Keywords, rawQuery, lowerQuery, nameLen);
            bestScore = (std::max)(bestScore, kwScore);
        }
        if (!item.ExtraKeywords.empty()) {
            const int extraKwScore =
                EvaluateKeywordList(item.ExtraKeywords, rawQuery, lowerQuery, nameLen);
            bestScore = (std::max)(bestScore, extraKwScore);
        }
    }

    // 条目静态权重微调（内置指令按常用度与安全度分层，非零命中下限保底为 1）
    if (bestScore > 0 && item.ScoreBias != 0) {
        bestScore = (std::max)(1, bestScore + static_cast<int>(item.ScoreBias));
    }

    return bestScore;
}

void AppendBuiltinCommands(std::vector<SearchItem>& out_items) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // 内置 LiteShell 指令主名称均已包含 "LiteShell"，不将其重复写入 keywords，
    // 以免触发 850 分档关键词精确命中而压过主名前缀匹配的 "LiteShell 设置"；
    // 同族指令间通过 score_bias 严格按 刷新 > 重启 > 退出 > 卸载 分层排序。
    SearchItem refresh_cmd;
    refresh_cmd.name = std::wstring(TrZhEn(L"刷新 LiteShell 搜索索引", L"Refresh LiteShell Search Index"));
    refresh_cmd.alt_name = is_en ? L"刷新 LiteShell 搜索索引" : L"Refresh LiteShell Search Index";
    refresh_cmd.pinyin = L"ShuaXinLiteShellSouSuoSuoYin";
    refresh_cmd.keywords = L"refresh reload search index reindex rebuild sousuo suoyin chongjian";
    refresh_cmd.type = AppItemType::Command;
    refresh_cmd.score_bias = 35;
    refresh_cmd.action_path = L"internal://refresh";
    refresh_cmd.icon_id = static_cast<uint32_t>(core::FluentIconGlyph::Refresh);
    out_items.push_back(std::move(refresh_cmd));

    SearchItem restart_cmd;
    restart_cmd.name = std::wstring(TrZhEn(L"重启 LiteShell", L"Restart LiteShell"));
    restart_cmd.alt_name = is_en ? L"重启 LiteShell" : L"Restart LiteShell";
    restart_cmd.pinyin = L"ChongQiLiteShell";
    restart_cmd.keywords = L"restart reload host desktop chongqi";
    restart_cmd.type = AppItemType::Command;
    restart_cmd.score_bias = 10;
    restart_cmd.action_path = L"internal://restart";
    restart_cmd.icon_id = static_cast<uint32_t>(core::FluentIconGlyph::Restart);
    out_items.push_back(std::move(restart_cmd));

    SearchItem exit_cmd;
    exit_cmd.name = std::wstring(TrZhEn(L"退出 LiteShell", L"Exit LiteShell"));
    exit_cmd.alt_name = is_en ? L"退出 LiteShell" : L"Exit LiteShell";
    exit_cmd.pinyin = L"TuiChuLiteShell";
    exit_cmd.keywords = L"exit quit fallback restore explorer switch desktop tuichu qiehui huifu";
    exit_cmd.type = AppItemType::Command;
    exit_cmd.score_bias = -10;
    exit_cmd.action_path = L"internal://exit";
    exit_cmd.icon_id = static_cast<uint32_t>(core::FluentIconGlyph::SignOut);
    out_items.push_back(std::move(exit_cmd));

    SearchItem uninstall_cmd;
    uninstall_cmd.name = std::wstring(TrZhEn(L"卸载 LiteShell", L"Uninstall LiteShell"));
    uninstall_cmd.alt_name = is_en ? L"卸载 LiteShell" : L"Uninstall LiteShell";
    uninstall_cmd.pinyin = L"XieZaiLiteShell";
    uninstall_cmd.keywords = L"uninstall remove xiezai";
    uninstall_cmd.type = AppItemType::Command;
    uninstall_cmd.score_bias = -35;
    uninstall_cmd.action_path = L"internal://uninstall";
    uninstall_cmd.icon_id = static_cast<uint32_t>(core::FluentIconGlyph::Delete);
    out_items.push_back(std::move(uninstall_cmd));

    SearchItem calc_cmd;
    calc_cmd.name = std::wstring(TrZhEn(L"计算器", L"Calculator"));
    calc_cmd.alt_name = is_en ? L"计算器" : L"Calculator";
    calc_cmd.pinyin = L"JiSuanQi";
    calc_cmd.keywords = L"calc calculator math JiSuanJi 計算機 计算器";
    calc_cmd.type = AppItemType::Command;
    calc_cmd.score_bias = 30;
    calc_cmd.action_path = L"internal://calculator";
    calc_cmd.icon_id = static_cast<uint32_t>(core::FluentIconGlyph::Calculator);
    out_items.push_back(std::move(calc_cmd));
}

[[nodiscard]] std::wstring ResolveBareSystemBinaryForDedup(std::wstring_view target) {
    if (target.empty() ||
        target.find(L':') != std::wstring_view::npos ||
        target.find(L'\\') != std::wstring_view::npos ||
        target.find(L'/') != std::wstring_view::npos) {
        return {};
    }

    static const std::wstring s_sys_dir = []() {
        wchar_t buf[MAX_PATH]{};
        const UINT len = ::GetSystemDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring{};
    }();
    static const std::wstring s_win_dir = []() {
        wchar_t buf[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring{};
    }();

    auto try_dir = [&](const std::wstring& base_dir) -> std::wstring {
        if (base_dir.empty()) {
            return {};
        }
        std::wstring cand = base_dir;
        if (cand.back() != L'\\' && cand.back() != L'/') {
            cand.push_back(L'\\');
        }
        cand.append(target);
        if (target.find(L'.') == std::wstring_view::npos) {
            cand.append(L".exe");
        }
        const DWORD attr = ::GetFileAttributesW(cand.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return cand;
        }
        return {};
    };

    if (std::wstring hit = try_dir(s_sys_dir); !hit.empty()) {
        return hit;
    }
    return try_dir(s_win_dir);
}

[[nodiscard]] bool IsUnderWindowsDirectory(std::wstring_view full_path) noexcept {
    static const std::wstring s_win_prefix = []() {
        wchar_t buf[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(buf, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return std::wstring{};
        }
        std::wstring res(buf, len);
        if (res.back() != L'\\') {
            res.push_back(L'\\');
        }
        return res;
    }();
    if (s_win_prefix.empty() || full_path.size() <= s_win_prefix.size()) {
        return false;
    }
    return FindSubstringCaseInsensitive(
               full_path.substr(0, s_win_prefix.size()), s_win_prefix) == 0;
}

[[nodiscard]] std::wstring_view ExtractEmbeddedArgsView(const SearchItem& item) noexcept {
    if (item.action_args != nullptr) {
        return std::wstring_view(item.action_args);
    }
    if (!item.target_exe_path.empty() &&
        !EndsWithCaseInsensitive(item.action_path, L".lnk") &&
        item.action_path.size() > item.target_exe_path.size() + 1 &&
        item.action_path[item.target_exe_path.size()] == L' ' &&
        FindSubstringCaseInsensitive(
            std::wstring_view(item.action_path).substr(0, item.target_exe_path.size()),
            item.target_exe_path) == 0) {
        return std::wstring_view(item.action_path).substr(item.target_exe_path.size() + 1);
    }
    return {};
}

void AppendPinnedItems(
    const core::PinnedConfig& pinned_cfg,
    const std::vector<SearchItem>& allowed_uwp_apps,
    std::vector<SearchItem>& out_items) {
    auto process_list = [&](const std::vector<core::PinnedAppItem>& list) {
        for (const auto& p : list) {
            if (p.name.empty() || p.target.empty()) {
                continue;
            }
            const std::wstring expanded_target = os::ProcessLauncher::ExpandEnvStrings(p.target);
            if (expanded_target.empty()) {
                continue;
            }
            if (FindSubstringCaseInsensitive(expanded_target, L"ms-settings") == 0 ||
                FindSubstringCaseInsensitive(
                    expanded_target, L"windows.immersivecontrolpanel") >= 0 ||
                FindSubstringCaseInsensitive(expanded_target, L"ControlPanelFolder") >= 0 ||
                FindSubstringCaseInsensitive(
                    expanded_target, L"{26EE0668-A00A-44D7-9371-BEB064C98683}") >= 0 ||
                FindSubstringCaseInsensitive(
                    expanded_target, L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}") >= 0 ||
                FindSubstringCaseInsensitive(
                    expanded_target, L"{21EC2020-3AEA-1069-A2DD-08002B30309D}") >= 0) {
                continue;
            }

            if (p.type == "uwp_app") {
                bool is_valid_desktop_bridge = false;
                for (const auto& uwp : allowed_uwp_apps) {
                    if (uwp.action_path.size() == expanded_target.size() &&
                        FindSubstringCaseInsensitive(uwp.action_path, expanded_target) == 0) {
                        is_valid_desktop_bridge = true;
                        break;
                    }
                }
                if (!is_valid_desktop_bridge) {
                    continue;
                }
                SearchItem item;
                item.name = p.name;
                item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
                item.type = AppItemType::UWP;
                item.source_tag = 1;
                item.action_path = expanded_target;
                out_items.push_back(std::move(item));
            } else if (p.type == "folder") {
                if (FindSubstringCaseInsensitive(expanded_target, L"shell:") == 0 ||
                    expanded_target.starts_with(L"::{")) {
                    continue;
                }
                const DWORD attr = ::GetFileAttributesW(expanded_target.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    continue;
                }
                SearchItem item;
                item.name = p.name;
                item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
                item.type = AppItemType::Win32;
                item.source_tag = 1;
                item.action_path = expanded_target;
                item.target_exe_path = expanded_target;
                out_items.push_back(std::move(item));
            } else if (p.type == "win32_app") {
                if (!os::ProcessLauncher::TargetExists(
                        expanded_target, os::LaunchTargetKind::Win32App)) {
                    continue;
                }
                const std::wstring expanded_args = os::ProcessLauncher::ExpandEnvStrings(p.args);

                SearchItem item;
                item.name = p.name;
                item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
                item.type = AppItemType::Win32;
                item.source_tag = 1;
                item.target_exe_path = expanded_target;
                if (expanded_args.empty()) {
                    item.action_path = expanded_target;
                } else {
                    item.action_path.reserve(expanded_target.size() + 1 + expanded_args.size());
                    item.action_path.append(expanded_target).append(L" ").append(expanded_args);
                }

                const size_t slash = expanded_target.find_last_of(L"\\/");
                std::wstring_view filename = (slash == std::wstring::npos)
                    ? std::wstring_view(expanded_target)
                    : std::wstring_view(expanded_target).substr(slash + 1);
                if (const size_t dot = filename.find_last_of(L'.');
                    dot != std::wstring_view::npos && dot > 0) {
                    filename = filename.substr(0, dot);
                }
                if (!filename.empty() &&
                    !(filename.size() == item.name.size() &&
                      FindSubstringCaseInsensitive(filename, item.name) == 0)) {
                    item.extra_keywords.assign(filename);
                }

                out_items.push_back(std::move(item));
            }
        }
    };

    process_list(pinned_cfg.start_menu_items);
    process_list(pinned_cfg.taskbar_items);
}

} // namespace

void SearchManager::BuildCacheTables(
    std::vector<SearchItem>&& temp_items,
    std::vector<SearchItem>& out_cold,
    std::vector<SearchManager::HotSearchEntry>& out_hot) {
    out_cold.clear();
    out_cold.reserve(temp_items.size());

    constexpr uint64_t kSelfNameHash = HashStringFNV1a(L"LiteLauncher");
    std::unordered_set<uint64_t> seen_item_hashes;
    seen_item_hashes.reserve(temp_items.size());
    std::unordered_set<uint64_t> seen_settings_sys_bin_hashes;
    seen_settings_sys_bin_hashes.reserve(128);

    for (auto& item : temp_items) {
        const uint64_t name_hash = HashStringCaseInsensitiveFNV1a(item.name);
        if (item.type != AppItemType::Command && name_hash == kSelfNameHash) {
            continue;
        }

        const std::wstring_view raw_target = !item.target_exe_path.empty()
            ? std::wstring_view(item.target_exe_path)
            : std::wstring_view(item.action_path);
        const std::wstring resolved_sys = ResolveBareSystemBinaryForDedup(raw_target);
        const std::wstring_view canonical_target = !resolved_sys.empty()
            ? std::wstring_view(resolved_sys)
            : raw_target;
        const std::wstring_view effective_args = ExtractEmbeddedArgsView(item);

        // Suppress duplicate Start Menu system-tool .lnk entries (e.g. "Services.lnk",
        // "Task Manager.lnk", "Magnify.lnk") in Launcher search when SettingsProvider
        // already registered the exact same no-arg Windows binary, while keeping them
        // intact in ColdCache for Start Menu All Apps export.
        if (effective_args.empty() && IsUnderWindowsDirectory(canonical_target)) {
            const uint64_t sys_bin_hash = HashStringCaseInsensitiveFNV1a(canonical_target);
            if (item.type == AppItemType::Settings) {
                seen_settings_sys_bin_hashes.insert(sys_bin_hash);
            } else if (item.type == AppItemType::Win32 &&
                       item.source_tag == 0 &&
                       EndsWithCaseInsensitive(item.action_path, L".lnk") &&
                       seen_settings_sys_bin_hashes.contains(sys_bin_hash)) {
                item.source_tag = 2;
            }
        }

        uint64_t item_hash = HashStringCaseInsensitiveFNV1a(
            canonical_target, HashStringFNV1a(L"|", name_hash));
        item_hash = HashStringCaseInsensitiveFNV1a(
            effective_args, HashStringFNV1a(L"|", item_hash));
        if (item.source_tag == 2) {
            item_hash = HashStringFNV1a(L"|sm_only", item_hash);
        }

        if (!seen_item_hashes.insert(item_hash).second) {
            continue;
        }

        item.name.shrink_to_fit();
        item.pinyin.shrink_to_fit();
        item.action_path.shrink_to_fit();
        item.target_exe_path.shrink_to_fit();
        item.extra_keywords.shrink_to_fit();

        out_cold.push_back(std::move(item));
    }
    out_cold.shrink_to_fit();

    out_hot.resize(out_cold.size());
    for (size_t i = 0; i < out_cold.size(); ++i) {
        const auto& src = out_cold[i];
        auto& hot = out_hot[i];

        hot.Name = src.name;
        hot.AltName = src.alt_name ? std::wstring_view(src.alt_name) : std::wstring_view{};
        hot.Pinyin = src.pinyin;
        hot.Keywords = src.keywords ? std::wstring_view(src.keywords) : std::wstring_view{};
        hot.ExtraKeywords = src.extra_keywords;
        hot.Type = src.type;
        hot.Searchable = (src.source_tag != 2);
        hot.ScoreBias = src.score_bias;

        uint64_t mask = ComputeAsciiMask(hot.Name);
        mask = ComputeAsciiMask(hot.AltName, mask);
        mask = ComputeAsciiMask(hot.Pinyin, mask);
        mask = ComputeAsciiMask(hot.Keywords, mask);
        mask = ComputeAsciiMask(hot.ExtraKeywords, mask);
        hot.AsciiMask = mask;
    }
    out_hot.shrink_to_fit();
}

SearchManager::SearchManager()
    : state_(std::make_shared<SharedAsyncState>()) {}

SearchManager::~SearchManager() {
    Shutdown();
}

void SearchManager::Initialize(
    core::ThreadPool* /*thread_pool*/,
    const std::vector<std::wstring>& custom_paths,
    std::function<void()> on_index_ready,
    core::ConfigCenter* config_center) {
    if (!state_) {
        state_ = std::make_shared<SharedAsyncState>();
    }
    state_->alive.store(true, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->custom_paths = custom_paths;
        if (config_center != nullptr) {
            state_->scan_roots =
                core::ResolveEffectiveLauncherScanRoots(config_center->GetConfig().launcher_plugin);
        } else {
            core::LauncherPluginConfig fallback_cfg{};
            fallback_cfg.custom_paths = custom_paths;
            state_->scan_roots = core::ResolveEffectiveLauncherScanRoots(fallback_cfg);
        }
        state_->custom_paths_dirty = false;
        state_->on_index_ready = std::move(on_index_ready);
        state_->config_center = config_center;
    }

    // Pre-populate BuiltinCommands + Settings into ColdCache & HotCache before starting
    // the background scan thread so Search() is 100% zero-allocation on the UI thread.
    {
        std::shared_lock<std::shared_mutex> read_lock(state_->s_cacheMutex);
        if (state_->ColdCache.empty()) {
            read_lock.unlock();

            std::vector<SearchItem> initial_items;
            initial_items.reserve(256);
            AppendBuiltinCommands(initial_items);
            SettingsProvider::AppendSettings(initial_items);

            std::vector<SearchItem> init_cold;
            std::vector<HotSearchEntry> init_hot;
            BuildCacheTables(std::move(initial_items), init_cold, init_hot);

            std::unique_lock<std::shared_mutex> write_lock(state_->s_cacheMutex);
            if (state_->ColdCache.empty()) {
                state_->ColdCache.swap(init_cold);
                state_->HotCache.swap(init_hot);
            }
        }
    }

    RebuildIndexAsync();
    StartHotWatcher();
}

void SearchManager::SetCustomPaths(std::vector<std::wstring> custom_paths) {
    core::LauncherPluginConfig cfg{};
    cfg.custom_paths = custom_paths;
    if (state_) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->custom_paths = std::move(custom_paths);
    }
    SetScanRoots(core::ResolveEffectiveLauncherScanRoots(cfg));
}

void SearchManager::SetLauncherScanConfig(
    std::vector<core::LauncherCustomRoot> custom_roots,
    std::vector<std::string> disabled_default_sources) {
    core::LauncherPluginConfig cfg{};
    cfg.custom_roots = std::move(custom_roots);
    cfg.disabled_default_sources = std::move(disabled_default_sources);
    SetScanRoots(core::ResolveEffectiveLauncherScanRoots(cfg));
}

void SearchManager::SetScanRoots(std::vector<core::LauncherCustomRoot> scan_roots) {
    if (!state_) {
        return;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->scan_roots != scan_roots) {
            state_->scan_roots = std::move(scan_roots);
            state_->custom_paths_dirty = true;
            changed = true;
        }
    }
    if (changed) {
        RebuildDomainsAsync(kIndexDomainWin32);
    }
}

std::vector<std::wstring> SearchManager::GetCustomPaths() const {
    if (!state_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->custom_paths;
}

void SearchManager::SetCatalogForTesting(std::vector<SearchItem> items) {
    if (!state_) {
        state_ = std::make_shared<SharedAsyncState>();
    }
    state_->alive.store(true, std::memory_order_release);

    std::vector<SearchItem> test_cold;
    std::vector<HotSearchEntry> test_hot;
    BuildCacheTables(std::move(items), test_cold, test_hot);

    {
        std::unique_lock<std::shared_mutex> write_lock(state_->s_cacheMutex);
        state_->ColdCache.swap(test_cold);
        state_->HotCache.swap(test_hot);
    }
    state_->has_indexed_once.store(true, std::memory_order_release);
}

void SearchManager::Shutdown() noexcept {
    if (state_) {
        state_->alive.store(false, std::memory_order_release);
    }
    StopHotWatcher();
    if (state_) {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->on_index_ready = nullptr;
            state_->config_center = nullptr;
        }
        {
            std::unique_lock<std::shared_mutex> write_lock(state_->s_cacheMutex);
            state_->HotCache.clear();
            state_->HotCache.shrink_to_fit();
            state_->ColdCache.clear();
            state_->ColdCache.shrink_to_fit();
        }
    }
}

bool SearchManager::HasIndexedAtLeastOnce() const noexcept {
    return state_ && state_->has_indexed_once.load(std::memory_order_acquire);
}

bool SearchManager::IsIndexing() const noexcept {
    return state_ && state_->is_indexing.load(std::memory_order_acquire);
}

namespace {

[[nodiscard]] std::wstring NormalizeDirKey(std::wstring_view path) {
    std::wstring norm(path);
    for (wchar_t& ch : norm) {
        if (ch == L'/') {
            ch = L'\\';
        } else if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch + 32);
        }
    }
    while (norm.size() > 3 && norm.back() == L'\\') {
        norm.pop_back();
    }
    return norm;
}

[[nodiscard]] bool IsRelevantDirNotifyBuffer(
    const uint8_t* buffer,
    DWORD bytes_transferred,
    bool watch_subtree) noexcept {
    if (bytes_transferred == 0) {
        // Buffer overflow: treat conservatively as relevant.
        return true;
    }

    size_t offset = 0;
    while (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes_transferred) {
        const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer + offset);
        const size_t name_chars = info->FileNameLength / sizeof(wchar_t);
        if (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) + info->FileNameLength >
            bytes_transferred) {
            break;
        }

        const std::wstring_view fname(info->FileName, name_chars);
        if (!fname.empty()) {
            const size_t slash = fname.find_last_of(L"\\/");
            const std::wstring_view leaf =
                (slash == std::wstring_view::npos) ? fname : fname.substr(slash + 1);

            if (!EndsWithCaseInsensitive(leaf, L".tmp") &&
                !EndsWithCaseInsensitive(leaf, L".crdownload") &&
                !EndsWithCaseInsensitive(leaf, L".part") &&
                !(leaf.size() == 11 && FindSubstringCaseInsensitive(leaf, L"desktop.ini") == 0)) {
                if (EndsWithCaseInsensitive(leaf, L".lnk") ||
                    EndsWithCaseInsensitive(leaf, L".exe")) {
                    return true;
                }

                // For Start Menu Programs subtrees, directory add/remove/rename (no extension
                // in leaf) may add or remove an entire app folder.
                if (watch_subtree &&
                    (info->Action == FILE_ACTION_ADDED ||
                     info->Action == FILE_ACTION_REMOVED ||
                     info->Action == FILE_ACTION_RENAMED_OLD_NAME ||
                     info->Action == FILE_ACTION_RENAMED_NEW_NAME) &&
                    leaf.find(L'.') == std::wstring_view::npos) {
                    return true;
                }
            }
        }

        if (info->NextEntryOffset == 0) {
            break;
        }
        offset += info->NextEntryOffset;
    }
    return false;
}

} // namespace

void SearchManager::TriggerDomains(
    const std::shared_ptr<SharedAsyncState>& st,
    uint32_t domain_mask) {
    if (!st || !st->alive.load(std::memory_order_acquire) || domain_mask == kIndexDomainNone) {
        return;
    }

    uint32_t launch_mask = domain_mask;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (!st->has_indexed_once.load(std::memory_order_acquire)) {
            launch_mask = kIndexDomainAll;
        }
        if (st->is_indexing.load(std::memory_order_acquire)) {
            st->rescan_requested = true;
            st->pending_domain_mask |= launch_mask;
            st->custom_paths_dirty = false;
            return;
        }
        st->custom_paths_dirty = false;
        st->rescan_requested = false;
        st->pending_domain_mask = 0;
        st->is_indexing.store(true, std::memory_order_release);
    }

    LaunchNextScanPass(st, launch_mask);
}

void SearchManager::LaunchNextScanPass(
    const std::shared_ptr<SharedAsyncState>& st,
    uint32_t domain_mask) {
    if (!st || !st->alive.load(std::memory_order_acquire)) {
        if (st) {
            st->is_indexing.store(false, std::memory_order_release);
        }
        return;
    }

    try {
        std::thread([st, domain_mask]() {
            if (!st->alive.load(std::memory_order_acquire)) {
                st->is_indexing.store(false, std::memory_order_release);
                return;
            }

            std::vector<core::LauncherCustomRoot> scan_roots_copy;
            core::ConfigCenter* cfg_center = nullptr;
            {
                std::lock_guard<std::mutex> lock(st->mutex);
                scan_roots_copy = st->scan_roots;
                cfg_center = st->config_center;
            }

            const bool scan_uwp = (domain_mask & kIndexDomainUwp) != 0;
            const bool scan_win32 = (domain_mask & kIndexDomainWin32) != 0;

            std::vector<SearchItem> temp_cold;
            temp_cold.reserve(512);

            AppendBuiltinCommands(temp_cold);
            SettingsProvider::AppendSettings(temp_cold);

            // Stage A: UWP / MSIX Desktop Bridge apps (rescan only when UWP domain is dirty;
            // otherwise reuse scanned UWP entries from ColdCache with zero WinRT overhead).
            std::vector<SearchItem> uwp_apps;
            if (scan_uwp) {
                try {
                    std::thread mta_thread([&uwp_apps, &st]() {
                        winrt::init_apartment(winrt::apartment_type::multi_threaded);
                        uwp_apps = UwpProvider::ScanUwpApps(&st->alive);
                        winrt::clear_factory_cache();
                        ::CoFreeUnusedLibrariesEx(0, 0);
                        winrt::uninit_apartment();
                    });
                    if (mta_thread.joinable()) {
                        mta_thread.join();
                    }
                } catch (...) {
                }
            } else {
                std::shared_lock<std::shared_mutex> read_lock(st->s_cacheMutex);
                for (const auto& existing : st->ColdCache) {
                    if (existing.type == AppItemType::UWP && existing.source_tag == 0) {
                        uwp_apps.push_back(existing);
                    }
                }
            }

            if (!st->alive.load(std::memory_order_acquire)) {
                st->is_indexing.store(false, std::memory_order_release);
                return;
            }

            // Stage B: Win32 Start Menu / Desktop / Custom roots (rescan only when Win32 domain
            // is dirty; otherwise reuse scanned Win32 entries from ColdCache).
            std::vector<SearchItem> win32_apps;
            if (scan_win32) {
                const HRESULT hr_sta = ::CoInitializeEx(
                    nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                {
                    win32_apps = Win32Provider::ScanUnifiedRoots(scan_roots_copy, &st->alive);

                    MSG msg{};
                    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        ::TranslateMessage(&msg);
                        ::DispatchMessageW(&msg);
                    }
                }
                if (SUCCEEDED(hr_sta)) {
                    ::CoUninitialize();
                }
                ::CoFreeUnusedLibrariesEx(0, 0);
            } else {
                std::shared_lock<std::shared_mutex> read_lock(st->s_cacheMutex);
                for (const auto& existing : st->ColdCache) {
                    if (existing.type == AppItemType::Win32 &&
                        (existing.source_tag == 0 || existing.source_tag == 2)) {
                        SearchItem reused = existing;
                        reused.source_tag = 0;
                        win32_apps.push_back(std::move(reused));
                    }
                }
            }

            if (!st->alive.load(std::memory_order_acquire)) {
                st->is_indexing.store(false, std::memory_order_release);
                return;
            }

            // Merge scanned UWP + Win32 BEFORE pinned supplements so Start Menu .lnk paths
            // preserve their real Programs\<Folder>\*.lnk hierarchy for All Apps grouping.
            for (const auto& item : uwp_apps) {
                temp_cold.push_back(item);
            }
            for (auto& item : win32_apps) {
                temp_cold.push_back(std::move(item));
            }
            if (cfg_center != nullptr) {
                try {
                    const core::PinnedConfig pinned_cfg = cfg_center->GetPinnedConfig();
                    AppendPinnedItems(pinned_cfg, uwp_apps, temp_cold);
                } catch (...) {
                }
            }
            uwp_apps.clear();
            win32_apps.clear();

            if (!st->alive.load(std::memory_order_acquire)) {
                st->is_indexing.store(false, std::memory_order_release);
                return;
            }

            std::vector<SearchItem> final_cold;
            std::vector<HotSearchEntry> final_hot;
            BuildCacheTables(std::move(temp_cold), final_cold, final_hot);

            {
                std::unique_lock<std::shared_mutex> write_lock(st->s_cacheMutex);
                st->ColdCache.swap(final_cold);
                st->HotCache.swap(final_hot);
            }

            std::function<void()> ready_cb;
            bool run_again = false;
            uint32_t next_mask = 0;
            {
                std::lock_guard<std::mutex> lock(st->mutex);
                st->has_indexed_once.store(true, std::memory_order_release);
                ready_cb = st->on_index_ready;
                if (st->rescan_requested && st->alive.load(std::memory_order_acquire)) {
                    st->rescan_requested = false;
                    next_mask = st->pending_domain_mask != 0
                        ? st->pending_domain_mask
                        : kIndexDomainAll;
                    st->pending_domain_mask = 0;
                    run_again = true;
                } else {
                    st->is_indexing.store(false, std::memory_order_release);
                }
            }

            if (ready_cb && st->alive.load(std::memory_order_acquire)) {
                ready_cb();
            }

            if (run_again) {
                LaunchNextScanPass(st, next_mask);
            }
        }).detach();
    } catch (...) {
        st->is_indexing.store(false, std::memory_order_release);
    }
}

void SearchManager::RebuildIndexAsync() {
    RebuildDomainsAsync(kIndexDomainAll);
}

void SearchManager::RebuildDomainsAsync(uint32_t domain_mask) {
    TriggerDomains(state_, domain_mask);
}

void SearchManager::StartHotWatcher() {
    StopHotWatcher();
    if (!state_ || !state_->alive.load(std::memory_order_acquire)) {
        return;
    }

    watcher_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (watcher_stop_event_ == nullptr) {
        return;
    }

    HANDLE stop_ev = watcher_stop_event_;
    std::shared_ptr<SharedAsyncState> st = state_;
    try {
        watcher_thread_ = std::thread([st, stop_ev]() {
            constexpr ULONGLONG kDebounceMs = 2500;
            constexpr DWORD kNotifyFilter =
                FILE_NOTIFY_CHANGE_FILE_NAME |
                FILE_NOTIFY_CHANGE_DIR_NAME |
                FILE_NOTIFY_CHANGE_LAST_WRITE;

            struct DirWatchSlot {
                HANDLE dir_handle = INVALID_HANDLE_VALUE;
                HANDLE event_handle = nullptr;
                OVERLAPPED ov{};
                alignas(DWORD) std::array<uint8_t, 4096> buffer{};
                std::wstring normalized_root;
                bool watch_subtree = false;
                bool io_pending = false;

                void CloseAndCleanup() noexcept {
                    if (dir_handle != INVALID_HANDLE_VALUE) {
                        if (io_pending) {
                            ::CancelIoEx(dir_handle, &ov);
                            DWORD drained = 0;
                            ::GetOverlappedResult(dir_handle, &ov, &drained, TRUE);
                            io_pending = false;
                        }
                        ::CloseHandle(dir_handle);
                        dir_handle = INVALID_HANDLE_VALUE;
                    }
                    if (event_handle != nullptr) {
                        ::CloseHandle(event_handle);
                        event_handle = nullptr;
                    }
                }

                bool Arm() noexcept {
                    if (dir_handle == INVALID_HANDLE_VALUE || event_handle == nullptr) {
                        return false;
                    }
                    ::ResetEvent(event_handle);
                    ov = {};
                    ov.hEvent = event_handle;
                    const BOOL ok = ::ReadDirectoryChangesW(
                        dir_handle,
                        buffer.data(),
                        static_cast<DWORD>(buffer.size()),
                        watch_subtree ? TRUE : FALSE,
                        kNotifyFilter,
                        nullptr,
                        &ov,
                        nullptr);
                    if (!ok && ::GetLastError() != ERROR_IO_PENDING) {
                        io_pending = false;
                        return false;
                    }
                    io_pending = true;
                    return true;
                }
            };

            struct DefaultWatchDef {
                KNOWNFOLDERID id;
                bool subtree;
            };
            const DefaultWatchDef kDefaultDefs[4] = {
                {FOLDERID_CommonPrograms, true},
                {FOLDERID_Programs, true},
                {FOLDERID_PublicDesktop, false},
                {FOLDERID_Desktop, false},
            };

            // Heap-allocate slots so OVERLAPPED / buffer addresses remain pinned.
            std::vector<std::unique_ptr<DirWatchSlot>> dir_slots;
            dir_slots.reserve(4);
            std::unordered_set<std::wstring> seen_dirs;

            for (const auto& def : kDefaultDefs) {
                PWSTR raw_path = nullptr;
                if (FAILED(::SHGetKnownFolderPath(def.id, 0, nullptr, &raw_path)) ||
                    raw_path == nullptr) {
                    continue;
                }
                std::wstring dir_path(raw_path);
                ::CoTaskMemFree(raw_path);

                std::wstring norm = NormalizeDirKey(dir_path);
                if (norm.empty() || !seen_dirs.insert(norm).second) {
                    continue;
                }

                HANDLE h_dir = ::CreateFileW(
                    dir_path.c_str(),
                    FILE_LIST_DIRECTORY,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                    nullptr);
                if (h_dir == INVALID_HANDLE_VALUE) {
                    continue;
                }

                HANDLE h_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (h_ev == nullptr) {
                    ::CloseHandle(h_dir);
                    continue;
                }

                auto slot = std::make_unique<DirWatchSlot>();
                slot->dir_handle = h_dir;
                slot->event_handle = h_ev;
                slot->normalized_root = std::move(norm);
                slot->watch_subtree = def.subtree;
                if (slot->Arm()) {
                    dir_slots.push_back(std::move(slot));
                } else {
                    slot->CloseAndCleanup();
                }
            }

            // Pure-kernel UWP / MSIX package install/uninstall watcher (0 WinRT residency).
            HKEY uwp_reg_key = nullptr;
            HANDLE uwp_reg_event = nullptr;
            bool uwp_reg_active = false;
            constexpr const wchar_t* kUwpPackagesKey =
                L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\"
                L"CurrentVersion\\AppModel\\Repository\\Packages";

            if (::RegOpenKeyExW(HKEY_CURRENT_USER, kUwpPackagesKey, 0, KEY_NOTIFY, &uwp_reg_key) ==
                ERROR_SUCCESS) {
                uwp_reg_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (uwp_reg_event != nullptr &&
                    ::RegNotifyChangeKeyValue(
                        uwp_reg_key, FALSE, REG_NOTIFY_CHANGE_NAME, uwp_reg_event, TRUE) ==
                        ERROR_SUCCESS) {
                    uwp_reg_active = true;
                } else {
                    if (uwp_reg_event != nullptr) {
                        ::CloseHandle(uwp_reg_event);
                        uwp_reg_event = nullptr;
                    }
                    ::RegCloseKey(uwp_reg_key);
                    uwp_reg_key = nullptr;
                }
            }

            auto is_default_root_enabled = [&st](const std::wstring& norm_root) -> bool {
                std::lock_guard<std::mutex> lock(st->mutex);
                for (const auto& root : st->scan_roots) {
                    if (NormalizeDirKey(root.path) == norm_root) {
                        return true;
                    }
                }
                return false;
            };

            uint32_t pending_domains = kIndexDomainNone;
            ULONGLONG debounce_deadline = 0;

            while (st->alive.load(std::memory_order_acquire)) {
                HANDLE wait_handles[6]{};
                int handle_slot_map[6]{}; // >= 0: dir_slots index, -1: stop, -2: uwp_reg
                DWORD handle_count = 0;

                wait_handles[handle_count] = stop_ev;
                handle_slot_map[handle_count] = -1;
                ++handle_count;

                for (size_t i = 0; i < dir_slots.size() && handle_count < 5; ++i) {
                    if (dir_slots[i] && dir_slots[i]->io_pending) {
                        wait_handles[handle_count] = dir_slots[i]->event_handle;
                        handle_slot_map[handle_count] = static_cast<int>(i);
                        ++handle_count;
                    }
                }
                if (uwp_reg_active && uwp_reg_event != nullptr && handle_count < 6) {
                    wait_handles[handle_count] = uwp_reg_event;
                    handle_slot_map[handle_count] = -2;
                    ++handle_count;
                }

                DWORD timeout_ms = INFINITE;
                if (pending_domains != kIndexDomainNone) {
                    const ULONGLONG now = ::GetTickCount64();
                    if (now >= debounce_deadline) {
                        const uint32_t flush_mask = pending_domains;
                        pending_domains = kIndexDomainNone;
                        TriggerDomains(st, flush_mask);
                        continue;
                    }
                    const ULONGLONG remain = debounce_deadline - now;
                    timeout_ms = (remain > 60000ULL) ? 60000U : static_cast<DWORD>(remain);
                }

                const DWORD res =
                    ::WaitForMultipleObjects(handle_count, wait_handles, FALSE, timeout_ms);

                if (res == WAIT_OBJECT_0) {
                    break;
                }
                if (res == WAIT_TIMEOUT) {
                    if (pending_domains != kIndexDomainNone) {
                        const uint32_t flush_mask = pending_domains;
                        pending_domains = kIndexDomainNone;
                        TriggerDomains(st, flush_mask);
                    }
                    continue;
                }
                if (res < WAIT_OBJECT_0 || res >= WAIT_OBJECT_0 + handle_count) {
                    break;
                }

                const int mapped = handle_slot_map[res - WAIT_OBJECT_0];
                if (mapped == -2) {
                    ::ResetEvent(uwp_reg_event);
                    pending_domains |= kIndexDomainUwp;
                    debounce_deadline = ::GetTickCount64() + kDebounceMs;
                    if (::RegNotifyChangeKeyValue(
                            uwp_reg_key, FALSE, REG_NOTIFY_CHANGE_NAME, uwp_reg_event, TRUE) !=
                        ERROR_SUCCESS) {
                        uwp_reg_active = false;
                    }
                } else if (mapped >= 0 && static_cast<size_t>(mapped) < dir_slots.size()) {
                    auto& slot = *dir_slots[static_cast<size_t>(mapped)];
                    DWORD bytes = 0;
                    const BOOL got = ::GetOverlappedResult(slot.dir_handle, &slot.ov, &bytes, FALSE);
                    slot.io_pending = false;

                    if (got) {
                        if (IsRelevantDirNotifyBuffer(slot.buffer.data(), bytes, slot.watch_subtree) &&
                            is_default_root_enabled(slot.normalized_root)) {
                            pending_domains |= kIndexDomainWin32;
                            debounce_deadline = ::GetTickCount64() + kDebounceMs;
                        }
                        if (!slot.Arm()) {
                            slot.CloseAndCleanup();
                        }
                    } else {
                        const DWORD err = ::GetLastError();
                        if (err == ERROR_OPERATION_ABORTED) {
                            break;
                        }
                        if (err == ERROR_NOTIFY_ENUM_DIR) {
                            if (is_default_root_enabled(slot.normalized_root)) {
                                pending_domains |= kIndexDomainWin32;
                                debounce_deadline = ::GetTickCount64() + kDebounceMs;
                            }
                            if (!slot.Arm()) {
                                slot.CloseAndCleanup();
                            }
                        } else {
                            slot.CloseAndCleanup();
                        }
                    }
                }
            }

            for (auto& slot : dir_slots) {
                if (slot) {
                    slot->CloseAndCleanup();
                }
            }
            if (uwp_reg_key != nullptr) {
                ::RegCloseKey(uwp_reg_key);
            }
            if (uwp_reg_event != nullptr) {
                ::CloseHandle(uwp_reg_event);
            }
        });
    } catch (...) {
        ::CloseHandle(watcher_stop_event_);
        watcher_stop_event_ = nullptr;
    }
}

void SearchManager::StopHotWatcher() noexcept {
    if (watcher_stop_event_ != nullptr) {
        ::SetEvent(watcher_stop_event_);
    }
    if (watcher_thread_.joinable()) {
        try {
            watcher_thread_.join();
        } catch (...) {
        }
    }
    if (watcher_stop_event_ != nullptr) {
        ::CloseHandle(watcher_stop_event_);
        watcher_stop_event_ = nullptr;
    }
}

void SearchManager::ExportInstalledApps(
    std::vector<shell_view::CatalogAppEntry>& out_entries,
    bool& out_indexing) const {
    out_entries.clear();
    if (!state_) {
        out_indexing = false;
        return;
    }

    out_indexing = state_->is_indexing.load(std::memory_order_acquire) &&
                   !state_->has_indexed_once.load(std::memory_order_acquire);

    std::shared_lock<std::shared_mutex> read_lock(state_->s_cacheMutex);
    out_entries.reserve(state_->ColdCache.size());
    for (const auto& item : state_->ColdCache) {
        if (item.source_tag != 0 && item.source_tag != 2) {
            continue;
        }
        if (item.type != AppItemType::Win32 && item.type != AppItemType::UWP) {
            continue;
        }
        if (item.name.empty() || item.action_path.empty()) {
            continue;
        }

        shell_view::CatalogAppEntry entry;
        entry.name = item.name;
        entry.pinyin = item.pinyin;
        entry.action_path = item.action_path;
        entry.target_exe_path = item.target_exe_path;
        entry.kind = (item.type == AppItemType::UWP)
            ? shell_view::CatalogAppKind::Uwp
            : shell_view::CatalogAppKind::Win32;
        out_entries.push_back(std::move(entry));
    }
}

void SearchManager::Search(
    const std::wstring& query, std::vector<SearchItem>& outResults) const {
    if (query.empty() || !state_ || !state_->alive.load(std::memory_order_acquire)) {
        outResults.clear();
        return;
    }

    // 栈上固定缓冲区转换小写（长度 < 128 时 100% 零堆分配）
    wchar_t stackLowerBuf[128];
    std::wstring heapLowerBuf;
    std::wstring_view lowerQuery;
    if (query.size() < _countof(stackLowerBuf)) {
        for (size_t i = 0; i < query.size(); ++i) {
            stackLowerBuf[i] = ToLowerCharFast(query[i]);
        }
        lowerQuery = std::wstring_view(stackLowerBuf, query.size());
    } else {
        heapLowerBuf = ToLowerString(query);
        lowerQuery = heapLowerBuf;
    }

    const uint64_t queryAsciiMask = ComputeAsciiMask(lowerQuery);

    struct MatchCandidate {
        size_t index;
        int score;
    };

    // 直接在栈上固定大小数组中维护 Top 7 结果 ("Take 7, Show 5")
    MatchCandidate topCandidates[MAX_RESULTS]{};
    size_t topCount = 0;

    std::shared_lock<std::shared_mutex> lock(state_->s_cacheMutex);
    const auto& hotCache = state_->HotCache;
    const auto& coldCache = state_->ColdCache;
    const size_t cacheSize = hotCache.size();

    auto isBetterCandidate =
        [&hotCache, &coldCache](const MatchCandidate& a, const MatchCandidate& b) noexcept {
            if (a.score != b.score) {
                return a.score > b.score;
            }
            const auto& hotA = hotCache[a.index];
            const auto& hotB = hotCache[b.index];
            if (hotA.Type == AppItemType::Command && hotB.Type != AppItemType::Command) {
                return true;
            }
            if (hotB.Type == AppItemType::Command && hotA.Type != AppItemType::Command) {
                return false;
            }
            if (hotA.ScoreBias != hotB.ScoreBias) {
                return hotA.ScoreBias > hotB.ScoreBias;
            }
            if (hotA.Name != hotB.Name) {
                return hotA.Name < hotB.Name;
            }
            return coldCache[a.index].action_path < coldCache[b.index].action_path;
        };

    for (size_t i = 0; i < cacheSize; ++i) {
        const auto& hotItem = hotCache[i];
        if (!hotItem.Searchable) {
            continue;
        }

        // O(1) 64-bit ASCII 位图极速预过滤
        if ((hotItem.AsciiMask & queryAsciiMask) != queryAsciiMask) {
            continue;
        }

        const int score = EvaluateItemMatch(hotItem, query, lowerQuery);
        if (score > 0) {
            const MatchCandidate cand{i, score};
            if (topCount < MAX_RESULTS) {
                size_t insertPos = topCount;
                while (insertPos > 0 && isBetterCandidate(cand, topCandidates[insertPos - 1])) {
                    topCandidates[insertPos] = topCandidates[insertPos - 1];
                    --insertPos;
                }
                topCandidates[insertPos] = cand;
                ++topCount;
            } else if (isBetterCandidate(cand, topCandidates[MAX_RESULTS - 1])) {
                size_t insertPos = MAX_RESULTS - 1;
                while (insertPos > 0 && isBetterCandidate(cand, topCandidates[insertPos - 1])) {
                    topCandidates[insertPos] = topCandidates[insertPos - 1];
                    --insertPos;
                }
                topCandidates[insertPos] = cand;
            }
        }
    }

    // 仅对最终胜出的 Top N 结果访问冷数据，复用已有元素的内部 std::wstring 堆容量
    outResults.resize(topCount);
    for (size_t i = 0; i < topCount; ++i) {
        CopyItemReuseCapacity(outResults[i], coldCache[topCandidates[i].index]);
    }
}

void SearchManager::LaunchItem(const SearchItem& targetApp, bool run_as_admin) {
    if (targetApp.action_path.empty() && targetApp.target_exe_path.empty()) {
        return;
    }

    // 1. 100ms 原子 CAS 时间戳防抖（消除 Check-Then-Act 数据竞争，防止键盘回车物理抖动瞬发多次，兼顾极客连按响应）
    // 2. 在途并发配额原子计数（最多允许 4 个慢速 IO/UAC 请求并发，避免慢盘拖垮后续进程唤起）
    static std::atomic<ULONGLONG> s_lastLaunchTick{0};
    static std::atomic<int> s_activeLaunchCount{0};

    const ULONGLONG now = ::GetTickCount64();
    ULONGLONG last = s_lastLaunchTick.load(std::memory_order_relaxed);
    do {
        if (now - last < 100) {
            return;
        }
    } while (!s_lastLaunchTick.compare_exchange_weak(
        last, now, std::memory_order_acq_rel, std::memory_order_relaxed));

    if (s_activeLaunchCount.fetch_add(1, std::memory_order_acq_rel) >= 4) {
        s_activeLaunchCount.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    struct LaunchTask {
        AppItemType type;
        std::wstring actionPath;
        std::wstring targetExePath;
        std::wstring args;
        bool runAsAdmin;
    };

    const std::wstring_view embeddedArgs = ExtractEmbeddedArgsView(targetApp);
    LaunchTask task{
        targetApp.type,
        targetApp.action_path,
        targetApp.target_exe_path,
        std::wstring(embeddedArgs),
        run_as_admin,
    };

    try {
        std::thread([t = std::move(task)]() {
            struct LaunchScopeGuard {
                ~LaunchScopeGuard() noexcept {
                    s_activeLaunchCount.fetch_sub(1, std::memory_order_acq_rel);
                }
            } guard;

            os::LaunchRequest req{};
            req.show_cmd = SW_SHOWNORMAL;
            req.run_as_admin = t.runAsAdmin;

            if (t.type == AppItemType::UWP) {
                req.target = t.actionPath;
                req.kind = os::LaunchTargetKind::UwpApp;
            } else if (t.type == AppItemType::Win32) {
                if (!t.args.empty() && !t.targetExePath.empty() &&
                    !EndsWithCaseInsensitive(t.actionPath, L".lnk")) {
                    req.target = t.targetExePath;
                    req.arguments = t.args;
                } else {
                    req.target = t.actionPath;
                }
                req.kind = os::LaunchTargetKind::Win32App;
            } else if (t.type == AppItemType::Settings) {
                const std::wstring& exeToRun =
                    !t.targetExePath.empty() ? t.targetExePath : t.actionPath;
                if (exeToRun.empty()) {
                    return;
                }

                const bool isExplorer =
                    EndsWithCaseInsensitive(exeToRun, L"explorer.exe") ||
                    EndsWithCaseInsensitive(exeToRun, L"explorer");
                if (isExplorer && !t.args.empty()) {
                    if (FindSubstringCaseInsensitive(t.args, L"shell:::{") == 0 ||
                        t.args.starts_with(L"::{")) {
                        req.target = L"explorer.exe";
                        req.arguments = t.args;
                        req.kind = os::LaunchTargetKind::Win32App;
                    } else if (FindSubstringCaseInsensitive(t.args, L"shell:") == 0) {
                        req.target = t.args;
                        req.kind = os::LaunchTargetKind::UriScheme;
                    } else {
                        req.target = exeToRun;
                        req.arguments = t.args;
                        req.kind = os::LaunchTargetKind::AutoDetect;
                    }
                } else {
                    req.target = exeToRun;
                    req.arguments = t.args;
                    req.kind = os::LaunchTargetKind::AutoDetect;
                }
            } else {
                return;
            }

            (void)os::ProcessLauncher::LaunchSync(req);
        }).detach();
    } catch (...) {
        s_activeLaunchCount.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void SearchManager::LaunchCatalogEntry(
    const shell_view::CatalogAppEntry& entry,
    bool as_admin) {
    SearchItem item{};
    item.name = entry.name;
    item.action_path = entry.action_path;
    item.target_exe_path = entry.target_exe_path;
    item.type = (entry.kind == shell_view::CatalogAppKind::Uwp)
        ? AppItemType::UWP
        : AppItemType::Win32;
    LaunchItem(item, as_admin && item.type == AppItemType::Win32);
}

} // namespace liteshell::plugins::launcher
