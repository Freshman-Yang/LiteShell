#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/text/PinyinMatcher.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include <array>
#include <optional>
#include <shared_mutex>
#include <stop_token>

namespace liteshell::modules::file_manager {

// ============================================================================
// 3.5.4 SearchMatchRank, SearchHitResult & Structured SearchQuerySpec
// Relevance ordering: ExactMatch > PrefixMatch > SubstringMatch > PinyinInitialsMatch > Shallower Depth
// ============================================================================

enum class SearchMatchRank : uint8_t {
    NoMatch             = 0,
    PinyinInitialsMatch = 1, // e.g. "xtgh" -> "系统规划.docx"
    SubstringMatch      = 2, // Contiguous substring / unanchored wildcard / filter-only match
    PrefixMatch         = 3, // Filename starts with query or anchored prefix wildcard
    ExactMatch          = 4, // Filename (or stem) equals query
};

struct SearchHighlightSpan {
    uint16_t start = 0;
    uint16_t length = 0;
};

struct SearchHitResult {
    SearchMatchRank rank = SearchMatchRank::NoMatch;
    uint16_t highlight_start = 0;  // Primary character offset in display_name for accent bold highlight
    uint16_t highlight_length = 0; // Primary character count in display_name
    uint16_t highlight_start_2 = 0;
    uint16_t highlight_length_2 = 0;
    uint16_t highlight_start_3 = 0;
    uint16_t highlight_length_3 = 0;
    uint16_t depth = 0;            // 0 = current directory, 1 = immediate child subfolder, etc.

    [[nodiscard]] constexpr bool IsMatched() const noexcept {
        return rank != SearchMatchRank::NoMatch;
    }
};

enum class SearchKindFilter : uint8_t {
    Any = 0,
    Folder,
    File,
    Image,
    Video,
    Audio,
    Document,
    Code,
    Archive,
    Executable,
};

enum class SearchDatePreset : uint8_t {
    Any = 0,
    Today,
    Yesterday,
    Week,
    Month,
    Year,
    CustomRange,
};

enum class SearchSizePreset : uint8_t {
    Any = 0,
    Empty,
    Tiny,
    Small,
    Medium,
    Large,
    Huge,
    CustomRange,
};

struct SearchNameTerm {
    std::wstring pattern_lower;
    bool is_wildcard = false;
    bool is_quoted = false;
    bool is_negated = false;
    bool has_non_ascii = false;
    bool has_ascii_alpha = false;
};

struct SearchExtPredicate {
    std::vector<std::wstring> extensions_lower; // With leading dot, e.g. L".cpp"
    bool is_negated = false;
};

struct SearchKindPredicate {
    SearchKindFilter kind = SearchKindFilter::Any;
    bool is_negated = false;
};

struct SearchSizePredicate {
    uint64_t min_bytes = 0;
    uint64_t max_bytes = (std::numeric_limits<uint64_t>::max)();
    SearchSizePreset preset = SearchSizePreset::CustomRange;
    bool is_negated = false;
};

struct SearchDatePredicate {
    uint64_t min_filetime_100ns = 0;
    uint64_t max_filetime_100ns = (std::numeric_limits<uint64_t>::max)();
    SearchDatePreset preset = SearchDatePreset::CustomRange;
    bool is_negated = false;
};

struct SearchPathPredicate {
    std::wstring pattern_lower; // Backslash-normalized lowercase pattern
    bool is_wildcard = false;
    bool is_negated = false;
};

struct SearchQuerySpec {
    std::wstring normalized_query;
    std::vector<SearchNameTerm> name_terms;
    std::vector<SearchExtPredicate> ext_predicates;
    std::vector<SearchKindPredicate> kind_predicates;
    std::vector<SearchSizePredicate> size_predicates;
    std::vector<SearchDatePredicate> date_predicates;
    std::vector<SearchPathPredicate> path_predicates;

    bool scope_current_only = false;
    bool has_positive_size_filter = false;
    bool has_effective_criteria = false;
    bool has_incomplete_predicate = false;
    // True iff query consists purely of unquoted, non-negated, non-wildcard literal terms with no filters.
    // Only strictly monotonic queries can safely narrow from a string-prefix narrowing_stack_ frame.
    bool is_strictly_monotonic_literal = false;
};

// Lightweight UI projection parsed from raw query text (Single Source of Truth for filter button & menu).
struct SearchFilterUiSummary {
    bool scope_current_only = false;
    SearchKindFilter active_kind = SearchKindFilter::Any;
    SearchDatePreset active_date_preset = SearchDatePreset::Any;
    SearchSizePreset active_size_preset = SearchSizePreset::Any;
    bool has_ext_filter = false;
    bool has_path_filter = false;
    std::wstring active_path_filter_lower;
    bool has_wildcard = false;
    uint32_t active_filter_count = 0;

