#include "os/pch.h"
#include "modules/file_manager/DualTrackSearchEngine.h"
#include "shell_view/PortableDeviceManager.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "os/system/DriveStorageUtils.h"
#include "common/Hash.h"
#include "os/system/FileSystemUtils.h"
#include <bit>
#include <intrin.h>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#elif defined(_M_ARM64) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace liteshell::modules::file_manager {

namespace {

[[nodiscard]] constexpr wchar_t FoldAsciiLower(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
}

[[nodiscard]] constexpr bool IsQueryWhitespace(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
}

[[nodiscard]] constexpr bool IsExecutableExtensionLower(std::wstring_view ext) noexcept {
    return ext == L".exe" ||
           ext == L".bat" ||
           ext == L".cmd" ||
           ext == L".msi" ||
           ext == L".com";
}

[[nodiscard]] constexpr bool IsNeverShowExtLower(std::wstring_view lower_ext) noexcept {
    return lower_ext == L".lnk" ||
           lower_ext == L".url" ||
           lower_ext == L".pif" ||
           lower_ext == L".scf" ||
           lower_ext == L".library-ms" ||
           lower_ext == L".search-ms" ||
           lower_ext == L".searchconnector-ms" ||
           lower_ext == L".desklink" ||
           lower_ext == L".mapimail" ||
           lower_ext == L".mydocs" ||
           lower_ext == L".zfsendtotarget";
}

[[nodiscard]] constexpr bool EqualsAsciiCaseInsensitive(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (FoldAsciiLower(a[i]) != FoldAsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool IsNeverShowExtCaseInsensitive(std::wstring_view ext) noexcept {
    return EqualsAsciiCaseInsensitive(ext, L".lnk") ||
           EqualsAsciiCaseInsensitive(ext, L".url") ||
           EqualsAsciiCaseInsensitive(ext, L".pif") ||
           EqualsAsciiCaseInsensitive(ext, L".scf") ||
           EqualsAsciiCaseInsensitive(ext, L".library-ms") ||
           EqualsAsciiCaseInsensitive(ext, L".search-ms") ||
           EqualsAsciiCaseInsensitive(ext, L".searchconnector-ms") ||
           EqualsAsciiCaseInsensitive(ext, L".desklink") ||
           EqualsAsciiCaseInsensitive(ext, L".mapimail") ||
           EqualsAsciiCaseInsensitive(ext, L".mydocs") ||
           EqualsAsciiCaseInsensitive(ext, L".zfsendtotarget");
}

[[nodiscard]] constexpr bool StartsWithAsciiCaseInsensitive(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (FoldAsciiLower(str[i]) != FoldAsciiLower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool CanRecurseFolderPath(const std::wstring& folder_path) noexcept {
    if (folder_path.empty() ||
        folder_path.starts_with(L"::{") ||
        shell_view::PortableDeviceManager::IsPortableDevicePath(folder_path) ||
        shell_view::IsLinuxWslRootPath(folder_path) ||
        shell_view::IsUncHostRootPath(folder_path)) {
        return false;
    }
    if (StartsWithAsciiCaseInsensitive(folder_path, L"shell:")) {
        return ::_wcsicmp(folder_path.c_str(), L"shell:Desktop") == 0;
    }
    return true;
}

[[nodiscard]] constexpr bool HasAsciiAlpha(std::wstring_view text) noexcept {
    for (wchar_t ch : text) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool HasHanzi(std::wstring_view text) noexcept {
    for (wchar_t ch : text) {
        if (ch >= 0x4E00 && ch <= 0x9FA5) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr std::pair<uint16_t, uint16_t> ClampHighlightSpan(
    uint16_t start,
    uint16_t length,
    size_t display_len) noexcept {
    if (length == 0 || static_cast<size_t>(start) >= display_len) {
        return {uint16_t{0}, uint16_t{0}};
    }
    const size_t max_len = display_len - static_cast<size_t>(start);
    const size_t clamped = (std::min)(
        static_cast<size_t>(length),
        (std::min)(max_len, static_cast<size_t>(0xFFFFu)));
    return {start, static_cast<uint16_t>(clamped)};
}

#if defined(_M_X64) || defined(__x86_64__)
[[nodiscard]] bool DetectAvx2HardwareSupport() noexcept {
    int cpu_info[4]{};
    __cpuid(cpu_info, 0);
    if (cpu_info[0] < 7) {
        return false;
    }
    int cpu_info1[4]{};
    __cpuid(cpu_info1, 1);
    constexpr int kOsxsaveAndAvx = (1 << 27) | (1 << 28);
    if ((cpu_info1[2] & kOsxsaveAndAvx) != kOsxsaveAndAvx) {
        return false;
    }
    const unsigned __int64 xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ULL) != 0x6ULL) {
        return false;
    }
    int cpu_info7[4]{};
    __cpuidex(cpu_info7, 7, 0);
    return (cpu_info7[1] & (1 << 5)) != 0;
}

[[nodiscard]] bool HasAvx2RuntimeSupport() noexcept {
    static const bool s_avx2 = DetectAvx2HardwareSupport();
    return s_avx2;
}
#endif

[[nodiscard]] std::wstring NormalizeSearchQuery(std::wstring_view raw_query) {
    while (!raw_query.empty() && IsQueryWhitespace(raw_query.front())) {
        raw_query.remove_prefix(1);
    }
    while (!raw_query.empty() && IsQueryWhitespace(raw_query.back())) {
        raw_query.remove_suffix(1);
    }

    std::wstring out;
    out.reserve(raw_query.size());
    bool prev_space = false;
    for (wchar_t ch : raw_query) {
        if (IsQueryWhitespace(ch)) {
            if (!prev_space) {
                out.push_back(L' ');
                prev_space = true;
            }
        } else {
            out.push_back(FoldAsciiLower(ch));
            prev_space = false;
        }
    }
    return out;
}

[[nodiscard]] bool EqualsSubstringCaseFolded(
    const wchar_t* text,
    const wchar_t* lower_needle,
    size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        if (FoldAsciiLower(text[i]) != lower_needle[i]) {
            return false;
        }
    }
    return true;
}

#if defined(_M_X64) || defined(__x86_64__)
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
[[nodiscard]] size_t FindSubstringCaseFoldedAvx2(
    const wchar_t* h_ptr,
    const wchar_t* n_ptr,
    size_t n_len,
    size_t max_start,
    size_t& io_index) noexcept {
    const wchar_t first_lower = n_ptr[0];
    const __m256i v256_first = _mm256_set1_epi16(static_cast<short>(first_lower));
    const __m256i v256_upper_a_m1 = _mm256_set1_epi16(static_cast<short>(L'A' - 1));
    const __m256i v256_upper_z_p1 = _mm256_set1_epi16(static_cast<short>(L'Z' + 1));
    const __m256i v256_case_bit = _mm256_set1_epi16(0x0020);

    size_t i = io_index;
    for (; i + 16 <= max_start + 1; i += 16) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(h_ptr + i));
        const __m256i ge_a = _mm256_cmpgt_epi16(chunk, v256_upper_a_m1);
        const __m256i le_z = _mm256_cmpgt_epi16(v256_upper_z_p1, chunk);
        const __m256i is_upper_ascii = _mm256_and_si256(ge_a, le_z);
        const __m256i folded = _mm256_or_si256(chunk, _mm256_and_si256(is_upper_ascii, v256_case_bit));

        const __m256i eq_first = _mm256_cmpeq_epi16(folded, v256_first);
        uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(eq_first));

        while (mask != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask) >> 1);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    io_index = i;
                    _mm256_zeroupper();
                    return pos;
                }
            }
            mask &= ~(0x3u << (lane * 2));
        }
    }
    io_index = i;
    _mm256_zeroupper();
    return std::wstring_view::npos;
}
#endif

