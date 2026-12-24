#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/text/PinyinMatcher.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include <stop_token>

namespace liteshell::modules::file_manager {

// ============================================================================
// 3.5.4 SearchMatchRank & SearchHitHighlight
// Relevance ordering: ExactMatch > PrefixMatch > SubstringMatch > PinyinInitialsMatch > Shallower Depth
// ============================================================================

enum class SearchMatchRank : uint8_t {
    NoMatch             = 0,
    PinyinInitialsMatch = 1, // e.g. "xtgh" -> "系统规划.docx"
    SubstringMatch      = 2, // Contiguous substring match inside filename
    PrefixMatch         = 3, // Filename starts with query
    ExactMatch          = 4, // Filename (or stem) equals query
};

struct SearchHitResult {
    SearchMatchRank rank = SearchMatchRank::NoMatch;
    uint16_t highlight_start = 0;  // Character offset in display_name for accent bold highlight
    uint16_t highlight_length = 0; // Character count in display_name
    uint16_t depth = 0;            // 0 = current directory, 1 = immediate child subfolder, etc.

    [[nodiscard]] constexpr bool IsMatched() const noexcept {
        return rank != SearchMatchRank::NoMatch;
    }
};

// ============================================================================
// 3.5.4 DualTrackSearchEngine:
// Track 1 (0ms Instant Layer): In-Memory AVX2/SSE2 Case-Folded SIMD + 40KB Pinyin
//         Bitmask LUT with Incremental Subset Narrowing & Backspace Snapshot Stack.
// Track 2 (On-Demand Recursive Layer): Multi-Threaded Work-Stealing BFS
//         FindFirstFileExW(FindExInfoBasic | FIND_FIRST_EX_LARGE_FETCH) Engine
//         with Reparse-Point Pruning, std::stop_token Microsecond Cancellation,
//         and Stream-Append Progressive UI Delivery.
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
    // Base Directory Snapshot Binding & Incremental Narrowing Cache
    // ------------------------------------------------------------------------

    // Binds the current directory's loaded snapshot as the Track-1 base dataset
    // and resets the incremental narrowing stack when the directory changes.
    void SetBaseDirectorySnapshot(std::shared_ptr<const DirectorySnapshot> base_snapshot);
    [[nodiscard]] std::shared_ptr<const DirectorySnapshot> GetBaseDirectorySnapshot() const;

    // ------------------------------------------------------------------------
    // Dual-Track Search Execution & Cancellation
    // ------------------------------------------------------------------------

    // Executes Track 1 synchronously (<1ms) using Incremental Subset Narrowing (or Backspace
    // snapshot rollback) and optionally launches Track 2 multi-threaded BFS recursive scan.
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

    [[nodiscard]] bool IsSearchActive() const noexcept {
        return search_active_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::wstring GetActiveQuery() const;

    // ------------------------------------------------------------------------
    // Static SIMD Case-Folded Scanner & Pinyin Polyphone Bitmask Evaluator
    // ------------------------------------------------------------------------

    // Evaluates whether candidate_name matches lowercase_query via SIMD case-folded
    // substring scan or zero-allocation full-Pinyin + polyphone bitmask DP, returning rank & highlight span.
    [[nodiscard]] static SearchHitResult EvaluateCandidateMatch(
        std::wstring_view candidate_name,
        std::wstring_view lowercase_query,
        uint16_t directory_depth = 0,
        bool is_directory = false) noexcept;

    // Hardware-accelerated (AVX2 / SSE2 with scalar tail) branchless ASCII case-folded
    // UTF-16 substring search over ContiguousStringArena memory.
    // Returns character index of first match, or std::wstring_view::npos if not found.
    [[nodiscard]] static size_t FindSubstringCaseFoldedSimd(
        std::wstring_view haystack,
        std::wstring_view lowercase_needle) noexcept;

private:
    struct NarrowingStep {
        std::wstring lowercase_query;
        std::vector<uint32_t> matched_base_indices;
        std::vector<SearchHitResult> match_details;
    };

    struct BfsSubfolderTask {
        std::wstring folder_path;
        uint16_t depth = 1;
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

    struct AsyncSearchLifetime {
        std::atomic<bool> alive{true};
        std::atomic<uint64_t> search_generation{0};
    };

    [[nodiscard]] static std::shared_ptr<DirectorySnapshot> BuildSnapshotFromTrack1AndRecursive(
        const std::shared_ptr<const DirectorySnapshot>& base_snap,
        const NarrowingStep& track1_step,
        std::span<const RecursiveMatchedItem> recursive_items,
        uint64_t generation_id);

    void StartTrack2RecursiveBfs(
        uint64_t search_gen,
        std::wstring root_folder_path,
        std::wstring lowercase_query,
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
    std::wstring active_query_;
    bool track2_launched_for_current_query_ = false;

    std::atomic<bool> search_active_{false};
    std::stop_source active_stop_source_;

    SearchSnapshotCallback on_snapshot_ready_;
};

} // namespace liteshell::modules::file_manager