    [[nodiscard]] constexpr bool HasAnyFilter() const noexcept {
        return active_filter_count > 0;
    }
};

// ============================================================================
// 3.5.4 DualTrackSearchEngine:
// Track 1 (0ms Instant Layer): In-Memory AVX2/SSE2/NEON Case-Folded SIMD + 40KB Pinyin
//         Bitmask LUT + O(N) Wildcard Glob + Metadata Filter Predicates with
//         Safe Incremental Subset Narrowing & Backspace Snapshot Stack.
// Track 2 (On-Demand Recursive Layer): Multi-Threaded Work-Stealing BFS
//         FindFirstFileExW(FindExInfoBasic | FIND_FIRST_EX_LARGE_FETCH) Engine
//         with Reparse-Point & Unhydrated-Cloud Pruning, std::stop_token Cancellation,
//         Relative Parent Location Computation, and Stream-Append Progressive Delivery.
// ============================================================================

class DualTrackSearchEngine {
public:
    using SearchSnapshotCallback = std::function<void(
        std::shared_ptr<const DirectorySnapshot> result_snapshot,
        bool is_recursive_complete)>;

    inline static constexpr size_t kStreamBatchFlushThreshold = 64;
    inline static constexpr uint32_t kStreamFlushIntervalMs = 60;
    inline static constexpr uint16_t kMaxRecursiveBfsDepth = 32;
    inline static constexpr size_t kMaxRecursiveMatches = 4096;

    DualTrackSearchEngine();
    ~DualTrackSearchEngine();

    DualTrackSearchEngine(const DualTrackSearchEngine&) = delete;
    DualTrackSearchEngine& operator=(const DualTrackSearchEngine&) = delete;

    void Initialize(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        core::ConfigCenter* config_center);

    void Shutdown() noexcept;

    void SetOnSearchSnapshotReady(SearchSnapshotCallback callback) {
        on_snapshot_ready_ = std::move(callback);
    }

    // ------------------------------------------------------------------------
    // Base Directory Snapshot Binding & Explicit Sort Override
    // ------------------------------------------------------------------------

    // Binds the current directory's loaded snapshot as the Track-1 base dataset
    // and resets the incremental narrowing stack when the directory changes.
    void SetBaseDirectorySnapshot(std::shared_ptr<const DirectorySnapshot> base_snapshot);
    [[nodiscard]] std::shared_ptr<const DirectorySnapshot> GetBaseDirectorySnapshot() const;

    // Optional explicit column sort override during an active search session.
    // std::nullopt restores default Relevance ranking (SearchMatchRank > Depth > Folders > Name).
    void SetSortOverride(std::optional<std::pair<shell_view::ShellSortField, bool>> sort_override);
    [[nodiscard]] std::optional<std::pair<shell_view::ShellSortField, bool>> GetSortOverride() const;

    // ------------------------------------------------------------------------
    // Dual-Track Search Execution & Cancellation
    // ------------------------------------------------------------------------

    // Executes Track 1 synchronously (<1ms for small dirs, async MTA for >512 candidates)
    // and optionally launches Track 2 multi-threaded BFS recursive scan.
    void ExecuteQuery(
        std::wstring query,
        bool launch_recursive_bfs = true,
        bool preserve_view_anchor = false);

    // Launches Track 2 multi-threaded recursive BFS for the currently active Track 1 query
    // (used by debounced keystroke escalation or explicit Enter) without re-emitting Track 1.
    void LaunchRecursiveSearchForActiveQuery();

    // Cancels any in-flight Track 2 recursive BFS scan immediately via std::stop_source
    // and clears the active search state.
    void CancelSearch() noexcept;

    // Drops any completed Track 2 recursive result cache so the next query re-scans disk
    // (used on explicit F5 Refresh in This PC search and on WM_DEVICECHANGE volume changes).
    void InvalidateCompletedTrack2Cache() noexcept;