[[nodiscard]] std::wstring ExtractLowerExtension(std::wstring_view name, bool is_dir) {
    if (is_dir) {
        return L"";
    }
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= name.size()) {
        return L"";
    }
    std::wstring ext(name.substr(dot));
    for (wchar_t& ch : ext) {
        ch = FoldAsciiLower(ch);
    }
    return ext;
}

[[nodiscard]] SearchHitResult EvaluateTrack1Entry(
    const DirectoryEntry& entry,
    std::wstring_view lower_q) noexcept {
    SearchHitResult hit = DualTrackSearchEngine::EvaluateCandidateMatch(
        entry.display_name,
        lower_q,
        0,
        entry.is_directory);
    if (hit.IsMatched()) {
        const auto [cs, cl] = ClampHighlightSpan(
            hit.highlight_start,
            hit.highlight_length,
            entry.display_name.size());
        hit.highlight_start = cs;
        hit.highlight_length = cl;
        return hit;
    }

    // When show_file_extensions is disabled, allow matching visible file extensions on regular files,
    // while strictly excluding hidden NeverShowExt types (.lnk, .url, .pif, .scf, .library-ms, etc.).
    if (!entry.is_directory &&
        entry.raw_name.size() != entry.display_name.size() &&
        !IsNeverShowExtLower(entry.extension)) {
        hit = DualTrackSearchEngine::EvaluateCandidateMatch(
            entry.raw_name,
            lower_q,
            0,
            false);
        if (hit.IsMatched()) {
            if (entry.raw_name.starts_with(entry.display_name)) {
                const auto [cs, cl] = ClampHighlightSpan(
                    hit.highlight_start,
                    hit.highlight_length,
                    entry.display_name.size());
                hit.highlight_start = cs;
                hit.highlight_length = cl;
            } else {
                hit.highlight_start = 0;
                hit.highlight_length = 0;
            }
        }
    }

    return hit;
}

} // namespace

DualTrackSearchEngine::DualTrackSearchEngine()
    : async_lifetime_(std::make_shared<AsyncSearchLifetime>()) {}

DualTrackSearchEngine::~DualTrackSearchEngine() {
    Shutdown();
}

void DualTrackSearchEngine::Initialize(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    core::ConfigCenter* config_center) {
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    config_center_ = config_center;
    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        async_lifetime_ = std::make_shared<AsyncSearchLifetime>();
    }
}

void DualTrackSearchEngine::Shutdown() noexcept {
    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
    }
    CancelSearch();
}

void DualTrackSearchEngine::SetBaseDirectorySnapshot(
    std::shared_ptr<const DirectorySnapshot> base_snapshot) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const uint64_t new_gen = base_snapshot ? base_snapshot->generation_id : 0;
    const std::wstring new_folder = base_snapshot ? base_snapshot->folder_path : L"";

    if (new_gen != bound_base_generation_ || new_folder != bound_base_folder_) {
        narrowing_stack_.clear();
        bound_base_generation_ = new_gen;
        bound_base_folder_ = new_folder;
        track2_launched_for_current_query_ = false;
    }
    base_snapshot_ = std::move(base_snapshot);
}

std::shared_ptr<const DirectorySnapshot> DualTrackSearchEngine::GetBaseDirectorySnapshot() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return base_snapshot_;
}

std::wstring DualTrackSearchEngine::GetActiveQuery() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_query_;
}

void DualTrackSearchEngine::CancelSearch() noexcept {
    if (async_lifetime_) {
        async_lifetime_->search_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    search_active_.store(false, std::memory_order_release);

    std::lock_guard<std::mutex> lock(state_mutex_);
    (void)active_stop_source_.request_stop();
    active_stop_source_ = std::stop_source{};
    active_query_.clear();
    active_query_base_generation_ = 0;
    track2_launched_for_current_query_ = false;
}

size_t DualTrackSearchEngine::FindSubstringCaseFoldedSimd(
    std::wstring_view haystack,
    std::wstring_view lowercase_needle) noexcept {
    if (lowercase_needle.empty()) {
        return 0;
    }
    if (haystack.size() < lowercase_needle.size()) {
        return std::wstring_view::npos;
    }

    const size_t n_len = lowercase_needle.size();
    const size_t max_start = haystack.size() - n_len;
    const wchar_t first_lower = lowercase_needle[0];
    const wchar_t* h_ptr = haystack.data();
    const wchar_t* n_ptr = lowercase_needle.data();

    size_t i = 0;

#if defined(_M_X64) || defined(__x86_64__)
    // 1. x64 AVX2 16-wide UTF-16 (32-byte) branchless ASCII case-folding scan
    // with runtime CPUID + OS XGETBV YMM check (isolated in a noinline helper
    // so LTCG never hoists VEX/AVX2 instructions above the runtime guard).
    if (HasAvx2RuntimeSupport() && max_start + 1 >= 16) {
        const size_t avx2_pos = FindSubstringCaseFoldedAvx2(h_ptr, n_ptr, n_len, max_start, i);
        if (avx2_pos != std::wstring_view::npos) {
            return avx2_pos;
        }
    }

    // 2. x64 SSE2 8-wide UTF-16 fallback / remainder scan
    const __m128i v_first = _mm_set1_epi16(static_cast<short>(first_lower));
    const __m128i v_upper_a_minus_1 = _mm_set1_epi16(static_cast<short>(L'A' - 1));
    const __m128i v_upper_z_plus_1 = _mm_set1_epi16(static_cast<short>(L'Z' + 1));
    const __m128i v_case_bit = _mm_set1_epi16(0x0020);

    for (; i + 8 <= max_start + 1; i += 8) {
        const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_ptr + i));
        const __m128i ge_a = _mm_cmpgt_epi16(chunk, v_upper_a_minus_1);
        const __m128i le_z = _mm_cmplt_epi16(chunk, v_upper_z_plus_1);
        const __m128i is_upper_ascii = _mm_and_si128(ge_a, le_z);
        const __m128i folded = _mm_or_si128(chunk, _mm_and_si128(is_upper_ascii, v_case_bit));

        const __m128i eq_first = _mm_cmpeq_epi16(folded, v_first);
        uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(eq_first));

        while (mask != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask) >> 1);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask &= ~(0x3u << (lane * 2));
        }
    }
