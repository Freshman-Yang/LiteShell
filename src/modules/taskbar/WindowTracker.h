#pragma once

#include "os/pch.h"
#include "os/protocol/TaskbarListProtocol.h"
#include "os/window/ShellHooks.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "shell_view/PinnedItemsManager.h"

namespace liteshell::modules::taskbar {

class WorkspaceManager;

// ============================================================================
// 3.2.2 Tracked Window Instance & Merged Application Group Descriptors
// ============================================================================

struct TrackedWindowInstance {
    HWND hwnd = nullptr;
    DWORD process_id = 0;
    HMONITOR monitor = nullptr;
    std::wstring title;
    std::wstring class_name;
    std::wstring exe_path;
    std::wstring aumid;
    std::string group_key;

    bool is_uwp = false;
    bool is_packaged_app = false;
    bool exe_missing_embedded_icon = false;
    bool is_minimized = false;
    bool is_maximized = false;
    bool is_active = false;
    bool is_flashing = false;
    bool notified_button_created = false;

    uint64_t created_sequence = 0;
    uint64_t last_active_tick_ms = 0;
    uint64_t mru_sequence = 0;

    // ITaskbarList3/4 state
    os::TaskbarProgressState progress_state = os::TaskbarProgressState::NoProgress;
    float progress_ratio = 0.0f;
    os::DecodedIconBitmap overlay_bitmap;
    std::wstring overlay_description;
    std::wstring thumbnail_tooltip;
    std::optional<RectI> thumbnail_clip;
    std::vector<os::ResolvedThumbButton> thumb_buttons;
    uint64_t thumb_bar_revision = 0;
    HWND thumb_bar_target_hwnd = nullptr; // Actual HWND that registered ThumbBar (main or RegisterTab proxy)
    HWND thumbnail_proxy_hwnd = nullptr;  // RegisterTab / proxy HWND supplying custom DWM iconic thumbnail
    uint32_t thumbnail_tab_properties = 0; // ITaskbarList4 STPFLAG (STPF_*)
    std::optional<RectI> thumbnail_proxy_clip;

    [[nodiscard]] bool HasVisibleThumbButtons() const noexcept {
        for (const auto& btn : thumb_buttons) {
            if (!btn.IsHidden()) {
                return true;
            }
        }
        return false;
    }

    // Fallback runtime window HICON (converted to CPU pixels when needed)
    os::DecodedIconBitmap runtime_icon_bitmap;
    HICON last_hicon_handle = nullptr;
    uint64_t last_icon_query_tick_ms = 0;
    uint64_t initial_icon_hash = 0;
    uint64_t pre_aumid_icon_hash = 0;
    bool runtime_icon_changed = false;
};

struct TaskbarAppGroup {
    std::string group_key;
    bool is_pinned = false;
    size_t pinned_index = 0;
    core::PinnedAppItem pinned_item{};

    std::wstring display_name;
    std::wstring exe_or_target_path;
    std::wstring aumid;
    bool is_uwp = false;

    std::vector<TrackedWindowInstance> instances;

    // Aggregated group state for rendering on AppButtonsStripView
    bool has_active_window = false;
    bool has_flashing_window = false;
    bool all_minimized = true;
    bool has_dynamic_runtime_icon = false;
    os::TaskbarProgressState aggregate_progress_state = os::TaskbarProgressState::NoProgress;
    float aggregate_progress_ratio = 0.0f;
    os::DecodedIconBitmap active_overlay_bitmap;

    [[nodiscard]] bool IsRunning() const noexcept {
        return !instances.empty();
    }

    [[nodiscard]] size_t GetInstanceCount() const noexcept {
        return instances.size();
    }

