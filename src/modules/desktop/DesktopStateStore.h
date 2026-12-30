#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/config/ConfigCenter.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include <deque>

namespace liteshell::modules::desktop {

// ============================================================================
// 7.3.5 (1) desktop_state.toml [view] Dynamic View Switches
// ============================================================================

struct DesktopViewState {
    bool show_icons = true;
    bool auto_arrange = false;
    bool align_to_grid = true;
    shell_view::IconSizeTier icon_size_tier = shell_view::IconSizeTier::Medium;
    shell_view::ShellSortField sort_by = shell_view::ShellSortField::Name;
    bool sort_ascending = true;

    bool operator==(const DesktopViewState&) const noexcept = default;
};

// ============================================================================
// 7.3.5 (1) desktop_state.toml [[items]] Dual-Orientation Coordinate Entry
// ============================================================================

struct DesktopItemCoordinateEntry {
    std::string key;                 // "{source_domain}|{item_name}"
    std::wstring monitor_id;         // Hardware monitor identifier (e.g. "MONITOR\\SDC4161")
    PointI landscape_pos{0, 0};      // [col, row] in Landscape orientation (0-based)
    PointI portrait_pos{0, 0};       // [col, row] in Portrait orientation (0-based)
    bool has_explicit_landscape = true;
    bool has_explicit_portrait = false;
};

struct MonitorGridCapacity {
    HMONITOR monitor = nullptr;
    std::wstring monitor_id;           // Canonical ID ("MONITOR\\SDC4161", or disambiguated "#tag" if multi-identical)
    std::wstring hardware_instance_id; // Full hardware instance ID ("MONITOR\\SDC4161#tag") for exact dual-identical matching
    std::wstring gdi_device_name;      // Legacy GDI slot name ("\\\\.\\DISPLAY1") for smooth state migration
    int32_t columns = 1;
    int32_t rows = 1;
    bool is_primary = false;
    bool is_portrait = false;
};

struct ResolvedMonitorHardwareId {
    std::wstring monitor_id;
    std::wstring hardware_instance_id;
};

struct ResolvedDesktopItemPlacement {
    std::string key;
    uint64_t item_id_hash = 0;
    HMONITOR active_monitor = nullptr;
    std::wstring active_monitor_id;
    std::wstring home_monitor_id;
    PointI grid_pos{0, 0};           // Effective [col, row] on active_monitor
    PointF free_offset_dip{0.0f, 0.0f}; // Optional sub-cell offset when align_to_grid == false
    bool is_temporarily_consolidated = false;
};

// ============================================================================
// 3.1.5 DesktopStateStore: Surface Dual-Orientation Coordinates, Hot-Plug
// Monitor Consolidation/Restoration, Atomic-Save Anti-Jump & 500ms Debounce
// ============================================================================

class DesktopStateStore {
public:
    inline static constexpr uint32_t kSaveDebounceDelayMs = 500;
    inline static constexpr uint64_t kAtomicSaveTombstoneWindowMs = 3000;

    DesktopStateStore();
    ~DesktopStateStore();

    DesktopStateStore(const DesktopStateStore&) = delete;
    DesktopStateStore& operator=(const DesktopStateStore&) = delete;

    // Initializes state store from state/desktop_state.toml (or seeds defaults from ConfigCenter).
    bool Initialize(
        core::ConfigCenter* config_center,
        core::ThreadPool* thread_pool = nullptr);

    // Flushes any pending dirty state immediately and stops background debounce timer.
    void Shutdown() noexcept;

    [[nodiscard]] std::filesystem::path GetStateFilePath() const;

    // ------------------------------------------------------------------------
    // Key Construction Helpers ("{source_domain}|{item_name}")
    // ------------------------------------------------------------------------

    [[nodiscard]] static std::string MakeItemStateKey(const shell_view::ShellNamespaceItem& item);
    [[nodiscard]] static std::string MakePhysicalItemStateKey(
        bool is_public_desktop,
        std::wstring_view raw_file_name);
    [[nodiscard]] static std::string NormalizeLookupKey(std::string_view key);

