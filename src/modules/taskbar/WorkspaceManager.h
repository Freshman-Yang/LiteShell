#pragma once

#include "os/pch.h"
#include "common/WorkspaceRecoveryShm.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace liteshell::modules::taskbar {

class WindowTracker;

struct WorkspaceDescriptor {
    uint32_t id = 1;
    std::wstring name;
    HWND last_active_hwnd = nullptr;
};

class WorkspaceManager {
public:
    // Defensive ceiling against runaway hotkey repeat / snapshot abuse while giving
    // ample headroom beyond typical power-user workflows (backed by scrollable UI).
    static constexpr size_t kMaxWorkspaces = 32;

    using StateChangedCallback = std::function<void()>;
    using BeforeLeaveWorkspaceCallback =
        std::function<void(uint32_t leaving_ws_id, const std::vector<HWND>& visible_hwnds)>;

    WorkspaceManager() = default;
    ~WorkspaceManager() noexcept;

    WorkspaceManager(const WorkspaceManager&) = delete;
    WorkspaceManager& operator=(const WorkspaceManager&) = delete;

    bool Initialize(const ShellHostContext& ctx, WindowTracker* window_tracker);
    void Shutdown(bool keep_hidden_for_polite_restart = false) noexcept;

    void SetStateChangedCallback(StateChangedCallback cb) { state_changed_cb_ = std::move(cb); }
    void SetBeforeLeaveWorkspaceCallback(BeforeLeaveWorkspaceCallback cb) {
        before_leave_cb_ = std::move(cb);
    }

    // ------------------------------------------------------------------------
    // Workspace Lifecycle & Navigation
    // ------------------------------------------------------------------------

    uint32_t CreateWorkspace(bool switch_to = true, bool show_osd = true);
    bool CloseWorkspace(uint32_t workspace_id, bool show_osd = true, bool restore_focus = true);
    bool CloseWorkspacesToRight(uint32_t anchor_workspace_id, bool show_osd = true, bool restore_focus = true);
    bool CloseOtherWorkspaces(uint32_t keep_workspace_id, bool show_osd = true, bool restore_focus = true);
    bool RenameWorkspace(uint32_t workspace_id, std::wstring new_name);
    bool MoveWorkspace(uint32_t workspace_id, int32_t delta);

    bool SwitchToWorkspace(uint32_t target_workspace_id, bool show_osd = true);
    bool SwitchRelative(int32_t delta, bool show_osd = true);

    [[nodiscard]] uint32_t GetActiveWorkspaceId() const noexcept { return active_workspace_id_; }
    [[nodiscard]] size_t GetActiveWorkspaceIndex() const noexcept;
    [[nodiscard]] size_t GetWorkspaceCount() const noexcept { return workspaces_.size(); }
    [[nodiscard]] const std::vector<WorkspaceDescriptor>& GetWorkspaces() const noexcept {
        return workspaces_;
    }
    [[nodiscard]] const WorkspaceDescriptor* FindWorkspace(uint32_t id) const noexcept;
    [[nodiscard]] std::wstring FormatWorkspaceOsdLabel(uint32_t id) const;

    // ------------------------------------------------------------------------
    // Window Assignment, Pinning & Querying
    // ------------------------------------------------------------------------

    uint32_t AssignWindowIfUnassigned(HWND hwnd);
    bool MoveWindowToWorkspace(HWND hwnd, uint32_t target_workspace_id, bool show_osd_if_blocked = true);
    bool TogglePinWindowAllWorkspaces(HWND hwnd);
    bool SetWindowPinnedAllWorkspaces(HWND hwnd, bool pinned);