    [[nodiscard]] bool IsSearchActive() const noexcept {
        return search_active_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::wstring GetActiveQuery() const;

    // ------------------------------------------------------------------------
    // Static Query Parser, UI Filter Sync Helpers & Match Evaluators
    // ------------------------------------------------------------------------

    [[nodiscard]] static SearchQuerySpec ParseQuery(std::wstring_view raw_query);

    [[nodiscard]] static SearchFilterUiSummary SummarizeFiltersForUi(
        std::wstring_view raw_query,
        bool ignore_scope = false);

    // Replaces or inserts a `key:value` filter token in raw_query (empty value removes the key).
    // Recognizes key aliases (kind/type, date/dm, path/in) so duplicates never accumulate.
    [[nodiscard]] static std::wstring ApplyFilterTokenToQuery(
        std::wstring_view raw_query,
        std::wstring_view canonical_key,
        std::wstring_view value);

    // Strips all recognized structured filter tokens while preserving filename keywords/wildcards.
    [[nodiscard]] static std::wstring ClearAllFiltersFromQuery(std::wstring_view raw_query);

    // Computes parent folder path relative to root_folder_path (empty = direct child of root).
    [[nodiscard]] static std::wstring ComputeRelativeParentLocation(
        std::wstring_view full_path,
        std::wstring_view root_folder_path);

    // Evaluates a parsed SearchQuerySpec against an arbitrary item (used by RecycleBinView in-memory search).
    // Matches name terms strictly against display_name (never full_path) and returns highlight spans.
    [[nodiscard]] static SearchHitResult EvaluateQuerySpec(
        const SearchQuerySpec& spec,
        std::wstring_view display_name,
        std::wstring_view extension_lower,
        std::wstring_view parent_location,
        bool is_directory,
        uint64_t file_size_bytes,
        uint64_t timestamp_100ns) noexcept;

    // Evaluates whether candidate_name matches lowercase_query via SIMD case-folded
    // substring scan, O(N) wildcard glob, or zero-allocation Pinyin bitmask DP.
    [[nodiscard]] static SearchHitResult EvaluateCandidateMatch(
        std::wstring_view candidate_name,
        std::wstring_view lowercase_query,
        uint16_t directory_depth = 0,
        bool is_directory = false) noexcept;

    // Hardware-accelerated (AVX2 / SSE2 / NEON with scalar tail) branchless ASCII case-folded
    // UTF-16 substring search over ContiguousStringArena memory.
    // Returns character index of first match, or std::wstring_view::npos if not found.
    [[nodiscard]] static size_t FindSubstringCaseFoldedSimd(
        std::wstring_view haystack,
        std::wstring_view lowercase_needle) noexcept;

    // Iterative O(N) case-folded wildcard glob matcher supporting '*' and '?'.
    // Optional allow_leading_wildcard / allow_trailing_wildcard enable zero-allocation
    // unanchored / prefix-friendly wildcard matching (e.g. "*.pd" matching "doc.pdf").
    [[nodiscard]] static bool MatchWildcardCaseFolded(
        std::wstring_view text,
        std::wstring_view lowercase_pattern,
        uint16_t* out_highlight_start = nullptr,
        uint16_t* out_highlight_length = nullptr,
        bool allow_leading_wildcard = false,
        bool allow_trailing_wildcard = false) noexcept;

private:
    struct NarrowingStep {
        std::wstring lowercase_query;
        std::shared_ptr<const SearchQuerySpec> query_spec;
        std::vector<uint32_t> matched_base_indices;
        std::vector<SearchHitResult> match_details;
    };

    struct BfsSubfolderTask {
        std::wstring folder_path;
        uint16_t depth = 1;
        uint8_t volume_index = 0;
        bool is_hot_seed = false;
    };

    struct RecursiveMatchedItem {
        uint64_t id_hash = 0;
        std::wstring full_path;
        std::wstring raw_name;
        std::wstring display_name;
        std::wstring extension;
        std::wstring_view type_name;
        std::wstring formatted_date;
        std::wstring formatted_added_date;
        std::wstring formatted_size;
        uint64_t file_size = 0;
        uint64_t last_write_time_100ns = 0;
        uint64_t added_time_100ns = 0;
        uint32_t file_attributes = 0;
        shell_view::ShellItemKind kind = shell_view::ShellItemKind::File;
        uint16_t visual_name_weight = 0;
        uint16_t highlight_start = 0;
        uint16_t highlight_length = 0;
        uint16_t highlight_start_2 = 0;
        uint16_t highlight_length_2 = 0;
        uint16_t highlight_start_3 = 0;
        uint16_t highlight_length_3 = 0;
        bool is_directory = false;
        bool is_hidden = false;
        bool is_reparse_point = false;
        bool is_cloud_placeholder = false;
        shell_view::CloudSyncState cloud_sync_state = shell_view::CloudSyncState::None;
        bool is_archive = false;
        bool is_shortcut = false;
        bool is_executable = false;
        SearchHitResult hit{};
    };

    struct CompletedTrack2Cache {
        uint64_t base_generation_id = 0;
        std::wstring base_folder_path;
        std::wstring lowercase_query;
        std::shared_ptr<const SearchQuerySpec> query_spec;
        bool show_hidden = false;
        bool show_super_hidden = false;
        bool show_extensions = true;
        std::shared_ptr<const std::vector<RecursiveMatchedItem>> items;
    };

    struct AsyncSearchLifetime {
        std::atomic<bool> alive{true};
        std::atomic<uint64_t> search_generation{0};
        // Bit 0: has_override, Bit 1: ascending, Bits 8..15: static_cast<uint8_t>(ShellSortField)
        std::atomic<uint32_t> packed_sort_override{0};
        mutable std::shared_mutex callback_mutex;
        core::EventBus* event_bus = nullptr;

        void AttachEventBus(core::EventBus* bus) noexcept {
            std::unique_lock lock(callback_mutex);
            event_bus = bus;
        }

        void DetachAndInvalidate() noexcept {
            std::unique_lock lock(callback_mutex);
            alive.store(false, std::memory_order_release);
            event_bus = nullptr;
        }

        bool PostToMainThread(std::function<void()> fn) const {
            std::shared_lock lock(callback_mutex);
            if (!alive.load(std::memory_order_acquire) || event_bus == nullptr) {
                return false;
            }
            event_bus->PostCallbackToMainThread(std::move(fn));
            return true;
        }

        void SetSortOverride(
            std::optional<std::pair<shell_view::ShellSortField, bool>> ov) noexcept {
            uint32_t packed = 0u;
            if (ov.has_value()) {
                packed = 1u |
                    (ov->second ? 2u : 0u) |
                    (static_cast<uint32_t>(static_cast<uint8_t>(ov->first)) << 8);
            }
            packed_sort_override.store(packed, std::memory_order_release);
        }

        [[nodiscard]] std::optional<std::pair<shell_view::ShellSortField, bool>>
        GetSortOverride() const noexcept {
            const uint32_t packed = packed_sort_override.load(std::memory_order_acquire);
            if ((packed & 1u) == 0u) {
                return std::nullopt;
            }
            return std::make_pair(
                static_cast<shell_view::ShellSortField>((packed >> 8) & 0xFFu),
                (packed & 2u) != 0u);
        }
    };

    [[nodiscard]] static SearchHitResult EvaluateRecursiveMatchedItem(
        const RecursiveMatchedItem& item,
        const SearchQuerySpec& spec,
        std::wstring_view root_folder_path) noexcept;

    [[nodiscard]] static std::vector<RecursiveMatchedItem> FilterCompletedRecursiveItems(
        const std::vector<RecursiveMatchedItem>& cached_items,
        const SearchQuerySpec& spec,
        std::wstring_view root_folder_path);

    [[nodiscard]] std::shared_ptr<const std::vector<RecursiveMatchedItem>>
    TryMatchCompletedTrack2CacheLocked(
        const std::shared_ptr<const DirectorySnapshot>& base_snap,
        const SearchQuerySpec& new_spec,
        bool show_hidden,
        bool show_super_hidden,
        bool show_extensions) const noexcept;

    [[nodiscard]] static std::shared_ptr<DirectorySnapshot> BuildSnapshotFromTrack1AndRecursive(
        const std::shared_ptr<const DirectorySnapshot>& base_snap,
        const NarrowingStep& track1_step,
        std::span<const RecursiveMatchedItem> recursive_items,
        uint64_t generation_id,
        const std::optional<std::pair<shell_view::ShellSortField, bool>>& sort_override,
        bool search_in_progress,
        bool search_results_truncated);

    void StartTrack2RecursiveBfs(
        uint64_t search_gen,
        std::wstring root_folder_path,
        std::shared_ptr<const SearchQuerySpec> query_spec,
        std::shared_ptr<const DirectorySnapshot> base_snap,
        NarrowingStep track1_snapshot);

    std::shared_ptr<AsyncSearchLifetime> async_lifetime_;
    core::ThreadPool* thread_pool_ = nullptr;
    core::EventBus* event_bus_ = nullptr;
    core::ConfigCenter* config_center_ = nullptr;

    mutable std::mutex state_mutex_;
    std::shared_ptr<const DirectorySnapshot> base_snapshot_;
    uint64_t bound_base_generation_ = 0;
    uint64_t active_query_base_generation_ = 0;
    std::wstring bound_base_folder_;

    // Track 1 Incremental Narrowing & Backspace Rollback Stack
    std::vector<NarrowingStep> narrowing_stack_;
    std::optional<CompletedTrack2Cache> completed_track2_cache_;
    std::wstring active_query_;
    std::shared_ptr<const SearchQuerySpec> active_query_spec_;
    std::optional<std::pair<shell_view::ShellSortField, bool>> sort_override_;
    bool track2_launched_for_current_query_ = false;

    std::atomic<bool> search_active_{false};
    std::stop_source active_stop_source_;

    SearchSnapshotCallback on_snapshot_ready_;
};

} // namespace liteshell::modules::file_manager