#elif defined(_M_ARM64) || defined(__aarch64__)
    // ARM64 NEON 16-wide unrolled + 8-wide UTF-16 branchless ASCII case-folding scan
    // for Surface Pro / Windows on ARM parity.
    const uint16x8_t v_first = vdupq_n_u16(static_cast<uint16_t>(first_lower));
    const uint16x8_t v_upper_a = vdupq_n_u16(static_cast<uint16_t>(L'A'));
    const uint16x8_t v_upper_z = vdupq_n_u16(static_cast<uint16_t>(L'Z'));
    const uint16x8_t v_case_bit = vdupq_n_u16(0x0020u);

    auto fold_and_eq_neon8 = [&](const wchar_t* src) noexcept -> uint16x8_t {
        const uint16x8_t chunk = vld1q_u16(reinterpret_cast<const uint16_t*>(src));
        const uint16x8_t is_upper = vandq_u16(vcgeq_u16(chunk, v_upper_a), vcleq_u16(chunk, v_upper_z));
        const uint16x8_t folded = vorrq_u16(chunk, vandq_u16(is_upper, v_case_bit));
        return vceqq_u16(folded, v_first);
    };

    for (; i + 16 <= max_start + 1; i += 16) {
        const uint16x8_t eq0 = fold_and_eq_neon8(h_ptr + i);
        const uint16x8_t eq1 = fold_and_eq_neon8(h_ptr + i + 8);
        const uint64_t any_mask = vget_lane_u64(
            vreinterpret_u64_u8(vshrn_n_u16(vorrq_u16(eq0, eq1), 8)),
            0);
        if (any_mask == 0) {
            continue;
        }

        uint64_t mask0 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq0, 8)), 0);
        while (mask0 != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask0) >> 3);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask0 &= ~(0xFFULL << (lane * 8));
        }

        uint64_t mask1 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq1, 8)), 0);
        while (mask1 != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask1) >> 3);
            const size_t pos = i + 8 + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask1 &= ~(0xFFULL << (lane * 8));
        }
    }

    for (; i + 8 <= max_start + 1; i += 8) {
        const uint16x8_t eq_first = fold_and_eq_neon8(h_ptr + i);
        uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq_first, 8)), 0);
        while (mask64 != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask64) >> 3);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask64 &= ~(0xFFULL << (lane * 8));
        }
    }
#endif

    // Scalar tail scan
    for (; i <= max_start; ++i) {
        if (FoldAsciiLower(h_ptr[i]) == first_lower) {
            if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + i + 1, n_ptr + 1, n_len - 1)) {
                return i;
            }
        }
    }

    return std::wstring_view::npos;
}

SearchHitResult DualTrackSearchEngine::EvaluateCandidateMatch(
    std::wstring_view candidate_name,
    std::wstring_view lowercase_query,
    uint16_t directory_depth,
    bool is_directory) noexcept {
    SearchHitResult res{};
    res.depth = directory_depth;

    if (lowercase_query.empty() || candidate_name.empty()) {
        return res;
    }

    constexpr size_t kMaxQueryTokens = 8;
    std::array<std::wstring_view, kMaxQueryTokens> tokens{};
    size_t token_count = 0;

    size_t scan_pos = 0;
    while (scan_pos < lowercase_query.size()) {
        while (scan_pos < lowercase_query.size() && IsQueryWhitespace(lowercase_query[scan_pos])) {
            ++scan_pos;
        }
        if (scan_pos >= lowercase_query.size()) {
            break;
        }
        if (token_count + 1 == kMaxQueryTokens) {
            size_t end = lowercase_query.size();
            while (end > scan_pos && IsQueryWhitespace(lowercase_query[end - 1])) {
                --end;
            }
            tokens[token_count++] = lowercase_query.substr(scan_pos, end - scan_pos);
            break;
        }
        size_t end = scan_pos + 1;
        while (end < lowercase_query.size() && !IsQueryWhitespace(lowercase_query[end])) {
            ++end;
        }
        tokens[token_count++] = lowercase_query.substr(scan_pos, end - scan_pos);
        scan_pos = end;
    }

    if (token_count == 0) {
        return res;
    }

    const auto compute_stem_len = [&]() noexcept -> size_t {
        if (is_directory) {
            return candidate_name.size();
        }
        const size_t dot_pos = candidate_name.find_last_of(L'.');
        return (dot_pos != std::wstring_view::npos && dot_pos > 0)
                   ? dot_pos
                   : candidate_name.size();
    };

    // Fast path for single-token queries (99% of interactive searches)
    if (token_count == 1) {
        const std::wstring_view tok = tokens[0];

        // 1. SIMD Case-Folded Substring Check (Exact / Prefix / Substring)
        const size_t match_pos = FindSubstringCaseFoldedSimd(candidate_name, tok);
        if (match_pos != std::wstring_view::npos) {
            res.highlight_start = static_cast<uint16_t>((std::min)(match_pos, static_cast<size_t>(0xFFFFu)));
            res.highlight_length = static_cast<uint16_t>((std::min)(tok.size(), static_cast<size_t>(0xFFFFu)));

            if (match_pos == 0) {
                const size_t stem_len = compute_stem_len();
                if (tok.size() == candidate_name.size() || tok.size() == stem_len) {
                    res.rank = SearchMatchRank::ExactMatch;
                } else {
                    res.rank = SearchMatchRank::PrefixMatch;
                }
            } else {
                res.rank = SearchMatchRank::SubstringMatch;
            }
            return res;
        }

        // 2. Guarded Full-Pinyin + Polyphone Initials DP Match
        //    Pure-ASCII / non-Hanzi filenames rejected by SIMD skip Pinyin completely.
        if (HasAsciiAlpha(tok) && HasHanzi(candidate_name)) {
            size_t pinyin_pos = 0;
            size_t pinyin_len = 0;
            if (core::PinyinMatcher::MatchPinyin(candidate_name, tok, &pinyin_pos, &pinyin_len)) {
                res.rank = SearchMatchRank::PinyinInitialsMatch;
                res.highlight_start = static_cast<uint16_t>((std::min)(pinyin_pos, static_cast<size_t>(0xFFFFu)));
                res.highlight_length = static_cast<uint16_t>((std::min)(pinyin_len, static_cast<size_t>(0xFFFFu)));
                return res;
            }
        }

        return res;
    }

    // Multi-token whitespace-separated AND query:
    // First check if the full query matches contiguously as a literal substring
    const size_t full_pos = FindSubstringCaseFoldedSimd(candidate_name, lowercase_query);
    if (full_pos != std::wstring_view::npos) {
        res.highlight_start = static_cast<uint16_t>((std::min)(full_pos, static_cast<size_t>(0xFFFFu)));
        res.highlight_length = static_cast<uint16_t>((std::min)(lowercase_query.size(), static_cast<size_t>(0xFFFFu)));
        if (full_pos == 0) {
            const size_t stem_len = compute_stem_len();
            if (lowercase_query.size() == candidate_name.size() || lowercase_query.size() == stem_len) {
                res.rank = SearchMatchRank::ExactMatch;
            } else {
                res.rank = SearchMatchRank::PrefixMatch;
            }
        } else {
            res.rank = SearchMatchRank::SubstringMatch;
        }
        return res;
    }

    int candidate_has_hanzi_state = -1;
    bool used_pinyin = false;
    size_t span_start = 0;
    size_t span_end = 0;

    for (size_t ti = 0; ti < token_count; ++ti) {
        const std::wstring_view tok = tokens[ti];
        size_t tok_pos = FindSubstringCaseFoldedSimd(candidate_name, tok);
        size_t tok_len = tok.size();

        if (tok_pos == std::wstring_view::npos) {
            if (!HasAsciiAlpha(tok)) {
                return res;
            }
            if (candidate_has_hanzi_state < 0) {
                candidate_has_hanzi_state = HasHanzi(candidate_name) ? 1 : 0;
            }
            if (candidate_has_hanzi_state == 0) {
                return res;
            }

            size_t py_pos = 0;
            size_t py_len = 0;
            if (!core::PinyinMatcher::MatchPinyin(candidate_name, tok, &py_pos, &py_len)) {
                return res;
            }
            used_pinyin = true;
            tok_pos = py_pos;
            tok_len = py_len;
        }

        if (ti == 0) {
            span_start = tok_pos;
            span_end = tok_pos + tok_len;
        } else if (tok_pos == span_end) {
            span_end += tok_len;
        }
    }

    res.highlight_start = static_cast<uint16_t>((std::min)(span_start, static_cast<size_t>(0xFFFFu)));
    res.highlight_length = static_cast<uint16_t>((std::min)(span_end - span_start, static_cast<size_t>(0xFFFFu)));
    if (used_pinyin) {
        res.rank = SearchMatchRank::PinyinInitialsMatch;
    } else if (span_start == 0) {
        res.rank = SearchMatchRank::PrefixMatch;
    } else {
        res.rank = SearchMatchRank::SubstringMatch;
    }
    return res;
}

