#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/render/TextureResourcePool.h"
#include "shell_view/IconExtractionPipeline.h"

namespace liteshell::shell_view {

// ============================================================================
// 3.3.2 PinnedItemsManager: Decoupled Storage (pinned.toml) & 256px Icon Cache
// Unpacks .lnk / .url / EXE / UWP AUMID / running HWND into self-contained
// launch metadata and pre-bakes 256px PNG icons into cache/icons/{id}.png.
// ============================================================================

class PinnedItemsManager {
public:
    PinnedItemsManager();
    ~PinnedItemsManager();

    PinnedItemsManager(const PinnedItemsManager&) = delete;
    PinnedItemsManager& operator=(const PinnedItemsManager&) = delete;

    // Initializes manager, subscribes to RequestPinItemMutationEvent & ConfigReloadedEvent,
    // and schedules a background check to backfill any missing cache/icons/{id}.png files
    // without uploading Start Menu GPU textures at startup.
    bool Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        core::TextureResourcePool* texture_pool = nullptr,
        IconExtractionPipeline* icon_pipeline = nullptr);

    void Shutdown() noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // Snapshot Queries & Pin State Checks
    // ------------------------------------------------------------------------

    [[nodiscard]] core::PinnedConfig GetPinnedConfigSnapshot() const;
    [[nodiscard]] std::vector<core::PinnedAppItem> GetStartMenuItems() const;
    [[nodiscard]] std::vector<core::PinnedAppItem> GetTaskbarItems() const;
    [[nodiscard]] std::vector<core::QuickAccessItem> GetQuickAccessItems() const;

    // Checks if a path, shortcut, or AUMID is currently pinned in the given target area.
    [[nodiscard]] bool IsPinned(
        events::PinTargetArea area,
        std::wstring_view path_or_aumid) const;

    [[nodiscard]] std::optional<core::PinnedAppItem> FindPinnedAppById(
        events::PinTargetArea area,
        std::string_view id) const;

    // Resolves the absolute filesystem path to a pinned item's pre-baked PNG icon.
    [[nodiscard]] std::filesystem::path ResolveCachedIconFullPath(
        const core::PinnedAppItem& item) const;

    // ------------------------------------------------------------------------
    // Pin / Unpin / Toggle / Rename / Reorder Operations (Four Entry Points)
    // ------------------------------------------------------------------------

    // Entry 1 & 3: Pin from Desktop, File Manager, or Win+S Launcher by path or AUMID.
    bool PinItem(
        events::PinTargetArea area,
        std::wstring_view target_path_or_aumid,
        std::wstring_view custom_display_name = {});

    bool UnpinItem(
        events::PinTargetArea area,
        std::wstring_view id_or_target_path);

    bool TogglePinItem(
        events::PinTargetArea area,
        std::wstring_view target_path_or_aumid,
        std::wstring_view custom_display_name = {});

    // Entry 2: Pin a running application directly from a Taskbar window HWND.
    bool PinRunningWindow(
        events::PinTargetArea area,
        HWND hwnd,
        std::wstring_view fallback_title = {});

    // F2 inline rename inside Start Menu: modifies only display name in pinned.toml,
    // strictly leaving the underlying disk file untouched.
    bool RenamePinnedItem(
        events::PinTargetArea area,
        std::string_view item_id,
        std::wstring_view new_display_name);

    // Relocates a broken Start Menu or Taskbar pinned item to a new existing target path,
    // deduplicating against existing pins and rebaking the 256px cached icon.
    [[nodiscard]] std::optional<core::PinnedAppItem> RelocatePinnedItem(
        events::PinTargetArea area,
        std::string_view item_id,
        std::wstring_view new_target_path);

    // Drag-and-drop reorder within Start Menu 6x6 grid, Taskbar, or Quick Access.
    bool ReorderPinnedItem(
        events::PinTargetArea area,
        size_t from_index,
        size_t to_index);

    // Ensures default Windows 11 Quick Access system folders (Desktop, Downloads, Documents,
    // Pictures, Music, Videos) are seeded once on fresh install.
    void EnsureDefaultQuickAccessSeeded();

    // Inserts a folder or moves an existing Quick Access folder to a specific gap index.
    bool InsertOrMoveQuickAccessItem(
        std::wstring_view folder_path,
        size_t insert_index,
        std::wstring_view custom_display_name = {});