    [[nodiscard]] uint32_t GetWindowWorkspaceId(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsWindowPinnedAllWorkspaces(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsWindowElevatedSticky(HWND hwnd);
    [[nodiscard]] bool IsWindowVisibleOnWorkspace(HWND hwnd, uint32_t workspace_id) const noexcept;
    [[nodiscard]] bool IsWindowVisibleOnActiveWorkspace(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsWindowParkedHidden(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsWindowRecentlyShown(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsWindowProtectedFromEviction(HWND hwnd) const noexcept;
    void EnsureWindowShownForActivation(HWND hwnd) noexcept;
    [[nodiscard]] std::vector<HWND> GetParkedHiddenHwnds() const;
    [[nodiscard]] std::vector<HWND> GetRecentlyShownHwnds() const;
    [[nodiscard]] bool IsSwitching() const noexcept { return switch_depth_ > 0; }
    [[nodiscard]] size_t CountWindowsOnWorkspace(uint32_t workspace_id) const noexcept;

    // ------------------------------------------------------------------------
    // WindowTracker / Shell Event Hooks
    // ------------------------------------------------------------------------

    void OnWindowDestroyed(HWND hwnd) noexcept;
    bool OnWindowExternallyShownOrActivated(HWND hwnd, bool is_activation);
    void OnUserAppLaunched(
        uint64_t token,
        uint32_t child_pid,
        std::wstring resolved_exe_path,
        std::wstring aumid);
    void NotifyActiveWorkspaceExternalWindowActivity(
        HWND hwnd,
        bool is_newly_tracked) noexcept;
    void CancelSingleInstanceLaunchWatch() noexcept;
    void PruneDeadWindows(bool sync_shm = true) noexcept;

    // ------------------------------------------------------------------------
    // Polite Restart Snapshot & Crash-Safe Recovery
    // ------------------------------------------------------------------------

    bool SaveRestartSnapshot(const std::filesystem::path& path) const;
    bool AdoptRestartSnapshot(const std::filesystem::path& path);
    void RestoreAllHiddenWindowsForShutdown() noexcept;

private:
    static constexpr uint64_t kExternalShowDebounceMs = 800;
    static constexpr uint64_t kRecentShowWindowMs = 1000;
    static constexpr uint64_t kPidCachePruneIntervalMs = 60000;
    static constexpr uint64_t kRestartSnapshotTtlMs = 20000;

    struct ScopedSwitchGuard {
        int& depth;
        explicit ScopedSwitchGuard(int& d) noexcept : depth(d) { ++depth; }
        ~ScopedSwitchGuard() noexcept { --depth; }
        ScopedSwitchGuard(const ScopedSwitchGuard&) = delete;
        ScopedSwitchGuard& operator=(const ScopedSwitchGuard&) = delete;
    };

    [[nodiscard]] std::wstring FormatDefaultWorkspaceName(uint32_t ordinal) const;
    [[nodiscard]] bool IsProcessElevatedCached(DWORD pid);
    [[nodiscard]] HWND ResolveTrackedOwnerRoot(HWND hwnd) const noexcept;
    [[nodiscard]] std::vector<HWND> CollectVisibleOwnedPopups(
        const std::unordered_set<HWND>& root_hwnds) const;

    void HideWindowAndOwned(HWND root_hwnd, const std::vector<HWND>& owned_popups, uint64_t now_tick) noexcept;
    void ShowWindowAndOwned(HWND root_hwnd, bool sync_if_responsive = false) noexcept;
    void SyncUiAccessHelperState() noexcept;
    void ScheduleDeferredNonForegroundAdopt(HWND root) noexcept;
    void SyncRecoverySharedMemory() noexcept;
    void PublishWorkspaceStateChanged(bool show_osd) const;
    bool CloseWorkspacesInto(
        const std::unordered_set<uint32_t>& close_ids,
        uint32_t fallback_id,
        bool show_osd,
        bool restore_focus);

    static bool SetWindowVisibilityAsync(HWND hwnd, bool visible) noexcept;
    static bool SetWindowVisibilitySyncIfResponsive(HWND hwnd, bool visible) noexcept;

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    DWORD self_il_rid_ = SECURITY_MANDATORY_MEDIUM_RID;
    bool self_has_uiaccess_ = false;
    bool last_uiaccess_helper_connected_ = false;
    bool initialized_ = false;
    int switch_depth_ = 0;
    uint64_t last_pid_cache_prune_tick_ = 0;

    std::vector<WorkspaceDescriptor> workspaces_;
    uint32_t active_workspace_id_ = 1;
    uint32_t next_workspace_id_ = 2;

    std::unordered_map<HWND, uint32_t> window_workspace_map_;
    std::unordered_set<HWND> pinned_all_hwnds_;
    std::unordered_set<HWND> elevated_sticky_hwnds_;
    std::unordered_map<HWND, uint64_t> parked_hidden_hwnds_;
    std::unordered_map<HWND, uint64_t> recently_shown_hwnds_;
    std::unordered_map<HWND, std::vector<HWND>> parked_owned_hwnds_;
    std::unordered_map<DWORD, bool> pid_elevated_cache_;

    workspace_recovery::HostWorkspaceRecoveryWriter shm_writer_;
    StateChangedCallback state_changed_cb_;
    BeforeLeaveWorkspaceCallback before_leave_cb_;

    struct DispatchBridge {
        std::mutex mutex;
        std::atomic<bool> alive{true};
        EventBus* bus = nullptr;
        WorkspaceManager* owner = nullptr;
    };

    std::shared_ptr<DispatchBridge> dispatch_bridge_;
    std::unordered_set<HWND> pending_deferred_adopts_;
    uint64_t launch_watch_seq_ = 0;
    uint64_t active_launch_watch_id_ = 0;
    uint32_t launch_watch_active_ws_ = 0;
    HWND launch_watch_baseline_active_hwnd_ = nullptr;
    std::wstring launch_watch_exe_path_;
    std::wstring launch_watch_aumid_;
    std::shared_ptr<std::atomic<bool>> launch_watch_cancel_flag_;
};

} // namespace liteshell::modules::taskbar