    // Resolves stable hardware PnP monitor identifiers (e.g. "MONITOR\\SDC4161") from GDI
    // szDevice names ("\\\\.\\DISPLAY1"), automatically disambiguating multiple identical-model
    // external displays when connected simultaneously.
    [[nodiscard]] static std::vector<ResolvedMonitorHardwareId> ResolveMonitorHardwareIds(
        std::span<const std::wstring> gdi_device_names);

    // ------------------------------------------------------------------------
    // [view] Dynamic View State Access & Mutation
    // ------------------------------------------------------------------------

    [[nodiscard]] DesktopViewState GetViewState() const noexcept;
    void SetViewState(const DesktopViewState& state, bool schedule_save = true);

    void SetShowIcons(bool show);
    void SetAutoArrange(bool auto_arrange);
    void SetAlignToGrid(bool align_to_grid);
    void SetIconSizeTier(shell_view::IconSizeTier tier);
    void SetSortOrder(shell_view::ShellSortField sort_by, bool ascending);

    // Steps icon size tier up (+1) or down (-1) for Ctrl + Mouse Wheel zooming.
    // Returns true if the tier changed.
    bool StepIconSizeTier(int32_t wheel_step_direction);

    // ------------------------------------------------------------------------
    // [[items]] Dual-Orientation Coordinate Resolution & Hot-Plug Consolidation
    // ------------------------------------------------------------------------

    // Reconciles the current desktop namespace items against connected monitors:
    // 1. Restores items whose home monitor_id is connected to their landscape_pos or portrait_pos;
    // 2. If a monitor rotated to Portrait and the item's coordinate is out of bounds, flows to
    //    a free Portrait slot while preserving landscape_pos 100% untouched;
    // 3. Temporarily consolidates items from unplugged secondary monitors onto the primary monitor;
    // 4. Assigns new items (or recovers atomic-save tombstones) using column-major free-slot search.
    std::vector<ResolvedDesktopItemPlacement> ResolvePlacementsForMonitors(
        std::span<const shell_view::ShellNamespaceItem> items,
        std::span<const MonitorGridCapacity> monitors);

    // Updates an item's persistent monitor and grid coordinate (e.g. after user drag-and-drop).
    void SetItemGridPosition(
        const shell_view::ShellNamespaceItem& item,
        std::wstring_view target_monitor_id,
        PointI new_grid_pos,
        bool is_portrait_monitor,
        PointF free_offset_dip = PointF{0.0f, 0.0f});

    void SetItemGridPositionByKey(
        std::string_view key,
        std::wstring_view target_monitor_id,
        PointI new_grid_pos,
        bool is_portrait_monitor,
        PointF free_offset_dip = PointF{0.0f, 0.0f});

    struct BatchGridPositionUpdate {
        std::string key;
        std::wstring target_monitor_id;
        PointI new_grid_pos{0, 0};
        bool is_portrait_monitor = false;
        PointF free_offset_dip{0.0f, 0.0f};
    };
    void SetItemGridPositionsBatch(std::span<const BatchGridPositionUpdate> updates);

    // Reassigns items per monitor sequentially in column-major order while preserving each item's
    // assigned monitor_id and its opposite orientation coordinates.
    void ReassignSortedOrderAcrossMonitors(
        std::span<const shell_view::ShellNamespaceItem> sorted_items,
        std::span<const MonitorGridCapacity> monitors);

    // Applies undo/redo coordinate deltas from FileOperationEngine (restoring cross-monitor
    // ownership and orientation-specific coordinates).
    void ApplyLayoutCoordinateDeltas(
        std::span<const shell_view::DesktopGridCoordDelta> deltas,
        bool is_undo,
        std::span<const shell_view::ShellNamespaceItem> current_items,
        std::span<const MonitorGridCapacity> monitors);

    // Queries the remembered grid coordinate for an item (for saving undo snapshots before delete/move).
    [[nodiscard]] std::optional<std::pair<int32_t, int32_t>> GetRememberedGridPos(
        const shell_view::ShellNamespaceItem& item,
        bool is_portrait = false) const;

    // ------------------------------------------------------------------------
    // Anti-Jump Self-Healing (Rename Migration, Atomic Save Tombstone & Next Slot Hint)
    // ------------------------------------------------------------------------

