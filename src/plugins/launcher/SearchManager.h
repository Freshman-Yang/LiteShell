#pragma once

#include "core/async/ThreadPool.h"
#include "plugins/launcher/providers/SettingsProvider.h"
#include "shell_view/AppCatalogBridge.h"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace liteshell::core {
class ConfigCenter;
struct LauncherCustomRoot;
}

namespace liteshell::plugins::launcher {

class SearchManager {
public:
    inline static constexpr size_t MAX_RESULTS = 7;
    inline static constexpr size_t kDefaultMaxSearchResults = MAX_RESULTS;

    inline static constexpr uint32_t kIndexDomainNone   = 0;
    inline static constexpr uint32_t kIndexDomainWin32  = 1u << 0;
    inline static constexpr uint32_t kIndexDomainUwp    = 1u << 1;
    inline static constexpr uint32_t kIndexDomainPinned = 1u << 2;
    inline static constexpr uint32_t kIndexDomainAll    =
        kIndexDomainWin32 | kIndexDomainUwp | kIndexDomainPinned;

    SearchManager();
    ~SearchManager();

    SearchManager(const SearchManager&) = delete;
    SearchManager& operator=(const SearchManager&) = delete;

    void Initialize(
        core::ThreadPool* thread_pool,
        const std::vector<std::wstring>& custom_paths = {},
        std::function<void()> on_index_ready = nullptr,
        core::ConfigCenter* config_center = nullptr);

    void SetCustomPaths(std::vector<std::wstring> custom_paths);
    [[nodiscard]] std::vector<std::wstring> GetCustomPaths() const;
    void SetLauncherScanConfig(
        std::vector<core::LauncherCustomRoot> custom_roots,
        std::vector<std::string> disabled_default_sources);
    void SetScanRoots(std::vector<core::LauncherCustomRoot> scan_roots);

    // Non-blocking background index rebuild (full or sharded by domain mask).
    void RebuildIndexAsync();
    void RebuildDomainsAsync(uint32_t domain_mask);

    // Deterministic synchronous catalog injection for unit testing.
    void SetCatalogForTesting(std::vector<SearchItem> items);

    void Shutdown() noexcept;

    [[nodiscard]] bool HasIndexedAtLeastOnce() const noexcept;
    [[nodiscard]] bool IsIndexing() const noexcept;

    // Zero-allocation reuse search interface ("Take 7, Show 5" -> MAX_RESULTS = 7)
    void Search(const std::wstring& query, std::vector<SearchItem>& outResults) const;

    // On-demand export of scanned Win32 + UWP apps for Start Menu All Apps.
    void ExportInstalledApps(
        std::vector<shell_view::CatalogAppEntry>& out_entries,
        bool& out_indexing) const;

    static void LaunchItem(const SearchItem& targetApp, bool run_as_admin = false);
    static void LaunchCatalogEntry(const shell_view::CatalogAppEntry& entry, bool as_admin = false);

    struct HotSearchEntry {
        uint64_t AsciiMask = 0;
        std::wstring_view Name;
        std::wstring_view AltName;
        std::wstring_view Pinyin;
        std::wstring_view Keywords;
        std::wstring_view ExtraKeywords;
        AppItemType Type = AppItemType::Win32;
        bool Searchable = true;
        int8_t ScoreBias = 0;
    };

private:
    struct SharedAsyncState {
        std::atomic<bool> alive{true};
        std::atomic<bool> is_indexing{false};
        std::atomic<bool> has_indexed_once{false};

        mutable std::shared_mutex s_cacheMutex;
        std::vector<SearchItem> ColdCache;
        std::vector<HotSearchEntry> HotCache;

        mutable std::mutex mutex;
        std::vector<std::wstring> custom_paths;
        std::vector<core::LauncherCustomRoot> scan_roots;
        bool custom_paths_dirty{false};
        bool rescan_requested{false};
        uint32_t pending_domain_mask{0};
        std::function<void()> on_index_ready;
        core::ConfigCenter* config_center{nullptr};
    };

    static void BuildCacheTables(
        std::vector<SearchItem>&& temp_items,
        std::vector<SearchItem>& out_cold,
        std::vector<HotSearchEntry>& out_hot);

    static void TriggerDomains(const std::shared_ptr<SharedAsyncState>& st, uint32_t domain_mask);
    static void LaunchNextScanPass(
        const std::shared_ptr<SharedAsyncState>& st,
        uint32_t domain_mask);

    void StartHotWatcher();
    void StopHotWatcher() noexcept;

    std::shared_ptr<SharedAsyncState> state_;
    HANDLE watcher_stop_event_{nullptr};
    std::thread watcher_thread_;
};

} // namespace liteshell::plugins::launcher