    // Synchronizes Quick Access, Start Menu, and Taskbar entries when folders or files
    // are renamed or moved (single batched read/save per operation).
    bool SyncPathsRenamedOrMoved(
        const std::vector<events::ShellPathMovedPair>& pairs);

    bool SyncFolderRenamedOrMoved(
        std::wstring_view old_path,
        std::wstring_view new_path);

    // Lazily heals a broken Quick Access folder path via NTFS/ReFS FileId right before opening,
    // and backfills missing FileId metadata for existing pinned folders on first open.
    // Returns the resolved target path (or the original path if unchanged / not a Quick Access item).
    [[nodiscard]] std::wstring ResolveQuickAccessTargetForOpen(
        std::wstring_view target_path);

    // Toggle "Run as administrator" flag on a Start Menu or Taskbar pinned item.
    bool SetPinnedItemRunAsAdmin(
        events::PinTargetArea area,
        std::string_view item_id,
        bool run_as_admin);

    // Launches a decoupled PinnedAppItem via ProcessLauncher or FileManager navigation event.
    bool LaunchPinnedItem(
        const core::PinnedAppItem& item,
        bool force_admin = false,
        HMONITOR target_monitor = nullptr);

    // Checks local Win32/folder targets off the UI thread before launching; if missing, opens
    // a unified Unpin / Relocate / Keep self-healing dialog on the main thread for Start Menu or Taskbar.
    void LaunchPinnedItemWithSelfHealing(
        events::PinTargetArea area,
        const core::PinnedAppItem& item,
        bool force_admin = false,
        HMONITOR target_monitor = nullptr);

    // ------------------------------------------------------------------------
    // On-Demand Texture Loading & Icon Cache Pre-Baking
    // ------------------------------------------------------------------------

    // Called when Start Menu is first opened: loads pre-baked PNGs from cache/icons/ into
    // TextureResourcePool::Pinned on demand (never preloaded at process boot).
    void RequestStartMenuTexturesOnDemand(
        uint32_t target_size_px = 64,
        core::TextureResourcePool::TextureReadyCallback on_each_ready = nullptr);

    // Entry 4: Backfills missing cache/icons/{id}.png files in background after manual pinned.toml edit.
    void EnsureMissingIconCachesBakedAsync();

    // Resolves localized display name if `folder_path` matches one of the 6 core user Known Folders
    // (Desktop, Downloads, Documents, Pictures, Music, Videos); returns std::nullopt otherwise.
    [[nodiscard]] static std::optional<std::wstring> TryResolveKnownFolderLocalizedName(
        std::wstring_view folder_path);

    // Deep-unpacks a raw path (.lnk / .url / .exe / folder / AUMID) into a decoupled PinnedAppItem.
    [[nodiscard]] static core::PinnedAppItem UnpackAndDecoupleTarget(
        std::wstring_view raw_path_or_aumid,
        std::wstring_view explicit_display_name = {});

private:
    void RepairLegacyFileManagerPinnedItems();
    void ScheduleOneTimeStartMenuMigrationIfNeeded();
    void HandlePinMutationEvent(const events::RequestPinItemMutationEvent& ev);
    void BakeSingleItemIconAsync(
        std::string item_id,
        std::wstring source_for_icon,
        bool is_uwp,
        uint32_t notify_area_mask);
    void RemoveOrphanedIconCacheIfUnused(
        const core::PinnedConfig& cfg,
        std::string_view removed_id);
    void ScheduleBackfillQuickAccessFileIdAsync(std::wstring norm_dir_path);
    void ShowMissingPinnedTargetSelfHealingDialog(
        events::PinTargetArea area,
        const core::PinnedAppItem& item,
        bool force_admin);
    void BroadcastPinnedChanged(uint32_t area_mask);

    core::ConfigCenter* config_center_{nullptr};
    core::EventBus* event_bus_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    core::TextureResourcePool* texture_pool_{nullptr};
    IconExtractionPipeline* icon_pipeline_{nullptr};

    EventBus::ScopedSubscription mutation_sub_;
    EventBus::ScopedSubscription config_reload_sub_;
    EventBus::ScopedSubscription folder_moved_sub_;

    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };
    std::shared_ptr<AsyncLifetime> async_lifetime_;

    std::mutex file_id_backfill_mutex_;
    std::unordered_set<uint64_t> file_id_backfill_attempted_hashes_;

    bool missing_target_dialog_open_{false};
    std::atomic<bool> initialized_{false};
};

} // namespace liteshell::shell_view

namespace liteshell {
using shell_view::PinnedItemsManager;
} // namespace liteshell