void DualTrackSearchEngine::ExecuteQuery(
    std::wstring query,
    bool launch_recursive_bfs,
    bool preserve_view_anchor) {
    const std::wstring lower_q = NormalizeSearchQuery(query);
    if (lower_q.empty()) {
        CancelSearch();
        if (on_snapshot_ready_) {
            const auto base = GetBaseDirectorySnapshot();
            if (base) {
                on_snapshot_ready_(base, true);
            }
        }
        return;
    }

    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        return;
    }

    // Deduplicate unchanged normalized queries (e.g., trailing space or Enter/debounce escalation)
    bool escalate_track2_only = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (search_active_.load(std::memory_order_acquire) &&
            lower_q == active_query_ &&
            base_snapshot_ &&
            base_snapshot_->generation_id == bound_base_generation_ &&
            active_query_base_generation_ == bound_base_generation_ &&
            !narrowing_stack_.empty() &&
            !preserve_view_anchor) {
            if (launch_recursive_bfs && !track2_launched_for_current_query_) {
                escalate_track2_only = true;
            } else {
                return;
            }
        }
    }
    if (escalate_track2_only) {
        LaunchRecursiveSearchForActiveQuery();
        return;
    }

    const uint64_t gen =
        async_lifetime_->search_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    search_active_.store(true, std::memory_order_release);

    std::shared_ptr<const DirectorySnapshot> base_snap;
    NarrowingStep current_step;
    std::optional<NarrowingStep> prev_narrowing_step;
    bool exact_rollback_hit = false;
    bool can_recurse = false;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        (void)active_stop_source_.request_stop();
        active_stop_source_ = std::stop_source{};
        active_query_ = lower_q;
        base_snap = base_snapshot_;

        if (!base_snap) {
            active_query_base_generation_ = 0;
            track2_launched_for_current_query_ = false;
            return;
        }

        active_query_base_generation_ = base_snap->generation_id;
        track2_launched_for_current_query_ = launch_recursive_bfs;
        can_recurse =
            launch_recursive_bfs &&
            CanRecurseFolderPath(base_snap->folder_path) &&
            thread_pool_ != nullptr &&
            event_bus_ != nullptr;

        // Check Backspace rollback or Incremental Narrowing:
        // Pop any stack frames whose query is NOT a prefix of the new lower_q.
        while (!narrowing_stack_.empty()) {
            const std::wstring& top_q = narrowing_stack_.back().lowercase_query;
            if (lower_q.size() >= top_q.size() &&
                lower_q.compare(0, top_q.size(), top_q) == 0) {
                break;
            }
            narrowing_stack_.pop_back();
        }

        if (!narrowing_stack_.empty() &&
            narrowing_stack_.back().lowercase_query == lower_q) {
            exact_rollback_hit = true;
            current_step = narrowing_stack_.back();
        } else if (!narrowing_stack_.empty()) {
            prev_narrowing_step = narrowing_stack_.back();
        }
    }

    const size_t candidate_count = exact_rollback_hit
        ? current_step.matched_base_indices.size()
        : (prev_narrowing_step.has_value()
               ? prev_narrowing_step->matched_base_indices.size()
               : base_snap->entries.size());

    // Offload large Track-1 scans/sorts (>512 candidates) to MTA so typing in 10K+ folders never stalls UI.
    constexpr size_t kAsyncTrack1Threshold = 512u;
    const bool run_track1_async =
        (candidate_count > kAsyncTrack1Threshold) &&
        thread_pool_ != nullptr &&
        thread_pool_->IsRunning() &&
        event_bus_ != nullptr;

    auto compute_track1_step = [](const std::shared_ptr<const DirectorySnapshot>& snap,
                                  const std::wstring& lq,
                                  const std::optional<NarrowingStep>& prev_step,
                                  bool already_exact,
                                  NarrowingStep& out_step) {
        if (already_exact) {
            return;
        }
        out_step.lowercase_query = lq;
        if (prev_step.has_value()) {
            out_step.matched_base_indices.reserve(prev_step->matched_base_indices.size());
            out_step.match_details.reserve(prev_step->matched_base_indices.size());
            for (uint32_t entry_idx : prev_step->matched_base_indices) {
                if (entry_idx >= snap->entries.size()) {
                    continue;
                }
                const SearchHitResult hit = EvaluateTrack1Entry(snap->entries[entry_idx], lq);
                if (hit.IsMatched()) {
                    out_step.matched_base_indices.push_back(entry_idx);
                    out_step.match_details.push_back(hit);
                }
            }
        } else {
            out_step.matched_base_indices.reserve(snap->entries.size() / 4 + 16);
            out_step.match_details.reserve(snap->entries.size() / 4 + 16);
            for (uint32_t idx = 0; idx < static_cast<uint32_t>(snap->entries.size()); ++idx) {
                const SearchHitResult hit = EvaluateTrack1Entry(snap->entries[idx], lq);
                if (hit.IsMatched()) {
                    out_step.matched_base_indices.push_back(idx);
                    out_step.match_details.push_back(hit);
                }
            }
        }
    };

    if (run_track1_async) {
        const auto lifetime = async_lifetime_;
        thread_pool_->SubmitMta([this,
                                 lifetime,
                                 gen,
                                 base_snap,
                                 lower_q,
                                 prev_narrowing_step = std::move(prev_narrowing_step),
                                 exact_rollback_hit,
                                 current_step = std::move(current_step),
                                 can_recurse,
                                 preserve_view_anchor,
                                 compute_track1_step]() mutable {
            if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                return;
            }
            compute_track1_step(base_snap, lower_q, prev_narrowing_step, exact_rollback_hit, current_step);
            if (!lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                return;
            }

            auto track1_result = BuildSnapshotFromTrack1AndRecursive(
                base_snap,
                current_step,
                {},
                gen);
            track1_result->is_incremental_watcher_update = preserve_view_anchor;

            if (!lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                return;
            }

            event_bus_->PostCallbackToMainThread([this,
                                                  lifetime,
                                                  gen,
                                                  base_snap,
                                                  lower_q,
                                                  exact_rollback_hit,
                                                  current_step = std::move(current_step),
                                                  track1_result = std::move(track1_result),
                                                  can_recurse]() mutable {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                    lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                    return;
                }
                if (!exact_rollback_hit) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    if (base_snapshot_ && base_snapshot_->generation_id == base_snap->generation_id &&
                        active_query_ == lower_q) {
                        narrowing_stack_.push_back(current_step);
                    }
                }
                if (on_snapshot_ready_) {
                    on_snapshot_ready_(track1_result, !can_recurse);
                }
                if (can_recurse) {
                    StartTrack2RecursiveBfs(
                        gen,
                        base_snap->folder_path,
                        lower_q,
                        base_snap,
                        std::move(current_step));
                }
            });
        });
        return;
    }

    compute_track1_step(base_snap, lower_q, prev_narrowing_step, exact_rollback_hit, current_step);
    if (!exact_rollback_hit) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        narrowing_stack_.push_back(current_step);
    }

    // Immediately deliver Track 1 (0ms Instant Layer) results to UI for small directories
    auto track1_result = BuildSnapshotFromTrack1AndRecursive(
        base_snap,
        current_step,
        {},
        gen);
    track1_result->is_incremental_watcher_update = preserve_view_anchor;

    if (on_snapshot_ready_) {
        on_snapshot_ready_(track1_result, !can_recurse);
    }

    if (can_recurse) {
        StartTrack2RecursiveBfs(
            gen,
            base_snap->folder_path,
            lower_q,
            base_snap,
            std::move(current_step));
    }
}