    // Migrates coordinates in-place when a file is renamed on the Desktop or in File Manager.
    bool MigrateItemKeyOnRename(
        bool is_public_desktop,
        std::wstring_view old_raw_name,
        std::wstring_view new_raw_name);

    bool MigrateItemKeyOnRename(
        std::string_view old_key,
        std::string_view new_key);

    // Records a short-lived tombstone when a file is deleted so atomic save (delete + recreate)
    // by Office / code editors automatically reclaims the exact original grid cell.
    void RecordRemovedItemTombstone(
        bool is_public_desktop,
        std::wstring_view raw_file_name);

    void RecordRemovedItemTombstonesBatch(
        std::span<const std::pair<bool, std::wstring>> removed_items);

    // Records a desired placement hint for the next newly created/dropped item (e.g. right-click -> New).
    void SetNextNewItemPlacementHint(
        std::wstring monitor_id,
        PointI grid_pos,
        bool is_portrait,
        bool shift_if_occupied = false);

    // ------------------------------------------------------------------------
    // Persistence & 500ms Trailing Debounce
    // ------------------------------------------------------------------------

    void ScheduleDebouncedSave();
    bool FlushSaveNow();

    // Column-major first free cell finder: scans col = 0..cols-1, row = 0..rows-1.
    [[nodiscard]] static PointI FindFirstFreeColumnMajorSlot(
        const std::unordered_set<uint64_t>& occupied_cells,
        int32_t columns,
        int32_t rows,
        PointI preferred_start = PointI{0, 0}) noexcept;

    [[nodiscard]] static constexpr uint64_t PackCellCoord(int32_t col, int32_t row) noexcept {
        return (static_cast<uint64_t>(static_cast<uint32_t>(col)) << 32) |
               static_cast<uint64_t>(static_cast<uint32_t>(row));
    }

private:
    struct TombstoneEntry {
        DesktopItemCoordinateEntry entry;
        uint64_t removed_tick_ms = 0;
    };

    struct TombstoneExpiryNode {
        std::string norm_key;
        uint64_t removed_tick_ms = 0;
    };

    struct NextPlacementHint {
        std::wstring monitor_id;
        PointI grid_pos{0, 0};
        bool is_portrait = false;
        bool shift_if_occupied = false;
        uint64_t created_tick_ms = 0;
        bool active = false;
    };

    struct CrossMonitorMoveRecord {
        std::wstring old_monitor_id;
        std::wstring new_monitor_id;
        PointI old_pos{0, 0};
        PointI new_pos{0, 0};
    };

    bool LoadFromDisk();
    [[nodiscard]] std::string SerializeToToml() const;
    bool ParseFromTomlText(std::string_view toml_text);

    void StartDebounceWorker();
    void StopDebounceWorker() noexcept;
    static void CALLBACK OnDebounceTimerCallback(
        PTP_CALLBACK_INSTANCE instance,
        PVOID context,
        PTP_TIMER timer) noexcept;
    void PruneExpiredTombstonesLocked(uint64_t now_tick_ms) noexcept;

    core::ConfigCenter* config_center_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    std::filesystem::path state_file_path_;

    mutable std::shared_mutex state_mutex_;
    DesktopViewState view_state_{};

    // Normalized lowercase key -> coordinate entry
    std::unordered_map<std::string, DesktopItemCoordinateEntry> items_by_norm_key_;
    std::unordered_map<std::string, PointF> free_offsets_by_norm_key_;
    std::unordered_map<std::string, TombstoneEntry> tombstones_by_norm_key_;
    std::deque<TombstoneExpiryNode> tombstone_expiry_queue_;
    std::unordered_map<std::string, CrossMonitorMoveRecord> last_monitor_moves_;
    NextPlacementHint next_item_hint_{};
    std::wstring last_primary_monitor_id_;
    std::vector<std::wstring> last_connected_monitor_ids_;

    // Zero-thread 500ms trailing debounce timer state
    std::mutex debounce_mutex_;
    std::mutex file_write_mutex_;
    bool save_pending_{false};
    bool stop_debounce_worker_{false};
    PTP_TIMER debounce_timer_{nullptr};
};

} // namespace liteshell::modules::desktop