    [[nodiscard]] bool HasMinimizedWindow() const noexcept {
        for (const auto& inst : instances) {
            if (inst.is_minimized || (inst.hwnd != nullptr && ::IsIconic(inst.hwnd) != FALSE)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool ShouldShowHoverPreview() const noexcept {
        for (const auto& inst : instances) {
            if (inst.hwnd == nullptr) {
                continue;
            }
            if (!inst.is_active || inst.is_minimized || ::IsIconic(inst.hwnd) != FALSE ||
                inst.HasVisibleThumbButtons()) {
                return true;
            }
        }
        return false;
    }

    // Returns the most recently active window instance (or the first instance).
    [[nodiscard]] const TrackedWindowInstance* GetPrimaryInstance() const noexcept;

    // Returns the next window instance in MRU order for Ctrl+Click cycling.
    [[nodiscard]] HWND GetNextMruWindow(HWND current_foreground) const noexcept;
};

// ============================================================================
// 3.2.2 WindowTracker: Window Filtering, AUMID Grouping, Occlusion & Show Desktop
// ============================================================================

class WindowTracker {
public:
    using GroupsChangedCallback = std::function<void()>;
    using DeferredGroupsRefreshCallback = std::function<void()>;
    using PreMinimizeCallback = std::function<void(HWND)>;
    using WindowSnapshotRetiredCallback = std::function<void(HWND)>;
    using WindowTitleChangedCallback =
        std::function<void(HWND hwnd, std::string_view group_key, std::wstring_view new_title)>;

    WindowTracker();
    ~WindowTracker() noexcept;

    WindowTracker(const WindowTracker&) = delete;
    WindowTracker& operator=(const WindowTracker&) = delete;

    bool Initialize(
        const ShellHostContext& ctx,
        os::TaskbarListProtocol* taskbar_list_protocol);

    void Shutdown() noexcept;

    void SetGroupsChangedCallback(GroupsChangedCallback callback);
    void SetDeferredGroupsRefreshCallback(DeferredGroupsRefreshCallback callback);
    void SetPreMinimizeCallback(PreMinimizeCallback callback);
    void SetWindowSnapshotRetiredCallback(WindowSnapshotRetiredCallback callback);
    void SetWindowTitleChangedCallback(WindowTitleChangedCallback callback);
    void SetWorkspaceManager(WorkspaceManager* workspace_manager) noexcept {
        workspace_manager_ = workspace_manager;
    }
    void RefreshForWorkspaceChange();
    void InvalidateShowDesktopSnapshot() noexcept {
        show_desktop_snapshot_.clear();
        minimize_others_snapshot_.clear();
        minimize_others_keep_hwnd_ = nullptr;
    }
    [[nodiscard]] HWND ResolveEffectiveActiveWindow(HWND fg_hwnd) const noexcept;
    void NotifyPreMinimizeWindow(HWND hwnd);
    void ResetVirtualDesktopManagerState() noexcept;
    void UpdateUnpinnedGroupOrder(const std::vector<std::string>& ordered_unpinned_keys);

    // Full rescan of current top-level windows and pinned items.
    void RefreshAllWindows();

    // Reloads pinned taskbar items from PinnedItemsManager / ConfigCenter and regroups.
    void ReloadPinnedItems();

    // Processes an incremental event from ShellHooks (ShellHook + WinEventHook dual engine).
    void HandleShellWindowEvent(const os::ShellWindowEvent& event);

    // Processes an ITaskbarList3/4 update unpacked by TaskbarListProtocol.
    void HandleTaskbarListEvent(const os::TaskbarListEvent& event);

    // Flushes any coalesced progress/metadata updates into a single RebuildGroups + NotifyGroupsChanged.
    void FlushDeferredGroupsRefresh();

    // Re-evaluates monitor assignments and per-monitor occlusion states.
    void UpdateMonitorAssignmentsAndOcclusion();

    // ------------------------------------------------------------------------
    // Queries for TaskbarWindow & AppButtonsStripView
    // ------------------------------------------------------------------------

    // Builds the ordered list of TaskbarAppGroups for a specific monitor.
    // When filter_current_monitor_only is true, running instances are filtered to target_monitor
    // (pinned items remain visible on all monitors, showing running indicators for matching instances).
    [[nodiscard]] std::vector<TaskbarAppGroup> GetGroupsForMonitor(
        HMONITOR target_monitor,
        bool is_primary_monitor,
        bool filter_current_monitor_only) const;

    [[nodiscard]] const TrackedWindowInstance* FindWindow(HWND hwnd) const noexcept;
    [[nodiscard]] std::vector<TrackedWindowInstance> GetTrackedWindowsSortedByMru() const;
    [[nodiscard]] std::vector<TrackedWindowInstance> GetWindowsForWorkspace(
        uint32_t workspace_id) const;
    [[nodiscard]] size_t CountWindowsForWorkspace(uint32_t workspace_id) const noexcept;
    [[nodiscard]] HWND FindTopWindowForWorkspace(
        uint32_t workspace_id,
        HWND exclude_hwnd = nullptr,
        bool require_currently_visible = false,
        const std::unordered_set<HWND>* pending_show_set = nullptr) const noexcept;
    [[nodiscard]] HWND GetActiveWindow() const noexcept { return active_hwnd_; }

    // Checks if the given monitor has at least one visible, non-minimized normal window
    // (Condition 1 of Pin-Open State Machine).
    [[nodiscard]] bool HasVisibleUnminimizedWindowOnMonitor(HMONITOR monitor) const noexcept;

    // Checks if any tracked window on the given monitor is currently flashing (HSHELL_FLASH).
    [[nodiscard]] bool HasFlashingWindowOnMonitor(HMONITOR monitor) const noexcept;

    // Clears flashing state for a window or group when user interacts with it.
    void ClearWindowFlash(HWND hwnd) noexcept;
    void ClearGroupFlash(std::string_view group_key) noexcept;

    // Returns the last known occlusion state for a monitor.
    [[nodiscard]] events::OcclusionState GetMonitorOcclusionState(HMONITOR monitor) const noexcept;

    // ------------------------------------------------------------------------
    // Show Desktop Snapshot Stack & Batch Window Arrangement
    // ------------------------------------------------------------------------

    void ExecuteBatchArrange(events::WindowBatchArrangeMode mode);
    void ToggleShowDesktop();
    void MinimizeAllWindows();
    void RestoreSnapshotWindows();
    void ToggleMinimizeOtherWindows();

    [[nodiscard]] bool HasActiveShowDesktopSnapshot() const noexcept {
        return !show_desktop_snapshot_.empty();
    }

    // ------------------------------------------------------------------------
    // Static Window Identity & AUMID / Process Inspection Helpers
    // ------------------------------------------------------------------------

    [[nodiscard]] static std::wstring QueryWindowTitleSafe(HWND hwnd);
    [[nodiscard]] static std::wstring QueryWindowTitleKernelFast(HWND hwnd) noexcept;
    [[nodiscard]] static std::wstring QueryWindowClassNameSafe(HWND hwnd);
    [[nodiscard]] static DWORD QueryEffectiveTargetProcessId(HWND hwnd, DWORD fallback_pid = 0) noexcept;
    [[nodiscard]] static std::wstring QueryProcessImagePath(DWORD process_id, HWND hwnd = nullptr);
    [[nodiscard]] static std::wstring QueryWindowAumid(HWND hwnd, DWORD process_id = 0);
    [[nodiscard]] static HICON QueryWindowHIconHandle(HWND hwnd) noexcept;
    [[nodiscard]] static os::DecodedIconBitmap QueryWindowRuntimeIcon(HWND hwnd) noexcept;
    [[nodiscard]] static std::string ComputeGroupKey(
        std::wstring_view aumid,
        std::wstring_view exe_or_target_path,
        HWND fallback_hwnd = nullptr);

    // Returns true if hwnd is a shell surface, cloaked frame, tool overlay, or standard maximized
    // window that must never trigger FullscreenExclusiveGame taskbar retreat.
    [[nodiscard]] static bool IsWindowExcludedFromFullscreenOcclusion(HWND hwnd) noexcept;

private:
    struct ShowDesktopSnapshotEntry {
        HWND hwnd = nullptr;
        bool was_maximized = false;
        bool was_foreground = false;
    };

    [[nodiscard]] bool IsWindowOnCurrentDesktop(HWND hwnd) const noexcept;
    bool UpsertTrackedWindow(
        HWND hwnd,
        bool is_new_creation = false,
        bool* out_visual_changed = nullptr,
        bool allow_parked_hidden = false);
    bool RemoveTrackedWindow(HWND hwnd);
    void UpdateTrackedWindowTitleInPlace(HWND hwnd) noexcept;
    void SyncWindowProgressState(TrackedWindowInstance& instance) const;
    void RebuildGroups();
    void NotifyGroupsChanged();

    void InvalidateShowDesktopSnapshotIfBroken(HWND newly_active_or_shown_hwnd) noexcept;
    [[nodiscard]] bool IsMonitorCurrentlyFullscreen(HMONITOR mon) const noexcept;
    [[nodiscard]] bool HasAnyFullscreenMonitor() const noexcept;
    [[nodiscard]] events::OcclusionState ProbeSingleMonitorOcclusion(
        const os::MonitorInfo& mon) const noexcept;
    [[nodiscard]] static bool IsWindowIgnoredForOcclusionZOrder(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsStandardMaximizedCaptionedWindow(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsRemoteDesktopOrVmProcess(
        std::wstring_view exe_path,
        std::wstring_view class_name) noexcept;

    ShellHostContext ctx_{};
    os::TaskbarListProtocol* taskbar_list_protocol_ = nullptr;
    WorkspaceManager* workspace_manager_ = nullptr;
    mutable Microsoft::WRL::ComPtr<IVirtualDesktopManager> virtual_desktop_mgr_;
    mutable bool vdm_unavailable_ = false;
    bool in_move_size_ = false;

    EventBus::ScopedSubscription show_desktop_sub_;
    EventBus::ScopedSubscription pinned_changed_sub_;
    EventBus::ScopedSubscription paths_moved_sub_;

    std::vector<core::PinnedAppItem> pinned_items_;
    std::vector<std::string> unpinned_group_order_;
    std::unordered_map<HWND, TrackedWindowInstance> tracked_windows_;
    std::unordered_set<HWND> suppressed_tab_hwnds_;
    std::vector<TaskbarAppGroup> merged_groups_;
    std::unordered_map<HMONITOR, events::OcclusionState> monitor_occlusion_;

    HWND active_hwnd_ = nullptr;
    uint64_t next_window_sequence_ = 1;
    uint64_t next_mru_sequence_ = 1;

    // Show Desktop snapshot stack (ordered from top Z-order to bottom Z-order)
    std::vector<ShowDesktopSnapshotEntry> show_desktop_snapshot_;
    HWND minimize_others_keep_hwnd_ = nullptr;
    std::vector<ShowDesktopSnapshotEntry> minimize_others_snapshot_;
    bool suppress_snapshot_invalidation_ = false;

    GroupsChangedCallback groups_changed_cb_;
    DeferredGroupsRefreshCallback deferred_groups_refresh_cb_;
    bool deferred_groups_refresh_pending_ = false;
    PreMinimizeCallback pre_minimize_cb_;
    WindowSnapshotRetiredCallback snapshot_retired_cb_;
    WindowTitleChangedCallback title_changed_cb_;
};

} // namespace liteshell::modules::taskbar