void DualTrackSearchEngine::LaunchRecursiveSearchForActiveQuery() {
    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        return;
    }

    uint64_t gen = 0;
    std::wstring root_folder;
    std::wstring lower_q;
    std::shared_ptr<const DirectorySnapshot> base_snap;
    NarrowingStep track1_step;
    bool notify_non_recursable = false;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!search_active_.load(std::memory_order_acquire) ||
            active_query_.empty() ||
            narrowing_stack_.empty() ||
            !base_snapshot_ ||
            track2_launched_for_current_query_) {
            return;
        }

        track2_launched_for_current_query_ = true;
        if (!CanRecurseFolderPath(base_snapshot_->folder_path) ||
            thread_pool_ == nullptr ||
            event_bus_ == nullptr) {
            notify_non_recursable = true;
        } else {
            gen = async_lifetime_->search_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
            (void)active_stop_source_.request_stop();
            active_stop_source_ = std::stop_source{};
            root_folder = base_snapshot_->folder_path;
            lower_q = active_query_;
            base_snap = base_snapshot_;
            track1_step = narrowing_stack_.back();
        }
    }

    if (notify_non_recursable) {
        if (on_snapshot_ready_) {
            on_snapshot_ready_(nullptr, true);
        }
        return;
    }

    StartTrack2RecursiveBfs(
        gen,
        std::move(root_folder),
        std::move(lower_q),
        std::move(base_snap),
        std::move(track1_step));
}

std::shared_ptr<DirectorySnapshot> DualTrackSearchEngine::BuildSnapshotFromTrack1AndRecursive(
    const std::shared_ptr<const DirectorySnapshot>& base_snap,
    const NarrowingStep& track1_step,
    std::span<const RecursiveMatchedItem> recursive_items,
    uint64_t generation_id) {
    const size_t total_count = track1_step.matched_base_indices.size() + recursive_items.size();
    // Only Track-2 recursive items need new arena storage; Track-1 items zero-copy reuse base_snap's arena!
    const size_t estimated_arena_chars = recursive_items.empty()
        ? ContiguousStringArena::kMinSlabChars
        : (std::clamp)(
              recursive_items.size() * static_cast<size_t>(160) + static_cast<size_t>(256),
              ContiguousStringArena::kMinSlabChars,
              ContiguousStringArena::kDefaultSlabChars);

    auto snap = std::make_shared<DirectorySnapshot>();
    snap->generation_id = generation_id;
    snap->folder_path = base_snap ? base_snap->folder_path : L"";
    snap->status = EnumerationStatus::Ok;
    snap->is_search_result = true;
    snap->is_downloads_root = base_snap ? base_snap->is_downloads_root : false;
    snap->is_cloud_sync_scope = base_snap ? base_snap->is_cloud_sync_scope : false;
    snap->cloud_sync_provider_name = base_snap ? base_snap->cloud_sync_provider_name : L"";
    snap->sort_field = base_snap ? base_snap->sort_field : shell_view::ShellSortField::Name;
    snap->sort_ascending = base_snap ? base_snap->sort_ascending : true;
    if (base_snap && !track1_step.matched_base_indices.empty()) {
        snap->backing_arena_owner =
            (base_snap->string_arena.GetTotalAllocatedChars() > 0 || !base_snap->backing_arena_owner)
                ? base_snap
                : base_snap->backing_arena_owner;
    }
    if (!recursive_items.empty()) {
        snap->string_arena = ContiguousStringArena(estimated_arena_chars);
    }
    snap->entries.reserve(total_count);

    struct RankedIndex {
        uint32_t index = 0;
        SearchMatchRank rank = SearchMatchRank::NoMatch;
        uint16_t depth = 0;
        bool is_dir = false;
    };
    std::vector<RankedIndex> ranked;
    ranked.reserve(total_count);

    // 1. Copy Track-1 matched entries from base_snap (zero-copy string views backed by backing_arena_owner!)
    if (base_snap) {
        for (size_t i = 0; i < track1_step.matched_base_indices.size(); ++i) {
            const uint32_t base_idx = track1_step.matched_base_indices[i];
            if (base_idx >= base_snap->entries.size()) {
                continue;
            }
            DirectoryEntry dst = base_snap->entries[base_idx];

            const SearchHitResult& detail = track1_step.match_details[i];
            const auto [hs, hl] = ClampHighlightSpan(
                detail.highlight_start,
                detail.highlight_length,
                dst.display_name.size());
            dst.highlight_start = hs;
            dst.highlight_length = hl;

            const uint32_t new_idx = static_cast<uint32_t>(snap->entries.size());
            snap->entries.push_back(dst);
            ranked.push_back(RankedIndex{
                new_idx,
                detail.rank,
                0,
                dst.is_directory});
        }
    }

    // 2. Append Track-2 recursive BFS matched entries using pre-formatted metadata
    for (const auto& rec : recursive_items) {
        DirectoryEntry dst{};
        dst.id_hash = rec.id_hash;
        dst.full_path = snap->string_arena.Allocate(rec.full_path);
        dst.raw_name = snap->string_arena.Allocate(rec.raw_name);
        dst.display_name = snap->string_arena.Allocate(rec.display_name);
        dst.extension = snap->string_arena.Allocate(rec.extension);
        dst.type_name = snap->string_arena.Allocate(rec.type_name);
        dst.formatted_date = snap->string_arena.Allocate(rec.formatted_date);
        dst.formatted_added_date =
            (rec.formatted_added_date.empty() || rec.formatted_added_date == rec.formatted_date)
                ? dst.formatted_date
                : snap->string_arena.Allocate(rec.formatted_added_date);
        dst.formatted_size = rec.is_directory
            ? std::wstring_view{}
            : snap->string_arena.Allocate(rec.formatted_size);

        dst.file_size = rec.file_size;
        dst.last_write_time_100ns = rec.last_write_time_100ns;
        dst.added_time_100ns = rec.added_time_100ns;
        dst.file_attributes = rec.file_attributes;
        dst.kind = rec.kind;
        dst.visual_name_weight = rec.visual_name_weight;
        const auto [hs, hl] = ClampHighlightSpan(
            rec.highlight_start,
            rec.highlight_length,
            dst.display_name.size());
        dst.highlight_start = hs;
        dst.highlight_length = hl;

        dst.is_directory = rec.is_directory;
        dst.is_hidden = rec.is_hidden;
        dst.is_reparse_point = rec.is_reparse_point;
        dst.is_cloud_placeholder = rec.is_cloud_placeholder;
        dst.cloud_sync_state = rec.cloud_sync_state;
        dst.is_archive = rec.is_archive;
        dst.is_shortcut = rec.is_shortcut;
        dst.is_executable = rec.is_executable;

        const uint32_t new_idx = static_cast<uint32_t>(snap->entries.size());
        snap->entries.push_back(dst);
        ranked.push_back(RankedIndex{
            new_idx,
            rec.hit.rank,
            rec.hit.depth,
            dst.is_directory});
    }

    if (snap->entries.empty()) {
        snap->status = EnumerationStatus::Empty;
        return snap;
    }

    // Sort by relevance: ExactMatch > PrefixMatch > SubstringMatch > PinyinInitialsMatch > Shallower Depth > Natural Name
    std::sort(
        ranked.begin(),
        ranked.end(),
        [&snap](const RankedIndex& a, const RankedIndex& b) {
            if (a.rank != b.rank) {
                return static_cast<uint8_t>(a.rank) > static_cast<uint8_t>(b.rank);
            }
            if (a.depth != b.depth) {
                return a.depth < b.depth;
            }
            if (a.is_dir != b.is_dir) {
                return a.is_dir > b.is_dir;
            }
            return ::StrCmpLogicalW(
                       snap->entries[a.index].display_name.data(),
                       snap->entries[b.index].display_name.data()) < 0;
        });

    snap->sorted_indices.reserve(ranked.size());
    for (const auto& r : ranked) {
        snap->sorted_indices.push_back(r.index);
    }

    return snap;
}

void DualTrackSearchEngine::StartTrack2RecursiveBfs(
    uint64_t search_gen,
    std::wstring root_folder_path,
    std::wstring lowercase_query,
    std::shared_ptr<const DirectorySnapshot> base_snap,
    NarrowingStep track1_snapshot) {
    (void)root_folder_path;
    const auto lifetime = async_lifetime_;
    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    std::stop_token cancel_tok;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cancel_tok = active_stop_source_.get_token();
    }

    bool show_hidden = false;
    bool show_super_hidden = false;
    bool show_extensions = true;
    if (config_center_) {
        const auto fm_cfg = config_center_->GetConfig().file_manager;
        show_hidden = fm_cfg.show_hidden_files;
        show_super_hidden = fm_cfg.show_super_hidden_files;
        show_extensions = fm_cfg.show_file_extensions;
    }

    // Seed the BFS frontier with non-virtual, non-surrogate child directories from base_snap
    // (works seamlessly for both normal directories and shell:Desktop merged User + Public Desktop).
    std::deque<BfsSubfolderTask> initial_frontier;
    if (base_snap) {
        for (const auto& entry : base_snap->entries) {
            if (entry.is_directory &&
                !entry.is_virtual_node &&
                !entry.is_reparse_point &&
                !entry.full_path.empty() &&
                !StartsWithAsciiCaseInsensitive(entry.full_path, L"shell:") &&
                !entry.full_path.starts_with(L"::{")) {
                initial_frontier.push_back(BfsSubfolderTask{
                    std::wstring(entry.full_path),
                    1});
            }
        }
    }

    core::EventBus* const ev_bus = event_bus_;
    core::ThreadPool* const pool = thread_pool_;

    if (initial_frontier.empty()) {
        if (on_snapshot_ready_ && ev_bus != nullptr) {
            ev_bus->PostCallbackToMainThread(
                [this, lifetime, search_gen]() {
                    if (!lifetime->alive.load(std::memory_order_acquire) ||
                        lifetime->search_generation.load(std::memory_order_acquire) != search_gen) {
                        return;
                    }
                    if (on_snapshot_ready_) {
                        on_snapshot_ready_(nullptr, true);
                    }
                });
        }
        return;
    }

    // Shared cooperative dynamic work-stealing BFS state across MTA worker tasks
    struct SharedBfsContext {
        DualTrackSearchEngine* owner = nullptr;
        std::shared_ptr<AsyncSearchLifetime> lifetime;
        core::ThreadPool* pool = nullptr;
        core::EventBus* ev_bus = nullptr;
        std::stop_token cancel_tok;
        std::stop_source cap_stop_source;
        uint64_t search_gen = 0;
        std::wstring lowercase_query;
        std::shared_ptr<const DirectorySnapshot> base_snap;
        NarrowingStep track1_snapshot;
        bool show_hidden = false;
        bool show_super_hidden = false;
        bool show_extensions = true;
        uint32_t max_workers = 1;

        std::mutex frontier_mutex;
        std::deque<BfsSubfolderTask> frontier;
        uint32_t running_workers = 0;

        std::mutex hits_mutex;
        std::vector<RecursiveMatchedItem> accumulated_hits;
        uint64_t last_flush_tick_ms = ::GetTickCount64();
        size_t last_flushed_count = 0;
    };

    auto ctx = std::make_shared<SharedBfsContext>();
    ctx->owner = this;
    ctx->lifetime = lifetime;
    ctx->pool = pool;
    ctx->ev_bus = ev_bus;
    ctx->cancel_tok = cancel_tok;
    ctx->search_gen = search_gen;
    ctx->lowercase_query = std::move(lowercase_query);
    ctx->base_snap = std::move(base_snap);
    ctx->track1_snapshot = std::move(track1_snapshot);
    ctx->show_hidden = show_hidden;
    ctx->show_super_hidden = show_super_hidden;
    ctx->show_extensions = show_extensions;
    uint32_t max_search_workers = (std::clamp)(pool->GetMtaWorkerCount(), 1u, 4u);
    if (ctx->base_snap) {
        const wchar_t search_drv =
            os::DriveStorageUtils::TryExtractDriveLetter(ctx->base_snap->folder_path);
        if (search_drv != 0 &&
            os::DriveStorageUtils::GetDriveMediaKindCached(search_drv) ==
                os::DriveMediaKind::OpticalPhysical) {
            // Avoid concurrent head seek thrashing on physical optical discs.
            max_search_workers = 1u;
        }
    }
    ctx->max_workers = max_search_workers;
    ctx->frontier = std::move(initial_frontier);

    struct BfsWorkerRunner {
        static void SpawnWorker(const std::shared_ptr<SharedBfsContext>& c) {
            c->pool->SubmitMta([c]() { RunLoop(c); });
        }

        [[nodiscard]] static bool IsUserCancelled(const SharedBfsContext& c) noexcept {
            return c.cancel_tok.stop_requested() ||
                   !c.lifetime->alive.load(std::memory_order_acquire) ||
                   c.lifetime->search_generation.load(std::memory_order_acquire) != c.search_gen;
        }

        static void RunLoop(const std::shared_ptr<SharedBfsContext>& c) {
            std::vector<RecursiveMatchedItem> local_batch_hits;
            std::vector<BfsSubfolderTask> local_discovered_dirs;
            local_batch_hits.reserve(32);
            local_discovered_dirs.reserve(32);

            std::array<BfsSubfolderTask, 4> popped_tasks{};
            bool is_final_finishing_worker = false;

            for (;;) {
                const bool user_cancelled = IsUserCancelled(*c);
                const bool cap_reached = c->cap_stop_source.stop_requested();

                size_t popped_count = 0;
                {
                    std::lock_guard<std::mutex> lock(c->frontier_mutex);
                    if (user_cancelled || cap_reached || c->frontier.empty()) {
                        if (cap_reached) {
                            c->frontier.clear();
                        }
                        if (c->running_workers > 0) {
                            --c->running_workers;
                        }
                        is_final_finishing_worker =
                            (!user_cancelled && c->running_workers == 0 && c->frontier.empty());
                        break;
                    }

                    // Batch-pop up to 4 folders per lock acquisition when frontier is wide,
                    // while keeping 1-per-worker distribution when frontier is small.
                    const size_t max_batch = (std::clamp)(
                        c->frontier.size() / static_cast<size_t>(c->max_workers),
                        static_cast<size_t>(1),
                        static_cast<size_t>(4));
                    while (popped_count < max_batch && !c->frontier.empty()) {
                        popped_tasks[popped_count++] = std::move(c->frontier.front());
                        c->frontier.pop_front();
                    }
                }

                for (size_t ti = 0; ti < popped_count; ++ti) {
                    if (IsUserCancelled(*c) || c->cap_stop_source.stop_requested()) {
                        break;
                    }

                    const BfsSubfolderTask& current_dir_task = popped_tasks[ti];
                    std::wstring search_pattern =
                        os::FileSystemUtils::ToExtendedLengthPath(current_dir_task.folder_path);
                    if (!search_pattern.empty() && search_pattern.back() != L'\\') {
                        search_pattern.push_back(L'\\');
                    }
                    search_pattern.push_back(L'*');

                    WIN32_FIND_DATAW ffd{};
                    HANDLE hfind = ::FindFirstFileExW(
                        search_pattern.c_str(),
                        FindExInfoBasic,
                        &ffd,
                        FindExSearchNameMatch,
                        nullptr,
                        FIND_FIRST_EX_LARGE_FETCH);
                    if (hfind == INVALID_HANDLE_VALUE) {
                        continue;
                    }

                    do {
                        if (IsUserCancelled(*c) || c->cap_stop_source.stop_requested()) {
                            break;
                        }

                        const std::wstring_view raw_name(ffd.cFileName);
                        if (raw_name == L"." || raw_name == L"..") {
                            continue;
                        }

                        const uint32_t attrs = ffd.dwFileAttributes;
                        if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(raw_name, attrs)) {
                            if (!c->show_super_hidden) {
                                continue;
                            }
                        } else if ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0 && !c->show_hidden) {
                            continue;
                        }

                        const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        const bool is_surrogate_reparse =
                            DirectoryEnumerator::IsNameSurrogateReparsePoint(attrs, ffd.dwReserved0);

                        // Enqueue child directory for next BFS level (pruning symlinks/junctions
                        // and unpopulated cloud directories to avoid network population storms!)
                        if (is_dir && !is_surrogate_reparse &&
                            !shell_view::CloudSyncRootManager::IsUnhydratedCloudDirectoryAttributes(attrs) &&
                            current_dir_task.depth < kMaxRecursiveBfsDepth) {
                            std::wstring child_full = current_dir_task.folder_path;
                            if (!child_full.empty() && child_full.back() != L'\\') {
                                child_full.push_back(L'\\');
                            }
                            child_full.append(raw_name);
                            local_discovered_dirs.push_back(BfsSubfolderTask{
                                std::move(child_full),
                                static_cast<uint16_t>(current_dir_task.depth + 1)});
                        }

                        // Zero-allocation candidate evaluation (never matching NeverShowExt suffixes)
                        SearchHitResult hit{};
                        if (is_dir) {
                            hit = EvaluateCandidateMatch(
                                raw_name,
                                c->lowercase_query,
                                current_dir_task.depth,
                                true);
                        } else {
                            const size_t dot_pos = raw_name.find_last_of(L'.');
                            const bool has_ext =
                                (dot_pos != std::wstring_view::npos &&
                                 dot_pos > 0 &&
                                 dot_pos + 1 < raw_name.size());
                            const bool never_show_ext =
                                has_ext && IsNeverShowExtCaseInsensitive(raw_name.substr(dot_pos));
                            const std::wstring_view display_view =
                                (has_ext && (never_show_ext || !c->show_extensions))
                                    ? raw_name.substr(0, dot_pos)
                                    : raw_name;
                            hit = EvaluateCandidateMatch(
                                display_view,
                                c->lowercase_query,
                                current_dir_task.depth,
                                false);
                            if (!hit.IsMatched() &&
                                !never_show_ext &&
                                display_view.size() != raw_name.size()) {
                                hit = EvaluateCandidateMatch(
                                    raw_name,
                                    c->lowercase_query,
                                    current_dir_task.depth,
                                    false);
                            }
                        }

                        if (hit.IsMatched()) {
                            std::wstring disp_name =
                                shell_view::DesktopNamespaceModel::ComputeDisplayName(
                                    raw_name,
                                    is_dir,
                                    c->show_extensions);
                            if (!is_dir &&
                                c->show_extensions &&
                                disp_name.size() != raw_name.size()) {
                                // Ensure 100% parity with DesktopNamespaceModel NeverShowExt rules
                                hit = EvaluateCandidateMatch(
                                    disp_name,
                                    c->lowercase_query,
                                    current_dir_task.depth,
                                    false);
                                if (!hit.IsMatched()) {
                                    continue;
                                }
                            }

                            std::wstring full_path = current_dir_task.folder_path;
                            if (!full_path.empty() && full_path.back() != L'\\') {
                                full_path.push_back(L'\\');
                            }
                            full_path.append(raw_name);

                            const uint64_t fsize = is_dir
                                ? 0ULL
                                : ((static_cast<uint64_t>(ffd.nFileSizeHigh) << 32) |
                                   static_cast<uint64_t>(ffd.nFileSizeLow));
                            const uint64_t ftime =
                                (static_cast<uint64_t>(ffd.ftLastWriteTime.dwHighDateTime) << 32) |
                                static_cast<uint64_t>(ffd.ftLastWriteTime.dwLowDateTime);
                            const uint64_t ctime =
                                (static_cast<uint64_t>(ffd.ftCreationTime.dwHighDateTime) << 32) |
                                static_cast<uint64_t>(ffd.ftCreationTime.dwLowDateTime);
                            const uint64_t atime = (std::max)(ctime, ftime);
                            std::wstring ext = ExtractLowerExtension(raw_name, is_dir);

                            RecursiveMatchedItem item{};
                            item.id_hash = HashNormalizedPathFnv1a64(full_path);
                            item.full_path = std::move(full_path);
                            item.raw_name = std::wstring(raw_name);
                            item.display_name = std::move(disp_name);
                            item.type_name = DirectoryEnumerator::GetCachedExtensionTypeName(ext, is_dir);
                            item.formatted_date = DirectoryEnumerator::FormatFileTimeForDisplay(ftime);
                            item.formatted_added_date = (atime == ftime)
                                ? item.formatted_date
                                : DirectoryEnumerator::FormatFileTimeForDisplay(atime);
                            item.formatted_size = DirectoryEnumerator::FormatFileSizeForDisplay(fsize, is_dir);
                            item.file_size = fsize;
                            item.last_write_time_100ns = ftime;
                            item.added_time_100ns = atime;
                            item.file_attributes = attrs;
                            item.visual_name_weight =
                                DirectoryEnumerator::ComputeVisualLengthWeight(item.display_name);

                            if (raw_name.starts_with(item.display_name)) {
                                const auto [hs, hl] = ClampHighlightSpan(
                                    hit.highlight_start,
                                    hit.highlight_length,
                                    item.display_name.size());
                                item.highlight_start = hs;
                                item.highlight_length = hl;
                            } else {
                                const SearchHitResult dh = EvaluateCandidateMatch(
                                    item.display_name,
                                    c->lowercase_query,
                                    current_dir_task.depth,
                                    is_dir);
                                const auto [hs, hl] = ClampHighlightSpan(
                                    dh.highlight_start,
                                    dh.highlight_length,
                                    item.display_name.size());
                                item.highlight_start = hs;
                                item.highlight_length = hl;
                            }

                            item.is_directory = is_dir;
                            item.is_hidden = (attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
                            item.is_reparse_point = is_surrogate_reparse;
                            item.is_cloud_placeholder =
                                DirectoryEnumerator::IsCloudPlaceholderAttributes(attrs);
                            item.cloud_sync_state =
                                shell_view::CloudSyncRootManager::ClassifyCloudSyncState(
                                    attrs,
                                    ffd.dwReserved0,
                                    c->base_snap && c->base_snap->is_cloud_sync_scope);
                            item.is_archive = !is_dir && DirectoryEnumerator::IsArchiveExtension(ext);
                            item.is_shortcut = !is_dir && (ext == L".lnk" || ext == L".url");
                            item.is_executable = !is_dir && IsExecutableExtensionLower(ext);

                            if (is_dir) {
                                item.kind = shell_view::ShellItemKind::Directory;
                            } else if (ext == L".lnk") {
                                item.kind = shell_view::ShellItemKind::ShortcutLnk;
                            } else if (ext == L".url") {
                                item.kind = shell_view::ShellItemKind::ShortcutUrl;
                            } else {
                                item.kind = shell_view::ShellItemKind::File;
                            }
                            item.extension = std::move(ext);
                            item.hit = hit;

                            local_batch_hits.push_back(std::move(item));
                            if (local_batch_hits.size() >= kMaxRecursiveMatches) {
                                break;
                            }
                        }
                    } while (::FindNextFileW(hfind, &ffd));

                    ::FindClose(hfind);
                }

                // Append batch hits first (enforcing kMaxRecursiveMatches = 4096 cap)
                if (!local_batch_hits.empty()) {
                    std::vector<RecursiveMatchedItem> snapshot_copy;
                    bool should_stream_flush = false;
                    {
                        std::lock_guard<std::mutex> lock(c->hits_mutex);
                        for (auto& h : local_batch_hits) {
                            if (c->accumulated_hits.size() >= kMaxRecursiveMatches) {
                                break;
                            }
                            c->accumulated_hits.push_back(std::move(h));
                        }
                        local_batch_hits.clear();

                        if (c->accumulated_hits.size() >= kMaxRecursiveMatches) {
                            (void)c->cap_stop_source.request_stop();
                        } else {
                            const uint64_t now_ms = ::GetTickCount64();
                            if ((c->accumulated_hits.size() - c->last_flushed_count) >=
                                    kStreamBatchFlushThreshold &&
                                (now_ms - c->last_flush_tick_ms) >= kStreamFlushIntervalMs) {
                                snapshot_copy = c->accumulated_hits;
                                c->last_flushed_count = c->accumulated_hits.size();
                                c->last_flush_tick_ms = now_ms;
                                should_stream_flush = true;
                            }
                        }
                    }

                    if (should_stream_flush &&
                        !IsUserCancelled(*c) &&
                        !c->cap_stop_source.stop_requested() &&
                        c->ev_bus != nullptr) {
                        auto progressive_snap = BuildSnapshotFromTrack1AndRecursive(
                            c->base_snap,
                            c->track1_snapshot,
                            snapshot_copy,
                            c->search_gen);
                        progressive_snap->is_partial_progressive = true;
                        progressive_snap->is_incremental_watcher_update = true;

                        DualTrackSearchEngine* const self_ptr = c->owner;
                        const auto life = c->lifetime;
                        const uint64_t gen = c->search_gen;
                        c->ev_bus->PostCallbackToMainThread(
                            [self_ptr, life, gen, snap = std::move(progressive_snap)]() {
                                if (!life->alive.load(std::memory_order_acquire) ||
                                    life->search_generation.load(std::memory_order_acquire) != gen) {
                                    return;
                                }
                                if (self_ptr->on_snapshot_ready_) {
                                    self_ptr->on_snapshot_ready_(snap, false);
                                }
                            });
                    }
                }

                // Push discovered child directories and dynamically wake idle worker slots up to max_workers
                uint32_t newly_spawned = 0;
                if (!local_discovered_dirs.empty()) {
                    if (IsUserCancelled(*c) || c->cap_stop_source.stop_requested()) {
                        local_discovered_dirs.clear();
                    } else {
                        std::lock_guard<std::mutex> lock(c->frontier_mutex);
                        for (auto& d : local_discovered_dirs) {
                            c->frontier.push_back(std::move(d));
                        }
                        local_discovered_dirs.clear();

                        if (!IsUserCancelled(*c) &&
                            !c->cap_stop_source.stop_requested() &&
                            c->running_workers < c->max_workers) {
                            const uint32_t avail_slots = c->max_workers - c->running_workers;
                            newly_spawned = static_cast<uint32_t>(
                                (std::min)(c->frontier.size(), static_cast<size_t>(avail_slots)));
                            c->running_workers += newly_spawned;
                        }
                    }
                }
                for (uint32_t s = 0; s < newly_spawned; ++s) {
                    SpawnWorker(c);
                }
            }

            if (is_final_finishing_worker &&
                !IsUserCancelled(*c) &&
                c->ev_bus != nullptr) {
                std::vector<RecursiveMatchedItem> final_hits;
                size_t flushed_count = 0;
                {
                    std::lock_guard<std::mutex> lock(c->hits_mutex);
                    flushed_count = c->last_flushed_count;
                    final_hits = std::move(c->accumulated_hits);
                }

                DualTrackSearchEngine* const self_ptr = c->owner;
                const auto life = c->lifetime;
                const uint64_t gen = c->search_gen;

                if (flushed_count == 0 && final_hits.empty()) {
                    c->ev_bus->PostCallbackToMainThread(
                        [self_ptr, life, gen]() {
                            if (!life->alive.load(std::memory_order_acquire) ||
                                life->search_generation.load(std::memory_order_acquire) != gen) {
                                return;
                            }
                            if (self_ptr->on_snapshot_ready_) {
                                self_ptr->on_snapshot_ready_(nullptr, true);
                            }
                        });
                } else {
                    auto final_snap = BuildSnapshotFromTrack1AndRecursive(
                        c->base_snap,
                        c->track1_snapshot,
                        final_hits,
                        c->search_gen);
                    final_snap->is_incremental_watcher_update = true;

                    c->ev_bus->PostCallbackToMainThread(
                        [self_ptr, life, gen, snap = std::move(final_snap)]() {
                            if (!life->alive.load(std::memory_order_acquire) ||
                                life->search_generation.load(std::memory_order_acquire) != gen) {
                                return;
                            }
                            if (self_ptr->on_snapshot_ready_) {
                                self_ptr->on_snapshot_ready_(snap, true);
                            }
                        });
                }
            }
        }
    };

    uint32_t initial_workers = 0;
    {
        std::lock_guard<std::mutex> lock(ctx->frontier_mutex);
        initial_workers = static_cast<uint32_t>(
            (std::min)(ctx->frontier.size(), static_cast<size_t>(ctx->max_workers)));
        ctx->running_workers = initial_workers;
    }
    for (uint32_t w = 0; w < initial_workers; ++w) {
        BfsWorkerRunner::SpawnWorker(ctx);
    }
}

} // namespace liteshell::modules::file_manager
