#include "WindowTracker.h"
#include "WorkspaceManager.h"

#include "common/Constants.h"
#include "common/Hash.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/GlobalMemoryGuard.h"
#include "os/system/ProcessLauncher.h"
#include "os/system/UiAccessClient.h"

#include <appmodel.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>
#include <shellapi.h>

namespace liteshell::modules::taskbar {

namespace {

[[nodiscard]] bool EndsWithCaseInsensitive(std::wstring_view str, std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    const std::wstring_view tail = str.substr(str.size() - suffix.size());
    for (size_t i = 0; i < suffix.size(); ++i) {
        wchar_t a = tail[i];
        wchar_t b = suffix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ExtractFileStemOrName(std::wstring_view path) {
    if (path.empty()) {
        return {};
    }
    std::filesystem::path fs_path(path);
    std::wstring stem = fs_path.stem().wstring();
    if (!stem.empty()) {
        return stem;
    }
    return fs_path.filename().wstring();
}

[[nodiscard]] bool IsControlPanelRootTitle(std::wstring_view title) noexcept {
    if (title.empty()) {
        return false;
    }
    if (EqualsCaseInsensitiveAsciiW(title, L"Control Panel") ||
        EqualsCaseInsensitiveAsciiW(title, L"All Control Panel Items") ||
        title == L"控制面板" ||
        title == L"所有控制面板项" ||
        title == L"控制台" ||
        title == L"所有控制台項目") {
        return true;
    }
    static const struct LocalizedControlPanelTitles {
        std::wstring home;
        std::wstring all_items;
    } s_localized = []() {
        LocalizedControlPanelTitles out{};
        auto query_display = [](const wchar_t* parsing_name) -> std::wstring {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (FAILED(::SHCreateItemFromParsingName(parsing_name, nullptr, IID_PPV_ARGS(&item))) ||
                !item) {
                return {};
            }
            PWSTR name_ptr = nullptr;
            std::wstring res;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name_ptr)) &&
                name_ptr != nullptr) {
                res = name_ptr;
                ::CoTaskMemFree(name_ptr);
            }
            return res;
        };
        out.home = query_display(shell_view::kClsidControlPanel);
        out.all_items = query_display(shell_view::kClsidControlPanelIcons);
        return out;
    }();

    auto eq_ci = [](std::wstring_view a, std::wstring_view b) noexcept {
        if (b.empty() || a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (::towlower(a[i]) != ::towlower(b[i])) {
                return false;
            }
        }
        return true;
    };
    return eq_ci(title, s_localized.home) || eq_ci(title, s_localized.all_items);
}

struct ChildCoreWindowSearchContext {
    DWORD host_pid = 0;
    DWORD resolved_child_pid = 0;
    HWND resolved_child_hwnd = nullptr;
};

[[nodiscard]] std::wstring QueryProcessPackageAumid(DWORD pid) {
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return {};
    }
    UINT32 length = 0;
    LONG rc = ::GetApplicationUserModelId(proc, &length, nullptr);
    std::wstring result;
    if (rc == ERROR_INSUFFICIENT_BUFFER && length > 0) {
        std::vector<wchar_t> buf(length, L'\0');
        if (::GetApplicationUserModelId(proc, &length, buf.data()) == ERROR_SUCCESS) {
            result.assign(buf.data());
        }
    }
    ::CloseHandle(proc);
    return result;
}

[[nodiscard]] bool LooksLikePackageAumid(std::wstring_view aumid) noexcept {
    return !aumid.empty() &&
           aumid.find(L'!') != std::wstring_view::npos &&
           aumid.find(L":\\") == std::wstring_view::npos &&
           !aumid.starts_with(L"\\\\");
}

[[nodiscard]] bool IsLocalExeMissingEmbeddedIcon(std::wstring_view exe_path) noexcept {
    if (exe_path.size() < 4 || exe_path[1] != L':' ||
        (exe_path[2] != L'\\' && exe_path[2] != L'/')) {
        return false;
    }
    const wchar_t root[4] = {exe_path[0], L':', L'\\', L'\0'};
    if (::GetDriveTypeW(root) == DRIVE_REMOTE) {
        return false;
    }
    std::wstring path_str(exe_path);
    return ::ExtractIconExW(path_str.c_str(), -1, nullptr, nullptr, 0) == 0;
}

BOOL CALLBACK FindUwpChildCoreWindowProc(HWND child_hwnd, LPARAM lparam) noexcept {
    auto* ctx = reinterpret_cast<ChildCoreWindowSearchContext*>(lparam);
    if (!ctx) {
        return FALSE;
    }

    DWORD child_pid = 0;
    ::GetWindowThreadProcessId(child_hwnd, &child_pid);
    if (child_pid != 0 && child_pid != ctx->host_pid) {
        ctx->resolved_child_pid = child_pid;
        ctx->resolved_child_hwnd = child_hwnd;
        return FALSE; // Found hosted UWP process
    }
    return TRUE;
}

} // namespace

// ============================================================================
// TaskbarAppGroup Helpers
// ============================================================================

const TrackedWindowInstance* TaskbarAppGroup::GetPrimaryInstance() const noexcept {
    if (instances.empty()) {
        return nullptr;
    }

    const TrackedWindowInstance* best = &instances.front();
    for (const auto& inst : instances) {
        if (inst.is_active) {
            return &inst;
        }
        if (inst.last_active_tick_ms > best->last_active_tick_ms) {
            best = &inst;
        }
    }
    return best;
}

HWND TaskbarAppGroup::GetNextMruWindow(HWND current_foreground) const noexcept {
    if (instances.empty()) {
        return nullptr;
    }
    if (instances.size() == 1) {
        return instances.front().hwnd;
    }

    std::vector<const TrackedWindowInstance*> sorted;
    sorted.reserve(instances.size());
    for (const auto& inst : instances) {
        sorted.push_back(&inst);
    }

    std::sort(
        sorted.begin(),
        sorted.end(),
        [](const TrackedWindowInstance* a, const TrackedWindowInstance* b) {
            if (a->last_active_tick_ms != b->last_active_tick_ms) {
                return a->last_active_tick_ms > b->last_active_tick_ms;
            }
            return a->created_sequence < b->created_sequence;
        });

    for (size_t i = 0; i < sorted.size(); ++i) {
        if (sorted[i]->hwnd == current_foreground) {
            return sorted[(i + 1) % sorted.size()]->hwnd;
        }
    }
    return sorted.front()->hwnd;
}

// ============================================================================
// WindowTracker Lifecycle & Initialization
// ============================================================================

WindowTracker::WindowTracker() = default;

WindowTracker::~WindowTracker() noexcept {
    Shutdown();
}

bool WindowTracker::Initialize(
    const ShellHostContext& ctx,
    os::TaskbarListProtocol* taskbar_list_protocol) {
    ctx_ = ctx;
    taskbar_list_protocol_ = taskbar_list_protocol;

    // Never instantiate CLSID_VirtualDesktopManager eagerly at startup or when Explorer is not
    // the active desktop shell (prevents twinui.pcshell.dll load & CLSID_ImmersiveShell DCOM storm).
    virtual_desktop_mgr_.Reset();
    vdm_unavailable_ = false;
    in_move_size_ = false;

    if (ctx_.eventBus) {
        show_desktop_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestShowDesktopToggleEvent>(
            [this](const events::RequestShowDesktopToggleEvent& ev) {
                ExecuteBatchArrange(ev.mode);
            });

        pinned_changed_sub_ = ctx_.eventBus->SubscribeScoped<events::PinnedItemsChangedEvent>(
            [this](const events::PinnedItemsChangedEvent& ev) {
                if (events::HasPinTargetArea(ev.affectedAreasMask, events::PinTargetArea::Taskbar)) {
                    ReloadPinnedItems();
                }
            });

        paths_moved_sub_ = ctx_.eventBus->SubscribeScoped<events::ShellPathsRenamedOrMovedEvent>(
            [this](const events::ShellPathsRenamedOrMovedEvent& ev) {
                if (ev.pairs.empty() || tracked_windows_.empty()) {
                    return;
                }
                auto norm_path = [](std::wstring_view raw) -> std::wstring {
                    std::wstring out = os::FileSystemUtils::StripExtendedLengthPrefix(raw);
                    for (wchar_t& ch : out) {
                        if (ch == L'/') {
                            ch = L'\\';
                        }
                    }
                    while (out.size() > 3 && out.back() == L'\\') {
                        out.pop_back();
                    }
                    return out;
                };
                bool any_updated = false;
                for (auto& [hwnd, inst] : tracked_windows_) {
                    (void)hwnd;
                    if (inst.exe_path.empty()) {
                        continue;
                    }
                    const std::wstring cur = norm_path(inst.exe_path);
                    for (const auto& pair : ev.pairs) {
                        if (pair.old_path.empty() || pair.new_path.empty()) {
                            continue;
                        }
                        const std::wstring old_n = norm_path(pair.old_path);
                        const std::wstring new_n = norm_path(pair.new_path);
                        if (old_n.empty() || new_n.empty() || old_n == new_n) {
                            continue;
                        }
                        if (cur.size() == old_n.size() &&
                            ::CompareStringOrdinal(
                                cur.c_str(), static_cast<int>(cur.size()),
                                old_n.c_str(), static_cast<int>(old_n.size()),
                                TRUE) == CSTR_EQUAL) {
                            inst.exe_path = new_n;
                            any_updated = true;
                            break;
                        }
                        if (pair.is_directory && cur.size() > old_n.size() &&
                            (old_n.back() == L'\\' || cur[old_n.size()] == L'\\') &&
                            ::CompareStringOrdinal(
                                cur.c_str(), static_cast<int>(old_n.size()),
                                old_n.c_str(), static_cast<int>(old_n.size()),
                                TRUE) == CSTR_EQUAL) {
                            inst.exe_path = new_n + cur.substr(old_n.size());
                            any_updated = true;
                            break;
                        }
                    }
                }
                if (any_updated) {
                    RebuildGroups();
                    NotifyGroupsChanged();
                }
            });
    }

    ReloadPinnedItems();
    RefreshAllWindows();
    return true;
}

void WindowTracker::Shutdown() noexcept {
    show_desktop_sub_.Reset();
    pinned_changed_sub_.Reset();
    paths_moved_sub_.Reset();
    virtual_desktop_mgr_.Reset();
    vdm_unavailable_ = false;
    in_move_size_ = false;
    tracked_windows_.clear();
    suppressed_tab_hwnds_.clear();
    merged_groups_.clear();
    pinned_items_.clear();
    unpinned_group_order_.clear();
    monitor_occlusion_.clear();
    show_desktop_snapshot_.clear();
    minimize_others_snapshot_.clear();
    groups_changed_cb_ = nullptr;
    deferred_groups_refresh_cb_ = nullptr;
    deferred_groups_refresh_pending_ = false;
    pre_minimize_cb_ = nullptr;
    snapshot_retired_cb_ = nullptr;
    title_changed_cb_ = nullptr;
    taskbar_list_protocol_ = nullptr;
    workspace_manager_ = nullptr;
    ctx_ = {};
}

void WindowTracker::SetGroupsChangedCallback(GroupsChangedCallback callback) {
    groups_changed_cb_ = std::move(callback);
}

void WindowTracker::SetDeferredGroupsRefreshCallback(DeferredGroupsRefreshCallback callback) {
    deferred_groups_refresh_cb_ = std::move(callback);
}

void WindowTracker::SetPreMinimizeCallback(PreMinimizeCallback callback) {
    pre_minimize_cb_ = std::move(callback);
}

void WindowTracker::SetWindowSnapshotRetiredCallback(WindowSnapshotRetiredCallback callback) {
    snapshot_retired_cb_ = std::move(callback);
}

void WindowTracker::SetWindowTitleChangedCallback(WindowTitleChangedCallback callback) {
    title_changed_cb_ = std::move(callback);
}

void WindowTracker::NotifyPreMinimizeWindow(HWND hwnd) {
    if (pre_minimize_cb_ && hwnd != nullptr) {
        pre_minimize_cb_(hwnd);
    }
}

void WindowTracker::ResetVirtualDesktopManagerState() noexcept {
    virtual_desktop_mgr_.Reset();
    vdm_unavailable_ = false;
}

void WindowTracker::UpdateUnpinnedGroupOrder(
    const std::vector<std::string>& ordered_unpinned_keys) {
    if (ordered_unpinned_keys.empty()) {
        return;
    }
    unpinned_group_order_ = ordered_unpinned_keys;
    RebuildGroups();
    NotifyGroupsChanged();
}

bool WindowTracker::IsWindowOnCurrentDesktop(HWND hwnd) const noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    // Without Explorer running as the active desktop shell, ImmersiveShell virtual desktops do not
    // exist (DWMWA_CLOAKED already filters cloaked windows). Calling IVirtualDesktopManager when
    // Explorer is absent triggers repeated cross-process DCOM activation of headless explorer.exe!
    const HWND shell_wnd = ::GetShellWindow();
    DWORD shell_pid = 0;
    if (shell_wnd != nullptr) {
        ::GetWindowThreadProcessId(shell_wnd, &shell_pid);
    }
    const bool explorer_is_active_shell =
        (shell_wnd != nullptr &&
         shell_pid != 0 &&
         shell_pid != ::GetCurrentProcessId() &&
         ::FindWindowW(L"Progman", nullptr) != nullptr);

    if (!explorer_is_active_shell) {
        if (virtual_desktop_mgr_) {
            virtual_desktop_mgr_.Reset();
        }
        return true;
    }

    if (vdm_unavailable_) {
        return true;
    }

    if (!virtual_desktop_mgr_) {
        const HRESULT create_hr = ::CoCreateInstance(
            CLSID_VirtualDesktopManager,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&virtual_desktop_mgr_));
        if (FAILED(create_hr) || !virtual_desktop_mgr_) {
            virtual_desktop_mgr_.Reset();
            vdm_unavailable_ = true;
            return true;
        }
    }

    BOOL on_current = TRUE;
    const HRESULT hr = virtual_desktop_mgr_->IsWindowOnCurrentVirtualDesktop(hwnd, &on_current);
    if (FAILED(hr)) {
        // Latch failure immediately so failed DCOM calls are never retried on subsequent window events
        virtual_desktop_mgr_.Reset();
        vdm_unavailable_ = true;
        return true;
    }
    return on_current != FALSE;
}

HWND WindowTracker::ResolveEffectiveActiveWindow(HWND fg_hwnd) const noexcept {
    if (fg_hwnd == nullptr || !::IsWindow(fg_hwnd)) {
        return nullptr;
    }
    if (tracked_windows_.find(fg_hwnd) != tracked_windows_.end()) {
        return fg_hwnd;
    }
    HWND cur = fg_hwnd;
    for (int depth = 0; depth < 8 && cur != nullptr; ++depth) {
        cur = ::GetWindow(cur, GW_OWNER);
        if (cur != nullptr && tracked_windows_.find(cur) != tracked_windows_.end()) {
            return cur;
        }
    }
    return fg_hwnd;
}

// ============================================================================
// Full Rescan & Pinned Items Synchronization
// ============================================================================

void WindowTracker::ReloadPinnedItems() {
    if (ctx_.pinnedMgr) {
        pinned_items_ = ctx_.pinnedMgr->GetTaskbarItems();
    } else if (ctx_.configCenter) {
        pinned_items_ = ctx_.configCenter->GetPinnedConfig().taskbar_items;
    } else {
        pinned_items_.clear();
    }

    RebuildGroups();
    NotifyGroupsChanged();
}

void WindowTracker::RefreshForWorkspaceChange() {
    active_hwnd_ = ResolveEffectiveActiveWindow(::GetForegroundWindow());
    for (auto& [hwnd, inst] : tracked_windows_) {
        inst.is_active = (hwnd == active_hwnd_);
    }
    RebuildGroups();
    UpdateMonitorAssignmentsAndOcclusion();
    NotifyGroupsChanged();
}

void WindowTracker::RefreshAllWindows() {
    std::erase_if(suppressed_tab_hwnds_, [](HWND h) noexcept {
        return h == nullptr || !::IsWindow(h);
    });

    if (workspace_manager_ != nullptr) {
        workspace_manager_->PruneDeadWindows();
    }

    const std::vector<HWND> raw_eligible = os::ShellHooks::EnumerateTaskbarWindows();
    std::vector<HWND> eligible_hwnds;
    eligible_hwnds.reserve(raw_eligible.size());
    for (HWND hwnd : raw_eligible) {
        if (suppressed_tab_hwnds_.find(hwnd) == suppressed_tab_hwnds_.end() &&
            IsWindowOnCurrentDesktop(hwnd)) {
            eligible_hwnds.push_back(hwnd);
        }
    }
    std::unordered_set<HWND> alive_set(eligible_hwnds.begin(), eligible_hwnds.end());

    // Keep windows parked on inactive workspaces (or recently issued async SWP_SHOWWINDOW)
    // alive in tracked_windows_ so switching preserves MRU, icons, ITaskbarList3 state,
    // and pinned-workspace metadata across async Win32k visibility transitions.
    std::vector<HWND> adopted_parked_hwnds;
    if (workspace_manager_ != nullptr) {
        adopted_parked_hwnds = workspace_manager_->GetParkedHiddenHwnds();
        for (HWND parked_hwnd : adopted_parked_hwnds) {
            if (parked_hwnd != nullptr && ::IsWindow(parked_hwnd)) {
                alive_set.insert(parked_hwnd);
            }
        }
        for (HWND recent_hwnd : workspace_manager_->GetRecentlyShownHwnds()) {
            if (recent_hwnd != nullptr && ::IsWindow(recent_hwnd)) {
                alive_set.insert(recent_hwnd);
            }
        }
    }

    for (auto it = tracked_windows_.begin(); it != tracked_windows_.end();) {
        if (alive_set.find(it->first) == alive_set.end()) {
            const HWND dead_hwnd = it->first;
            if (workspace_manager_ != nullptr) {
                workspace_manager_->OnWindowDestroyed(dead_hwnd);
            }
            if (taskbar_list_protocol_) {
                taskbar_list_protocol_->RemoveWindow(dead_hwnd);
            }
            it = tracked_windows_.erase(it);
            if (snapshot_retired_cb_) {
                snapshot_retired_cb_(dead_hwnd);
            }
        } else {
            ++it;
        }
    }

    for (HWND hwnd : eligible_hwnds) {
        const bool is_new = (tracked_windows_.find(hwnd) == tracked_windows_.end());
        UpsertTrackedWindow(hwnd, is_new);
    }

    // Populate metadata for any parked windows adopted across a polite restart
    for (HWND parked_hwnd : adopted_parked_hwnds) {
        if (parked_hwnd != nullptr && ::IsWindow(parked_hwnd) && !::IsWindowVisible(parked_hwnd) &&
            tracked_windows_.find(parked_hwnd) == tracked_windows_.end()) {
            UpsertTrackedWindow(parked_hwnd, true, nullptr, true /* allow_parked_hidden */);
        }
    }

    // Seed initial MRU sequence for newly discovered windows using Win32 Z-order
    // (eligible_hwnds is front-to-back): minimized windows first, then non-minimized
    // windows from back to front so topmost normal windows get higher mru_sequence.
    for (auto it = eligible_hwnds.rbegin(); it != eligible_hwnds.rend(); ++it) {
        auto found = tracked_windows_.find(*it);
        if (found != tracked_windows_.end() && found->second.mru_sequence == 0 &&
            found->second.is_minimized) {
            found->second.mru_sequence = next_mru_sequence_++;
        }
    }
    for (auto it = eligible_hwnds.rbegin(); it != eligible_hwnds.rend(); ++it) {
        auto found = tracked_windows_.find(*it);
        if (found != tracked_windows_.end() && found->second.mru_sequence == 0 &&
            !found->second.is_minimized) {
            found->second.mru_sequence = next_mru_sequence_++;
        }
    }

    active_hwnd_ = ResolveEffectiveActiveWindow(::GetForegroundWindow());

    for (auto& [hwnd, inst] : tracked_windows_) {
        inst.is_active = (hwnd == active_hwnd_);
        if (inst.is_active) {
            inst.last_active_tick_ms = ::GetTickCount64();
            inst.mru_sequence = next_mru_sequence_++;
            inst.is_flashing = false;
        }
    }

    RebuildGroups();
    UpdateMonitorAssignmentsAndOcclusion();
    NotifyGroupsChanged();
}

// ============================================================================
// Incremental ShellHooks & ITaskbarList3/4 Event Handling
// ============================================================================

void WindowTracker::HandleShellWindowEvent(const os::ShellWindowEvent& event) {
    const HWND hwnd = event.hwnd;

    switch (event.type) {
        case os::ShellWindowEventType::WindowCreated:
        case os::ShellWindowEventType::WindowShown:
        case os::ShellWindowEventType::WindowUncloaked: {
            if (hwnd != nullptr) {
                if (workspace_manager_ != nullptr &&
                    event.type != os::ShellWindowEventType::WindowCreated &&
                    workspace_manager_->OnWindowExternallyShownOrActivated(hwnd, false)) {
                    break;
                }
                if (event.type == os::ShellWindowEventType::WindowCreated &&
                    !os::ShellHooks::IsTaskListDeleted(hwnd)) {
                    suppressed_tab_hwnds_.erase(hwnd);
                }
                if (suppressed_tab_hwnds_.find(hwnd) == suppressed_tab_hwnds_.end() &&
                    os::ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
                    const bool is_new = (tracked_windows_.find(hwnd) == tracked_windows_.end());
                    if (UpsertTrackedWindow(hwnd, is_new)) {
                        if (workspace_manager_ != nullptr &&
                            workspace_manager_->GetWindowWorkspaceId(hwnd) ==
                                workspace_manager_->GetActiveWorkspaceId()) {
                            workspace_manager_->NotifyActiveWorkspaceExternalWindowActivity(hwnd, is_new);
                        }
                        InvalidateShowDesktopSnapshotIfBroken(hwnd);
                        RebuildGroups();
                        UpdateMonitorAssignmentsAndOcclusion();
                        NotifyGroupsChanged();
                    }
                }
            }
            break;
        }

        case os::ShellWindowEventType::WindowDestroyed:
        case os::ShellWindowEventType::WindowHidden:
        case os::ShellWindowEventType::WindowCloaked: {
            if (hwnd != nullptr) {
                if (workspace_manager_ != nullptr &&
                    workspace_manager_->IsWindowProtectedFromEviction(hwnd) &&
                    ::IsWindow(hwnd)) {
                    // Intentionally parked on an inactive workspace or awaiting async SWP_SHOWWINDOW:
                    // HSHELL_WINDOWDESTROYED, EVENT_OBJECT_HIDE, and EVENT_OBJECT_CLOAKED fire while
                    // ::IsWindow(hwnd) stays TRUE. Real destruction arrives with ::IsWindow == FALSE.
                    break;
                }
                if (event.type == os::ShellWindowEventType::WindowDestroyed) {
                    if (workspace_manager_ != nullptr) {
                        workspace_manager_->OnWindowDestroyed(hwnd);
                    }
                    if (!::IsWindow(hwnd)) {
                        suppressed_tab_hwnds_.erase(hwnd);
                    }
                } else {
                    if (suppressed_tab_hwnds_.find(hwnd) == suppressed_tab_hwnds_.end() &&
                        os::ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
                        break;
                    }
                }
                if (RemoveTrackedWindow(hwnd)) {
                    RebuildGroups();
                    UpdateMonitorAssignmentsAndOcclusion();
                    NotifyGroupsChanged();
                } else {
                    // An untracked fullscreen popup (e.g. owned borderless video/overlay) hiding
                    // or closing on a non-foreground monitor still needs occlusion re-probing.
                    const bool needs_reprobe =
                        ::IsWindow(hwnd)
                            ? IsMonitorCurrentlyFullscreen(
                                  ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL))
                            : HasAnyFullscreenMonitor();
                    if (needs_reprobe) {
                        UpdateMonitorAssignmentsAndOcclusion();
                    }
                }
            }
            break;
        }

        case os::ShellWindowEventType::WindowActivated: {
            bool changed = false;
            const uint64_t now_tick = ::GetTickCount64();

            if (hwnd != nullptr && workspace_manager_ != nullptr) {
                if (workspace_manager_->OnWindowExternallyShownOrActivated(hwnd, true)) {
                    changed = true;
                }
            }

            if (hwnd != nullptr && os::ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
                const bool is_new = (tracked_windows_.find(hwnd) == tracked_windows_.end());
                if (UpsertTrackedWindow(hwnd, is_new)) {
                    InvalidateShowDesktopSnapshotIfBroken(hwnd);
                    changed = true;
                }
                if (workspace_manager_ != nullptr &&
                    workspace_manager_->GetWindowWorkspaceId(hwnd) ==
                        workspace_manager_->GetActiveWorkspaceId()) {
                    workspace_manager_->NotifyActiveWorkspaceExternalWindowActivity(hwnd, is_new);
                }
            }

            const HWND actual_fg = ::GetForegroundWindow();
            HWND effective_fg = hwnd;
            if (hwnd != nullptr && actual_fg != nullptr && ::IsWindow(actual_fg) &&
                actual_fg != hwnd &&
                (!::IsWindow(hwnd) || !::IsWindowVisible(hwnd) ||
                 (tracked_windows_.find(hwnd) == tracked_windows_.end() &&
                  !os::ShellHooks::IsEligibleTaskbarWindow(hwnd)))) {
                effective_fg = actual_fg;
            }
            active_hwnd_ = ResolveEffectiveActiveWindow(effective_fg);

            for (auto& [tracked_hwnd, inst] : tracked_windows_) {
                const bool now_active = (tracked_hwnd == active_hwnd_);
                if (inst.is_active != now_active) {
                    inst.is_active = now_active;
                    changed = true;
                }
                if (now_active) {
                    inst.last_active_tick_ms = now_tick;
                    inst.mru_sequence = next_mru_sequence_++;
                    if (inst.is_flashing) {
                        inst.is_flashing = false;
                        changed = true;
                    }
                }
            }

            UpdateMonitorAssignmentsAndOcclusion();
            if (changed) {
                RebuildGroups();
                NotifyGroupsChanged();
            }
            break;
        }

        case os::ShellWindowEventType::WindowRedraw: {
            if (hwnd != nullptr) {
                if (workspace_manager_ != nullptr &&
                    workspace_manager_->IsWindowProtectedFromEviction(hwnd) &&
                    ::IsWindow(hwnd)) {
                    break;
                }
                if (suppressed_tab_hwnds_.find(hwnd) == suppressed_tab_hwnds_.end() &&
                    os::ShellHooks::IsEligibleTaskbarWindow(hwnd) &&
                    IsWindowOnCurrentDesktop(hwnd)) {
                    const bool is_new = (tracked_windows_.find(hwnd) == tracked_windows_.end());
                    bool visual_changed = false;
                    if (UpsertTrackedWindow(hwnd, is_new, &visual_changed)) {
                        if (is_new || visual_changed) {
                            RebuildGroups();
                            NotifyGroupsChanged();
                        }
                    } else if (RemoveTrackedWindow(hwnd)) {
                        RebuildGroups();
                        NotifyGroupsChanged();
                    }
                } else if (RemoveTrackedWindow(hwnd)) {
                    RebuildGroups();
                    NotifyGroupsChanged();
                }
            }
            break;
        }

        case os::ShellWindowEventType::WindowTitleChanged: {
            if (hwnd != nullptr) {
                UpdateTrackedWindowTitleInPlace(hwnd);
            }
            break;
        }

        case os::ShellWindowEventType::WindowMoveSizeStart: {
            in_move_size_ = true;
            break;
        }

        case os::ShellWindowEventType::WindowMoveSizeEnd: {
            in_move_size_ = false;
            if (hwnd != nullptr) {
                auto it = tracked_windows_.find(hwnd);
                if (it != tracked_windows_.end()) {
                    const HMONITOR old_mon = it->second.monitor;
                    const bool old_min = it->second.is_minimized;
                    const bool old_max = it->second.is_maximized;
                    it->second.monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    it->second.is_minimized = (::IsIconic(hwnd) != FALSE);
                    it->second.is_maximized = (::IsZoomed(hwnd) != FALSE);
                    if (it->second.monitor != old_mon ||
                        it->second.is_minimized != old_min ||
                        it->second.is_maximized != old_max) {
                        RebuildGroups();
                        NotifyGroupsChanged();
                    }
                }
            }
            UpdateMonitorAssignmentsAndOcclusion();
            break;
        }

        case os::ShellWindowEventType::WindowFlash: {
            if (hwnd != nullptr) {
                auto it = tracked_windows_.find(hwnd);
                if (it != tracked_windows_.end()) {
                    const bool new_flash = event.is_flashing && !it->second.is_active;
                    if (it->second.is_flashing != new_flash) {
                        it->second.is_flashing = new_flash;
                        RebuildGroups();
                        NotifyGroupsChanged();
                    }
                }
            }
            break;
        }

        case os::ShellWindowEventType::WindowMinimizeStart:
        case os::ShellWindowEventType::WindowMinimizeEnd:
        case os::ShellWindowEventType::WindowLocationChanged:
        case os::ShellWindowEventType::MonitorChanged: {
            if (hwnd != nullptr) {
                auto it = tracked_windows_.find(hwnd);
                if (it != tracked_windows_.end()) {
                    const HMONITOR old_mon = it->second.monitor;
                    const bool old_min = it->second.is_minimized;
                    const bool old_max = it->second.is_maximized;

                    it->second.monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    it->second.is_minimized = (::IsIconic(hwnd) != FALSE);
                    it->second.is_maximized = (::IsZoomed(hwnd) != FALSE);

                    const bool state_changed =
                        (it->second.monitor != old_mon ||
                         it->second.is_minimized != old_min ||
                         it->second.is_maximized != old_max);
                    const bool restored_from_minimize =
                        (event.type == os::ShellWindowEventType::WindowMinimizeEnd &&
                         !it->second.is_minimized);

                    if (restored_from_minimize) {
                        InvalidateShowDesktopSnapshotIfBroken(hwnd);
                        if (workspace_manager_ != nullptr &&
                            workspace_manager_->OnWindowExternallyShownOrActivated(hwnd, false)) {
                            break;
                        }
                    }

                    if (state_changed) {
                        RebuildGroups();
                        if (!in_move_size_ ||
                            event.type != os::ShellWindowEventType::WindowLocationChanged) {
                            UpdateMonitorAssignmentsAndOcclusion();
                        }
                        NotifyGroupsChanged();
                    } else if (event.type == os::ShellWindowEventType::WindowLocationChanged &&
                               !in_move_size_ &&
                               (hwnd == active_hwnd_ ||
                                hwnd == ::GetForegroundWindow() ||
                                IsMonitorCurrentlyFullscreen(it->second.monitor))) {
                        UpdateMonitorAssignmentsAndOcclusion();
                    }
                } else if (event.type == os::ShellWindowEventType::WindowLocationChanged &&
                           !in_move_size_ &&
                           (hwnd == ::GetForegroundWindow() ||
                            IsMonitorCurrentlyFullscreen(
                                ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL)))) {
                    UpdateMonitorAssignmentsAndOcclusion();
                }
            } else if (event.type == os::ShellWindowEventType::MonitorChanged) {
                UpdateMonitorAssignmentsAndOcclusion();
                RebuildGroups();
                NotifyGroupsChanged();
            }
            break;
        }

        default:
            break;
    }
}

void WindowTracker::HandleTaskbarListEvent(const os::TaskbarListEvent& event) {
    if (event.hwnd == nullptr) {
        return;
    }

    if (event.command == os::TaskbarListCommand::UnregisterTab) {
        suppressed_tab_hwnds_.insert(event.hwnd);
        bool changed = RemoveTrackedWindow(event.hwnd);
        for (auto& [tracked_hwnd, inst] : tracked_windows_) {
            (void)tracked_hwnd;
            if (inst.thumb_bar_target_hwnd == event.hwnd ||
                inst.thumbnail_proxy_hwnd == event.hwnd) {
                SyncWindowProgressState(inst);
                changed = true;
            }
        }
        if (changed) {
            RebuildGroups();
            UpdateMonitorAssignmentsAndOcclusion();
            NotifyGroupsChanged();
        }
        return;
    }

    if (event.command == os::TaskbarListCommand::RegisterTab) {
        suppressed_tab_hwnds_.erase(event.hwnd);
    }

    if (suppressed_tab_hwnds_.find(event.hwnd) != suppressed_tab_hwnds_.end()) {
        return;
    }

    bool newly_inserted = false;
    auto it = tracked_windows_.find(event.hwnd);
    if (it == tracked_windows_.end()) {
        if (os::ShellHooks::IsEligibleTaskbarWindow(event.hwnd)) {
            if (!UpsertTrackedWindow(event.hwnd, true)) {
                return;
            }
            it = tracked_windows_.find(event.hwnd);
            if (it == tracked_windows_.end()) {
                return;
            }
            newly_inserted = true;
        } else {
            // Hidden/owned ITaskbarList3::RegisterTab proxy windows (e.g. NetEase Cloud Music's
            // thumbnail tab proxy) are intentionally ineligible as standalone taskbar buttons;
            // route their ThumbBar / tooltip updates to their owning tracked main window instead.
            const bool is_proxy_thumb_event =
                (event.command == os::TaskbarListCommand::RegisterTab ||
                 event.command == os::TaskbarListCommand::SetTabActive ||
                 event.command == os::TaskbarListCommand::SetTabProperties ||
                 event.command == os::TaskbarListCommand::ThumbBarAddButtons ||
                 event.command == os::TaskbarListCommand::ThumbBarUpdateButtons ||
                 event.command == os::TaskbarListCommand::ThumbBarSetImageList ||
                 event.command == os::TaskbarListCommand::SetThumbnailTooltip ||
                 event.command == os::TaskbarListCommand::SetThumbnailClip);
            if (!is_proxy_thumb_event) {
                return;
            }

            auto resolve_owner_tracked = [&]() -> decltype(tracked_windows_.end()) {
                if ((event.command == os::TaskbarListCommand::RegisterTab ||
                     event.command == os::TaskbarListCommand::SetTabActive) &&
                    event.related_hwnd != nullptr) {
                    if (auto rel_it = tracked_windows_.find(event.related_hwnd);
                        rel_it != tracked_windows_.end()) {
                        return rel_it;
                    }
                }
                if (taskbar_list_protocol_) {
                    if (const auto* st = taskbar_list_protocol_->GetWindowState(event.hwnd);
                        st != nullptr && st->parent_mdi_hwnd != nullptr) {
                        if (auto mdi_it = tracked_windows_.find(st->parent_mdi_hwnd);
                            mdi_it != tracked_windows_.end()) {
                            return mdi_it;
                        }
                    }
                }
                if (HWND owner = ::GetWindow(event.hwnd, GW_OWNER); owner != nullptr) {
                    if (auto own_it = tracked_windows_.find(owner);
                        own_it != tracked_windows_.end()) {
                        return own_it;
                    }
                }
                for (auto wit = tracked_windows_.begin(); wit != tracked_windows_.end(); ++wit) {
                    if (wit->second.thumb_bar_target_hwnd == event.hwnd ||
                        wit->second.thumbnail_proxy_hwnd == event.hwnd) {
                        return wit;
                    }
                }
                if (event.command != os::TaskbarListCommand::RegisterTab) {
                    DWORD ev_pid = 0;
                    (void)::GetWindowThreadProcessId(event.hwnd, &ev_pid);
                    if (ev_pid != 0) {
                        auto match = tracked_windows_.end();
                        size_t pid_matches = 0;
                        for (auto wit = tracked_windows_.begin();
                             wit != tracked_windows_.end(); ++wit) {
                            if (wit->second.process_id == ev_pid) {
                                match = wit;
                                ++pid_matches;
                            }
                        }
                        if (pid_matches == 1) {
                            return match;
                        }
                    }
                }
                return tracked_windows_.end();
            };

            it = resolve_owner_tracked();
            if (it == tracked_windows_.end()) {
                return;
            }
        }
    }

    SyncWindowProgressState(it->second);

    const bool can_coalesce =
        !newly_inserted &&
        deferred_groups_refresh_cb_ &&
        (event.command == os::TaskbarListCommand::SetProgressValue ||
         event.command == os::TaskbarListCommand::SetProgressState ||
         event.command == os::TaskbarListCommand::SetThumbnailTooltip ||
         event.command == os::TaskbarListCommand::SetThumbnailClip ||
         event.command == os::TaskbarListCommand::SetTabProperties ||
         event.command == os::TaskbarListCommand::SetTabActive ||
         event.command == os::TaskbarListCommand::ThumbBarAddButtons ||
         event.command == os::TaskbarListCommand::ThumbBarUpdateButtons ||
         event.command == os::TaskbarListCommand::ThumbBarSetImageList);

    if (can_coalesce) {
        if (!deferred_groups_refresh_pending_) {
            deferred_groups_refresh_pending_ = true;
            deferred_groups_refresh_cb_();
        }
        return;
    }

    RebuildGroups();
    NotifyGroupsChanged();
}

void WindowTracker::FlushDeferredGroupsRefresh() {
    if (!deferred_groups_refresh_pending_) {
        return;
    }
    deferred_groups_refresh_pending_ = false;
    RebuildGroups();
    NotifyGroupsChanged();
}

// ============================================================================
// Window Upsert, Removal & Group Rebuilding
// ============================================================================

bool WindowTracker::UpsertTrackedWindow(
    HWND hwnd,
    bool is_new_creation,
    bool* out_visual_changed,
    bool allow_parked_hidden) {
    if (out_visual_changed) {
        *out_visual_changed = false;
    }
    if (hwnd == nullptr || !::IsWindow(hwnd) ||
        suppressed_tab_hwnds_.find(hwnd) != suppressed_tab_hwnds_.end() ||
        (!allow_parked_hidden && !os::ShellHooks::IsEligibleTaskbarWindow(hwnd)) ||
        !IsWindowOnCurrentDesktop(hwnd)) {
        return false;
    }

    auto& inst = tracked_windows_[hwnd];
    inst.hwnd = hwnd;

    const uint64_t now_ms = ::GetTickCount64();
    bool visual_changed = is_new_creation || (inst.created_sequence == 0);

    if (is_new_creation || inst.created_sequence == 0) {
        inst.created_sequence = next_window_sequence_++;
        inst.last_active_tick_ms = now_ms;
    }

    if (inst.process_id == 0) {
        ::GetWindowThreadProcessId(hwnd, &inst.process_id);
    }

    if (inst.class_name.empty()) {
        inst.class_name = QueryWindowClassNameSafe(hwnd);
    }

    // Filter out system TextInputHost / XAML islands that might briefly appear uncloaked
    if (inst.exe_path.empty()) {
        inst.exe_path = QueryProcessImagePath(inst.process_id, hwnd);
    }
    if (EndsWithCaseInsensitive(inst.exe_path, L"\\textinputhost.exe") ||
        EndsWithCaseInsensitive(inst.exe_path, L"\\searchhost.exe") ||
        EndsWithCaseInsensitive(inst.exe_path, L"\\shellexperiencehost.exe") ||
        EndsWithCaseInsensitive(inst.exe_path, L"\\startmenuexperiencehost.exe")) {
        tracked_windows_.erase(hwnd);
        if (workspace_manager_ != nullptr) {
            workspace_manager_->OnWindowDestroyed(hwnd);
        }
        return false;
    }

    if (inst.aumid.empty() || inst.class_name == L"CabinetWClass") {
        std::wstring next_aumid = QueryWindowAumid(hwnd, inst.process_id);
        if (next_aumid != inst.aumid) {
            if (inst.class_name == L"CabinetWClass" && !IsControlPanelAumid(inst.aumid) &&
                inst.runtime_icon_bitmap.IsValid() && inst.pre_aumid_icon_hash == 0) {
                inst.pre_aumid_icon_hash = inst.runtime_icon_bitmap.pixel_hash;
            }
            inst.aumid = std::move(next_aumid);
            inst.initial_icon_hash = 0;
            inst.runtime_icon_changed = false;
            inst.last_hicon_handle = nullptr;
            visual_changed = true;
        }
    }

    if (is_new_creation) {
        inst.is_packaged_app = !QueryProcessPackageAumid(inst.process_id).empty();
    }

    const bool prev_is_uwp = inst.is_uwp;
    const bool is_uwp_host =
        (inst.class_name == L"ApplicationFrameWindow" ||
         inst.class_name == L"Windows.UI.Core.CoreWindow" ||
         EndsWithCaseInsensitive(inst.exe_path, L"\\applicationframehost.exe"));
    inst.is_uwp = is_uwp_host || (inst.is_packaged_app && LooksLikePackageAumid(inst.aumid));
    if (inst.is_uwp != prev_is_uwp) {
        visual_changed = true;
    }
    if (is_new_creation && !inst.is_uwp && !inst.is_packaged_app &&
        !IsControlPanelAumid(inst.aumid) && inst.aumid != kFileManagerAumid &&
        inst.aumid != kSettingsAumid) {
        inst.exe_missing_embedded_icon = IsLocalExeMissingEmbeddedIcon(inst.exe_path);
    }

    std::wstring next_title = QueryWindowTitleKernelFast(hwnd);
    if (next_title.empty()) {
        next_title = is_new_creation ? QueryWindowTitleSafe(hwnd) : inst.title;
    }

    // Reject orphan embedded WebView2 helper top-level windows lacking explicit app identity, title, and icon
    if (EndsWithCaseInsensitive(inst.exe_path, L"\\msedgewebview2.exe") &&
        inst.aumid.empty() &&
        (::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_APPWINDOW) == 0) {
        const bool title_empty =
            (!is_new_creation && next_title == inst.title)
                ? QueryWindowTitleSafe(hwnd).empty()
                : next_title.empty();
        if (title_empty && QueryWindowHIconHandle(hwnd) == nullptr) {
            tracked_windows_.erase(hwnd);
            if (workspace_manager_ != nullptr) {
                workspace_manager_->OnWindowDestroyed(hwnd);
            }
            return false;
        }
    }

    if (workspace_manager_ != nullptr) {
        (void)workspace_manager_->AssignWindowIfUnassigned(hwnd);
    }

    if (next_title.empty()) {
        if (IsControlPanelAumid(inst.aumid)) {
            next_title = TrZhEn(L"控制面板", L"Control Panel");
        } else if (!inst.exe_path.empty()) {
            next_title = ExtractFileStemOrName(inst.exe_path);
        }
    }
    inst.title = std::move(next_title);

    const HMONITOR next_mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const bool next_min = (::IsIconic(hwnd) != FALSE);
    const bool next_max = (::IsZoomed(hwnd) != FALSE);
    const bool next_active = (hwnd == ResolveEffectiveActiveWindow(::GetForegroundWindow()));
    const bool was_minimized = inst.is_minimized;
    if (inst.monitor != next_mon ||
        inst.is_minimized != next_min ||
        inst.is_maximized != next_max ||
        inst.is_active != next_active) {
        visual_changed = true;
    }
    inst.monitor = next_mon;
    inst.is_minimized = next_min;
    inst.is_maximized = next_max;
    inst.is_active = next_active;
    (void)was_minimized;

    // Cache HICON handle and debounce pixel extraction to avoid GetDIBits churn on HSHELL_REDRAW
    const bool is_cabinet_window = (inst.class_name == L"CabinetWClass");
    const bool is_control_panel_window = IsControlPanelAumid(inst.aumid);
    const bool should_probe_icon =
        is_new_creation ||
        is_cabinet_window ||
        !inst.runtime_icon_bitmap.IsValid() ||
        (now_ms - inst.last_icon_query_tick_ms >= 500);
    if (should_probe_icon) {
        inst.last_icon_query_tick_ms = now_ms;
        const HICON current_hicon = QueryWindowHIconHandle(hwnd);
        if (current_hicon != nullptr &&
            (current_hicon != inst.last_hicon_handle || !inst.runtime_icon_bitmap.IsValid())) {
            inst.last_hicon_handle = current_hicon;
            os::DecodedIconBitmap queried_icon =
                os::TrayProtocolParser::ExtractIconBgraPixels(current_hicon);
            if (queried_icon.IsValid()) {
                const uint64_t prev_hash = inst.runtime_icon_bitmap.pixel_hash;
                if (!is_control_panel_window) {
                    if (is_cabinet_window && inst.pre_aumid_icon_hash == 0) {
                        inst.pre_aumid_icon_hash = queried_icon.pixel_hash;
                    }
                    if (inst.initial_icon_hash == 0) {
                        inst.initial_icon_hash = queried_icon.pixel_hash;
                        inst.runtime_icon_changed = false;
                    } else {
                        inst.runtime_icon_changed =
                            (queried_icon.pixel_hash != inst.initial_icon_hash);
                    }
                }
                if (queried_icon.pixel_hash != prev_hash) {
                    visual_changed = true;
                }
                inst.runtime_icon_bitmap = std::move(queried_icon);
            }
        }

        if (is_control_panel_window && inst.runtime_icon_bitmap.IsValid()) {
            const bool prev_changed = inst.runtime_icon_changed;
            const HICON class_hicon =
                reinterpret_cast<HICON>(::GetClassLongPtrW(hwnd, GCLP_HICON));
            const HICON class_hiconsm =
                reinterpret_cast<HICON>(::GetClassLongPtrW(hwnd, GCLP_HICONSM));
            const bool is_class_default_icon =
                (inst.last_hicon_handle == nullptr) ||
                (inst.last_hicon_handle == class_hicon) ||
                (inst.last_hicon_handle == class_hiconsm);
            const uint64_t cur_hash = inst.runtime_icon_bitmap.pixel_hash;
            const bool is_pre_aumid_folder_icon =
                (inst.pre_aumid_icon_hash != 0 && cur_hash == inst.pre_aumid_icon_hash);

            if (IsControlPanelRootTitle(inst.title)) {
                if (!is_class_default_icon && !is_pre_aumid_folder_icon) {
                    inst.initial_icon_hash = cur_hash;
                }
                inst.runtime_icon_changed = false;
            } else if (is_class_default_icon || is_pre_aumid_folder_icon) {
                inst.runtime_icon_changed = false;
            } else if (inst.initial_icon_hash != 0) {
                inst.runtime_icon_changed = (cur_hash != inst.initial_icon_hash);
            } else {
                inst.runtime_icon_changed = true;
            }

            if (inst.runtime_icon_changed != prev_changed) {
                visual_changed = true;
            }
        }
    }

    const std::string next_group_key = ComputeGroupKey(inst.aumid, inst.exe_path, hwnd);
    if (inst.group_key != next_group_key) {
        inst.group_key = next_group_key;
        visual_changed = true;
    }

    const os::TaskbarProgressState prev_prog_state = inst.progress_state;
    const float prev_prog_ratio = inst.progress_ratio;
    const uint64_t prev_overlay_hash = inst.overlay_bitmap.pixel_hash;
    const uint64_t prev_thumb_bar_rev = inst.thumb_bar_revision;
    SyncWindowProgressState(inst);
    if (inst.progress_state != prev_prog_state ||
        std::abs(inst.progress_ratio - prev_prog_ratio) > 0.001f ||
        inst.overlay_bitmap.pixel_hash != prev_overlay_hash ||
        inst.thumb_bar_revision != prev_thumb_bar_rev) {
        visual_changed = true;
    }

    if (!inst.notified_button_created) {
        inst.notified_button_created = true;
        os::ShellHooks::NotifyTaskbarButtonCreated(hwnd);
    }

    if (out_visual_changed) {
        *out_visual_changed = visual_changed;
    }
    return true;
}

void WindowTracker::UpdateTrackedWindowTitleInPlace(HWND hwnd) noexcept {
    auto it = tracked_windows_.find(hwnd);
    if (it == tracked_windows_.end() || !::IsWindow(hwnd)) {
        return;
    }

    if (it->second.class_name == L"CabinetWClass") {
        try {
            std::wstring probe_title = QueryWindowTitleKernelFast(hwnd);
            if (probe_title.empty() && !it->second.exe_path.empty()) {
                probe_title = ExtractFileStemOrName(it->second.exe_path);
            }
            const std::wstring new_aumid = QueryWindowAumid(hwnd, it->second.process_id);
            const HICON new_hicon = QueryWindowHIconHandle(hwnd);
            const bool aumid_changed = (new_aumid != it->second.aumid);
            const bool cp_state_changed =
                IsControlPanelAumid(new_aumid) &&
                ((new_hicon != nullptr && new_hicon != it->second.last_hicon_handle) ||
                 (IsControlPanelRootTitle(probe_title) != IsControlPanelRootTitle(it->second.title)));
            if (aumid_changed || cp_state_changed) {
                bool vc = false;
                UpsertTrackedWindow(hwnd, false, &vc);
                RebuildGroups();
                NotifyGroupsChanged();
                return;
            }
        } catch (...) {
            return;
        }
    }

    std::wstring new_title = QueryWindowTitleKernelFast(hwnd);
    if (new_title.empty() && !it->second.exe_path.empty()) {
        new_title = ExtractFileStemOrName(it->second.exe_path);
    }
    if (new_title.empty() || new_title == it->second.title) {
        return;
    }

    it->second.title = new_title;
    const std::string group_key = it->second.group_key;

    // Update cached group instance titles in-place with ZERO RebuildGroups() and ZERO taskbar repaints
    for (auto& group : merged_groups_) {
        for (auto& inst : group.instances) {
            if (inst.hwnd == hwnd) {
                inst.title = new_title;
                if (!group.is_pinned && inst.is_active) {
                    group.display_name = new_title;
                }
            }
        }
    }

    if (title_changed_cb_) {
        title_changed_cb_(hwnd, group_key, new_title);
    }
}

bool WindowTracker::RemoveTrackedWindow(HWND hwnd) {
    auto it = tracked_windows_.find(hwnd);
    if (it == tracked_windows_.end()) {
        return false;
    }

    if (workspace_manager_ != nullptr &&
        (!::IsWindow(hwnd) || !workspace_manager_->IsWindowProtectedFromEviction(hwnd))) {
        workspace_manager_->OnWindowDestroyed(hwnd);
    }
    if (taskbar_list_protocol_) {
        taskbar_list_protocol_->RemoveWindow(hwnd);
    }
    tracked_windows_.erase(it);
    if (active_hwnd_ == hwnd) {
        active_hwnd_ = ResolveEffectiveActiveWindow(::GetForegroundWindow());
    }
    if (snapshot_retired_cb_) {
        snapshot_retired_cb_(hwnd);
    }
    return true;
}

void WindowTracker::SyncWindowProgressState(TrackedWindowInstance& instance) const {
    if (!taskbar_list_protocol_) {
        instance.progress_state = os::TaskbarProgressState::NoProgress;
        instance.progress_ratio = 0.0f;
        instance.overlay_bitmap = {};
        instance.overlay_description.clear();
        instance.thumbnail_tooltip.clear();
        instance.thumbnail_clip.reset();
        instance.thumb_buttons.clear();
        instance.thumb_bar_revision = 0;
        instance.thumb_bar_target_hwnd = nullptr;
        instance.thumbnail_proxy_hwnd = nullptr;
        instance.thumbnail_tab_properties = 0;
        instance.thumbnail_proxy_clip.reset();
        return;
    }

    const os::TaskbarWindowProgressEntry* entry =
        taskbar_list_protocol_->GetWindowState(instance.hwnd);
    if (entry != nullptr) {
        instance.progress_state = entry->state;
        instance.progress_ratio = entry->normalized_ratio;
        instance.overlay_bitmap = entry->overlay.icon_bitmap;
        instance.overlay_description = entry->overlay.description;
        instance.thumbnail_tooltip = entry->thumbnail_tooltip;
        instance.thumbnail_clip = entry->thumbnail_clip;
    } else {
        instance.progress_state = os::TaskbarProgressState::NoProgress;
        instance.progress_ratio = 0.0f;
        instance.overlay_bitmap = {};
        instance.overlay_description.clear();
        instance.thumbnail_tooltip.clear();
        instance.thumbnail_clip.reset();
    }

    size_t same_pid_count = 0;
    if (instance.process_id != 0) {
        for (const auto& [other_hwnd, other_inst] : tracked_windows_) {
            (void)other_hwnd;
            if (other_inst.process_id == instance.process_id) {
                ++same_pid_count;
                if (same_pid_count > 1) {
                    break;
                }
            }
        }
    }

    const os::TaskbarWindowProgressEntry* tb_entry =
        taskbar_list_protocol_->FindThumbBarStateForWindow(
            instance.hwnd,
            instance.process_id,
            same_pid_count <= 1);
    if (tb_entry != nullptr) {
        if (instance.thumb_bar_target_hwnd != tb_entry->hwnd ||
            instance.thumb_bar_revision != tb_entry->thumb_bar_revision) {
            instance.thumb_buttons = tb_entry->ResolveVisibleThumbButtons();
            instance.thumb_bar_revision = tb_entry->thumb_bar_revision;
            instance.thumb_bar_target_hwnd = tb_entry->hwnd;
        }
        if (instance.thumbnail_tooltip.empty() && !tb_entry->thumbnail_tooltip.empty()) {
            instance.thumbnail_tooltip = tb_entry->thumbnail_tooltip;
        }
    } else {
        instance.thumb_buttons.clear();
        instance.thumb_bar_revision = 0;
        instance.thumb_bar_target_hwnd = nullptr;
    }

    const os::TaskbarWindowProgressEntry* proxy_entry =
        taskbar_list_protocol_->FindThumbnailProxyStateForWindow(
            instance.hwnd,
            instance.process_id,
            same_pid_count <= 1);
    if (proxy_entry != nullptr) {
        instance.thumbnail_proxy_hwnd = proxy_entry->hwnd;
        if (proxy_entry->has_tab_properties) {
            instance.thumbnail_tab_properties = proxy_entry->tab_properties;
        } else {
            // ExplorerFrame.dll mirrors ITaskbarList4::SetTabProperties onto the tab HWND
            // as "ITaskList_TabProperties", so apps already running before shell start still
            // expose their STPFLAG without needing to resend WM_USER+87.
            instance.thumbnail_tab_properties = static_cast<uint32_t>(
                reinterpret_cast<uintptr_t>(
                    ::GetPropW(proxy_entry->hwnd, L"ITaskList_TabProperties")));
        }
        instance.thumbnail_proxy_clip = proxy_entry->thumbnail_clip;
        if (instance.thumbnail_tooltip.empty() && !proxy_entry->thumbnail_tooltip.empty()) {
            instance.thumbnail_tooltip = proxy_entry->thumbnail_tooltip;
        }
    } else {
        instance.thumbnail_proxy_hwnd = nullptr;
        instance.thumbnail_tab_properties = 0;
        instance.thumbnail_proxy_clip.reset();
    }
}

void WindowTracker::RebuildGroups() {
    deferred_groups_refresh_pending_ = false;
    merged_groups_.clear();

    // 1. Seed groups with pinned taskbar items in their exact pinned.toml order
    std::unordered_map<std::string, size_t> key_to_group_index;
    std::unordered_map<uint64_t, size_t> aumid_hash_to_group_index;
    std::unordered_map<uint64_t, size_t> target_hash_to_group_index;

    merged_groups_.reserve(pinned_items_.size() + tracked_windows_.size());

    for (size_t i = 0; i < pinned_items_.size(); ++i) {
        const auto& pin = pinned_items_[i];
        TaskbarAppGroup group{};
        group.is_pinned = true;
        group.pinned_index = i;
        group.pinned_item = pin;
        group.display_name = pin.name;
        group.exe_or_target_path = os::ProcessLauncher::ExpandEnvStrings(pin.target);
        group.aumid = pin.aumid;
        group.is_uwp = (pin.type == "uwp_app");
        group.group_key = !pin.id.empty()
                              ? pin.id
                              : ComputeGroupKey(pin.aumid, group.exe_or_target_path, nullptr);

        const size_t group_idx = merged_groups_.size();
        merged_groups_.push_back(std::move(group));
        key_to_group_index[merged_groups_[group_idx].group_key] = group_idx;

        if (!pin.aumid.empty()) {
            const uint64_t aumid_hash = HashNormalizedPathFnv1a64(pin.aumid);
            aumid_hash_to_group_index.emplace(aumid_hash, group_idx);
        } else if (shell_view::IsControlPanelVirtualPath(merged_groups_[group_idx].exe_or_target_path) ||
                   (shell_view::IsControlPanelExecutablePath(merged_groups_[group_idx].exe_or_target_path) &&
                    pin.args.empty())) {
            merged_groups_[group_idx].aumid = kControlPanelAumid;
            const uint64_t aumid_hash = HashNormalizedPathFnv1a64(kControlPanelAumid);
            aumid_hash_to_group_index.emplace(aumid_hash, group_idx);
        }
        if (!merged_groups_[group_idx].exe_or_target_path.empty()) {
            const uint64_t path_hash =
                HashNormalizedPathFnv1a64(merged_groups_[group_idx].exe_or_target_path);
            target_hash_to_group_index.emplace(path_hash, group_idx);
        }
    }

    // 2. Collect all tracked windows visible on the active workspace sorted by creation order
    std::vector<const TrackedWindowInstance*> sorted_windows;
    sorted_windows.reserve(tracked_windows_.size());
    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (!::IsWindow(hwnd)) {
            continue;
        }
        if (workspace_manager_ != nullptr &&
            !workspace_manager_->IsWindowVisibleOnActiveWorkspace(hwnd)) {
            continue;
        }
        sorted_windows.push_back(&inst);
    }

    std::sort(
        sorted_windows.begin(),
        sorted_windows.end(),
        [](const TrackedWindowInstance* a, const TrackedWindowInstance* b) {
            return a->created_sequence < b->created_sequence;
        });

    // 3. Match each running window to a pinned group (by AUMID or normalized path) or dynamic group
    std::unordered_map<std::string, TaskbarAppGroup> unpinned_map;
    std::unordered_map<uint64_t, std::string> dyn_aumid_to_key;
    std::unordered_map<uint64_t, std::string> dyn_target_to_key;
    std::vector<std::string> discovered_unpinned_keys;

    for (const TrackedWindowInstance* inst : sorted_windows) {
        std::optional<size_t> matched_pinned_idx;
        const bool inst_is_control_panel = IsControlPanelAumid(inst->aumid);

        // Priority 1: Match pinned group by AUMID (e.g. "LiteShell.FileManager" or UWP PackageFamilyName!App)
        if (!inst->aumid.empty()) {
            const uint64_t aumid_hash = HashNormalizedPathFnv1a64(inst->aumid);
            auto it = aumid_hash_to_group_index.find(aumid_hash);
            if (it != aumid_hash_to_group_index.end()) {
                matched_pinned_idx = it->second;
            }
        }

        // Priority 2: Match pinned group by normalized executable path (never merge Control Panel onto explorer.exe)
        if (!matched_pinned_idx.has_value()) {
            if (inst_is_control_panel) {
                const uint64_t cp_path_hash =
                    HashNormalizedPathFnv1a64(shell_view::kVirtualPathControlPanel);
                auto it = target_hash_to_group_index.find(cp_path_hash);
                if (it != target_hash_to_group_index.end()) {
                    matched_pinned_idx = it->second;
                }
            } else if (!inst->exe_path.empty()) {
                const uint64_t path_hash = HashNormalizedPathFnv1a64(inst->exe_path);
                auto it = target_hash_to_group_index.find(path_hash);
                if (it != target_hash_to_group_index.end()) {
                    matched_pinned_idx = it->second;
                }
            }
        }

        // Priority 3: Match pinned group by group_key
        if (!matched_pinned_idx.has_value()) {
            auto it = key_to_group_index.find(inst->group_key);
            if (it != key_to_group_index.end()) {
                matched_pinned_idx = it->second;
            }
        }

        if (matched_pinned_idx.has_value()) {
            merged_groups_[*matched_pinned_idx].instances.push_back(*inst);
            continue;
        }

        // Priority 4: Match or create unpinned running group
        std::string dyn_key = inst->group_key;
        if (!inst->aumid.empty()) {
            const uint64_t aumid_hash = HashNormalizedPathFnv1a64(inst->aumid);
            if (auto it = dyn_aumid_to_key.find(aumid_hash); it != dyn_aumid_to_key.end()) {
                dyn_key = it->second;
            }
        } else if (!inst->exe_path.empty()) {
            const uint64_t path_hash = HashNormalizedPathFnv1a64(inst->exe_path);
            if (auto it = dyn_target_to_key.find(path_hash); it != dyn_target_to_key.end()) {
                dyn_key = it->second;
            }
        }

        auto dyn_it = unpinned_map.find(dyn_key);
        if (dyn_it == unpinned_map.end()) {
            TaskbarAppGroup new_group{};
            new_group.group_key = dyn_key;
            new_group.is_pinned = false;
            new_group.display_name = !inst->title.empty()
                                         ? inst->title
                                         : ExtractFileStemOrName(inst->exe_path);
            const bool inst_is_settings = (inst->aumid == kSettingsAumid);
            new_group.exe_or_target_path = inst_is_control_panel
                                               ? std::wstring(shell_view::kVirtualPathControlPanel)
                                               : (inst_is_settings
                                                      ? std::wstring(kSettingsTargetUri)
                                                      : inst->exe_path);
            new_group.aumid = inst->aumid;
            new_group.is_uwp = inst->is_uwp;
            new_group.instances.push_back(*inst);

            if (!inst->aumid.empty()) {
                dyn_aumid_to_key.emplace(HashNormalizedPathFnv1a64(inst->aumid), dyn_key);
            }
            if (!inst_is_control_panel && !inst->exe_path.empty()) {
                dyn_target_to_key.emplace(HashNormalizedPathFnv1a64(inst->exe_path), dyn_key);
            }
            discovered_unpinned_keys.push_back(dyn_key);
            unpinned_map.emplace(dyn_key, std::move(new_group));
        } else {
            dyn_it->second.instances.push_back(*inst);
        }
    }

    // Preserve user drag-reordered positions for existing unpinned groups and prune closed ones
    std::vector<std::string> next_unpinned_order;
    next_unpinned_order.reserve(unpinned_map.size());
    for (const auto& existing_key : unpinned_group_order_) {
        if (unpinned_map.find(existing_key) != unpinned_map.end()) {
            next_unpinned_order.push_back(existing_key);
        }
    }
    for (const auto& key : discovered_unpinned_keys) {
        if (std::find(next_unpinned_order.begin(), next_unpinned_order.end(), key) ==
            next_unpinned_order.end()) {
            next_unpinned_order.push_back(key);
        }
    }
    unpinned_group_order_ = next_unpinned_order;

    for (const auto& key : unpinned_group_order_) {
        auto it = unpinned_map.find(key);
        if (it != unpinned_map.end()) {
            it->second.pinned_index = merged_groups_.size();
            merged_groups_.push_back(std::move(it->second));
        }
    }

    // 4. Compute aggregated visual state per group
    for (auto& group : merged_groups_) {
        group.has_active_window = false;
        group.has_flashing_window = false;
        group.all_minimized = !group.instances.empty();
        group.has_dynamic_runtime_icon = false;
        group.aggregate_progress_state = os::TaskbarProgressState::NoProgress;
        group.aggregate_progress_ratio = 0.0f;
        group.active_overlay_bitmap = {};

        for (const auto& inst : group.instances) {
            if (inst.is_active) {
                group.has_active_window = true;
                if (!group.is_pinned && !inst.title.empty()) {
                    group.display_name = inst.title;
                }
            }
            if (inst.is_flashing) {
                group.has_flashing_window = true;
            }
            if (!inst.is_minimized) {
                group.all_minimized = false;
            }
            if (inst.progress_state != os::TaskbarProgressState::NoProgress) {
                // Prioritize Error > Paused > Normal > Indeterminate
                if (static_cast<uint32_t>(inst.progress_state) >=
                    static_cast<uint32_t>(group.aggregate_progress_state)) {
                    group.aggregate_progress_state = inst.progress_state;
                    group.aggregate_progress_ratio = inst.progress_ratio;
                }
            }
            if (inst.overlay_bitmap.IsValid() && !group.active_overlay_bitmap.IsValid()) {
                group.active_overlay_bitmap = inst.overlay_bitmap;
            }
        }
        if (const auto* primary_inst = group.GetPrimaryInstance()) {
            const bool is_control_panel_group =
                IsControlPanelAumid(primary_inst->aumid) || IsControlPanelAumid(group.aumid);
            const bool is_settings_group =
                (primary_inst->aumid == kSettingsAumid) || (group.aumid == kSettingsAumid);
            const bool suppress_explorer_folder_icon =
                (primary_inst->class_name == L"CabinetWClass" && !is_control_panel_group);
            const bool prefer_missing_exe_icon =
                !group.is_pinned &&
                !is_control_panel_group &&
                !is_settings_group &&
                (group.aumid != kFileManagerAumid) &&
                primary_inst->exe_missing_embedded_icon;
            group.has_dynamic_runtime_icon =
                (!is_settings_group &&
                 !suppress_explorer_folder_icon &&
                 !primary_inst->is_uwp &&
                 primary_inst->runtime_icon_bitmap.IsValid() &&
                 ((primary_inst->runtime_icon_changed &&
                   primary_inst->runtime_icon_bitmap.width >= 24) ||
                  (prefer_missing_exe_icon &&
                   primary_inst->runtime_icon_bitmap.width >= 16)));
        }
    }
}

void WindowTracker::NotifyGroupsChanged() {
    if (groups_changed_cb_) {
        groups_changed_cb_();
    }
}

// ============================================================================
// Monitor Filtering & Queries
// ============================================================================

std::vector<TaskbarAppGroup> WindowTracker::GetGroupsForMonitor(
    HMONITOR target_monitor,
    bool is_primary_monitor,
    bool filter_current_monitor_only) const {
    if (!filter_current_monitor_only || target_monitor == nullptr) {
        return merged_groups_;
    }

    std::vector<TaskbarAppGroup> result;
    result.reserve(merged_groups_.size());

    for (const auto& group : merged_groups_) {
        TaskbarAppGroup filtered = group;
        filtered.instances.clear();
        filtered.has_active_window = false;
        filtered.has_flashing_window = false;
        filtered.all_minimized = true;
        filtered.has_dynamic_runtime_icon = false;
        filtered.aggregate_progress_state = os::TaskbarProgressState::NoProgress;
        filtered.aggregate_progress_ratio = 0.0f;
        filtered.active_overlay_bitmap = {};

        for (const auto& inst : group.instances) {
            const bool belongs_to_monitor =
                (inst.monitor == target_monitor) ||
                (inst.monitor == nullptr && is_primary_monitor);
            if (!belongs_to_monitor) {
                continue;
            }

            filtered.instances.push_back(inst);
            if (inst.is_active) {
                filtered.has_active_window = true;
            }
            if (inst.is_flashing) {
                filtered.has_flashing_window = true;
            }
            if (!inst.is_minimized) {
                filtered.all_minimized = false;
            }
            if (inst.progress_state != os::TaskbarProgressState::NoProgress &&
                static_cast<uint32_t>(inst.progress_state) >=
                    static_cast<uint32_t>(filtered.aggregate_progress_state)) {
                filtered.aggregate_progress_state = inst.progress_state;
                filtered.aggregate_progress_ratio = inst.progress_ratio;
            }
            if (inst.overlay_bitmap.IsValid() && !filtered.active_overlay_bitmap.IsValid()) {
                filtered.active_overlay_bitmap = inst.overlay_bitmap;
            }
        }

        if (const auto* primary_inst = filtered.GetPrimaryInstance()) {
            filtered.has_dynamic_runtime_icon =
                primary_inst->runtime_icon_changed &&
                primary_inst->runtime_icon_bitmap.IsValid() &&
                primary_inst->runtime_icon_bitmap.width >= 24;
        }

        if (filtered.is_pinned || !filtered.instances.empty()) {
            result.push_back(std::move(filtered));
        }
    }

    return result;
}

const TrackedWindowInstance* WindowTracker::FindWindow(HWND hwnd) const noexcept {
    auto it = tracked_windows_.find(hwnd);
    return (it != tracked_windows_.end()) ? &it->second : nullptr;
}

std::vector<TrackedWindowInstance> WindowTracker::GetTrackedWindowsSortedByMru() const {
    std::vector<TrackedWindowInstance> list;
    list.reserve(tracked_windows_.size());
    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            continue;
        }
        if (workspace_manager_ != nullptr &&
            !workspace_manager_->IsWindowVisibleOnActiveWorkspace(hwnd)) {
            continue;
        }
        if (os::ShellHooks::IsWindowCloaked(hwnd) || !IsWindowOnCurrentDesktop(hwnd)) {
            continue;
        }
        list.push_back(inst);
    }

    std::stable_sort(
        list.begin(),
        list.end(),
        [](const TrackedWindowInstance& a, const TrackedWindowInstance& b) noexcept {
            if (a.mru_sequence != b.mru_sequence) {
                return a.mru_sequence > b.mru_sequence;
            }
            if (a.last_active_tick_ms != b.last_active_tick_ms) {
                return a.last_active_tick_ms > b.last_active_tick_ms;
            }
            return a.created_sequence > b.created_sequence;
        });
    return list;
}

std::vector<TrackedWindowInstance> WindowTracker::GetWindowsForWorkspace(
    uint32_t workspace_id) const {
    std::vector<TrackedWindowInstance> list;
    list.reserve(tracked_windows_.size());
    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            continue;
        }
        if (workspace_manager_ != nullptr) {
            if (!workspace_manager_->IsWindowVisibleOnWorkspace(hwnd, workspace_id)) {
                continue;
            }
            if (!workspace_manager_->IsWindowParkedHidden(hwnd) && os::ShellHooks::IsWindowCloaked(hwnd)) {
                continue;
            }
        } else {
            if (!IsWindowOnCurrentDesktop(hwnd) || os::ShellHooks::IsWindowCloaked(hwnd)) {
                continue;
            }
        }
        list.push_back(inst);
    }

    std::stable_sort(
        list.begin(),
        list.end(),
        [](const TrackedWindowInstance& a, const TrackedWindowInstance& b) noexcept {
            if (a.mru_sequence != b.mru_sequence) {
                return a.mru_sequence > b.mru_sequence;
            }
            if (a.last_active_tick_ms != b.last_active_tick_ms) {
                return a.last_active_tick_ms > b.last_active_tick_ms;
            }
            return a.created_sequence > b.created_sequence;
        });
    return list;
}

size_t WindowTracker::CountWindowsForWorkspace(uint32_t workspace_id) const noexcept {
    size_t count = 0;
    for (const auto& [hwnd, inst] : tracked_windows_) {
        (void)inst;
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            continue;
        }
        if (workspace_manager_ != nullptr) {
            if (!workspace_manager_->IsWindowVisibleOnWorkspace(hwnd, workspace_id)) {
                continue;
            }
            if (!workspace_manager_->IsWindowProtectedFromEviction(hwnd) &&
                os::ShellHooks::IsWindowCloaked(hwnd)) {
                continue;
            }
        } else {
            if (!IsWindowOnCurrentDesktop(hwnd) || os::ShellHooks::IsWindowCloaked(hwnd)) {
                continue;
            }
        }
        ++count;
    }
    return count;
}

HWND WindowTracker::FindTopWindowForWorkspace(
    uint32_t workspace_id,
    HWND exclude_hwnd,
    bool require_currently_visible,
    const std::unordered_set<HWND>* pending_show_set) const noexcept {
    HWND best_hwnd = nullptr;
    uint64_t best_mru = 0;
    uint64_t best_tick = 0;
    uint64_t best_created = 0;

    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (hwnd == nullptr || hwnd == exclude_hwnd || !::IsWindow(hwnd) || ::IsIconic(hwnd)) {
            continue;
        }
        if (workspace_manager_ != nullptr) {
            if (!workspace_manager_->IsWindowVisibleOnWorkspace(hwnd, workspace_id)) {
                continue;
            }
            if (!workspace_manager_->IsWindowProtectedFromEviction(hwnd) &&
                os::ShellHooks::IsWindowCloaked(hwnd)) {
                continue;
            }
        } else {
            if (!IsWindowOnCurrentDesktop(hwnd) || os::ShellHooks::IsWindowCloaked(hwnd)) {
                continue;
            }
        }
        if (require_currently_visible && !::IsWindowVisible(hwnd)) {
            continue;
        }
        if (pending_show_set != nullptr &&
            pending_show_set->find(hwnd) == pending_show_set->end() &&
            !::IsWindowVisible(hwnd)) {
            continue;
        }
        const bool better =
            (best_hwnd == nullptr) ||
            (inst.mru_sequence > best_mru) ||
            (inst.mru_sequence == best_mru && inst.last_active_tick_ms > best_tick) ||
            (inst.mru_sequence == best_mru && inst.last_active_tick_ms == best_tick &&
             inst.created_sequence > best_created);
        if (better) {
            best_hwnd = hwnd;
            best_mru = inst.mru_sequence;
            best_tick = inst.last_active_tick_ms;
            best_created = inst.created_sequence;
        }
    }
    return best_hwnd;
}

bool WindowTracker::HasVisibleUnminimizedWindowOnMonitor(HMONITOR monitor) const noexcept {
    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (workspace_manager_ != nullptr &&
            !workspace_manager_->IsWindowVisibleOnActiveWorkspace(hwnd)) {
            continue;
        }
        if (!inst.is_minimized && ::IsWindowVisible(hwnd) && !os::ShellHooks::IsWindowCloaked(hwnd)) {
            if (monitor == nullptr || inst.monitor == monitor) {
                return true;
            }
        }
    }
    return false;
}

bool WindowTracker::HasFlashingWindowOnMonitor(HMONITOR monitor) const noexcept {
    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (workspace_manager_ != nullptr &&
            !workspace_manager_->IsWindowVisibleOnActiveWorkspace(hwnd)) {
            continue;
        }
        if (inst.is_flashing) {
            if (monitor == nullptr || inst.monitor == monitor) {
                return true;
            }
        }
    }
    return false;
}

void WindowTracker::ClearWindowFlash(HWND hwnd) noexcept {
    auto it = tracked_windows_.find(hwnd);
    if (it != tracked_windows_.end() && it->second.is_flashing) {
        it->second.is_flashing = false;
        RebuildGroups();
        NotifyGroupsChanged();
    }
}

void WindowTracker::ClearGroupFlash(std::string_view group_key) noexcept {
    bool changed = false;
    for (auto& [hwnd, inst] : tracked_windows_) {
        if (inst.group_key == group_key && inst.is_flashing) {
            inst.is_flashing = false;
            changed = true;
        }
    }
    if (changed) {
        RebuildGroups();
        NotifyGroupsChanged();
    }
}

// ============================================================================
// Per-Monitor Occlusion Probing (MonitorOcclusionChangedEvent)
// ============================================================================

events::OcclusionState WindowTracker::GetMonitorOcclusionState(HMONITOR monitor) const noexcept {
    auto it = monitor_occlusion_.find(monitor);
    return (it != monitor_occlusion_.end()) ? it->second : events::OcclusionState::Normal;
}

void WindowTracker::UpdateMonitorAssignmentsAndOcclusion() {
    if (!ctx_.workAreaMgr) {
        return;
    }

    const auto& monitors = ctx_.workAreaMgr->GetMonitors();
    std::unordered_set<HMONITOR> active_handles;
    active_handles.reserve(monitors.size());
    for (const auto& mon : monitors) {
        active_handles.insert(mon.handle);
        const events::OcclusionState new_state = ProbeSingleMonitorOcclusion(mon);
        auto it = monitor_occlusion_.find(mon.handle);
        if (it == monitor_occlusion_.end() || it->second != new_state) {
            monitor_occlusion_[mon.handle] = new_state;
            if (ctx_.eventBus) {
                events::MonitorOcclusionChangedEvent ev{};
                ev.monitor = mon.handle;
                ev.state = new_state;
                ctx_.eventBus->Publish(ev);
            }
        }
    }

    // Prune stale occlusion entries for disconnected monitors so NotificationCenter / HotkeyRouter
    // never stay stuck in fullscreen state if a fullscreen display was unplugged.
    for (auto it = monitor_occlusion_.begin(); it != monitor_occlusion_.end();) {
        if (active_handles.find(it->first) == active_handles.end()) {
            const HMONITOR stale_mon = it->first;
            const events::OcclusionState prev_state = it->second;
            it = monitor_occlusion_.erase(it);
            if (ctx_.eventBus && prev_state != events::OcclusionState::Normal) {
                events::MonitorOcclusionChangedEvent ev{};
                ev.monitor = stale_mon;
                ev.state = events::OcclusionState::Normal;
                ctx_.eventBus->Publish(ev);
            }
        } else {
            ++it;
        }
    }
}

bool WindowTracker::IsMonitorCurrentlyFullscreen(HMONITOR mon) const noexcept {
    if (mon == nullptr) {
        return false;
    }
    const auto it = monitor_occlusion_.find(mon);
    return it != monitor_occlusion_.end() &&
           (it->second == events::OcclusionState::FullscreenExclusiveGame ||
            it->second == events::OcclusionState::FullscreenRemoteOrVm);
}

bool WindowTracker::HasAnyFullscreenMonitor() const noexcept {
    for (const auto& [mon, state] : monitor_occlusion_) {
        (void)mon;
        if (state == events::OcclusionState::FullscreenExclusiveGame ||
            state == events::OcclusionState::FullscreenRemoteOrVm) {
            return true;
        }
    }
    return false;
}

bool WindowTracker::IsStandardMaximizedCaptionedWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    return (::IsZoomed(hwnd) != FALSE || (style & WS_MAXIMIZE) != 0) &&
           (style & WS_CAPTION) == WS_CAPTION;
}

bool WindowTracker::IsWindowIgnoredForOcclusionZOrder(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return true;
    }

    if (os::ShellHooks::IsWindowCloaked(hwnd)) {
        return true;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0) {
        return true;
    }

    // Tool overlays, non-activating popups, and click-through overlays never retreat the taskbar
    if ((ex_style & WS_EX_APPWINDOW) == 0 &&
        ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0)) {
        return true;
    }

    // Own-process shell surfaces (DesktopHostWnd, StartMenu, Flyouts, Launcher, Clipboard, OSD)
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    const std::wstring cls = QueryWindowClassNameSafe(hwnd);
    if (os::ShellHooks::IsShellOwnedClass(cls)) {
        return true;
    }
    if (pid == ::GetCurrentProcessId() && (ex_style & WS_EX_APPWINDOW) == 0) {
        return true;
    }

    // Cloaked or inactive UWP ApplicationFrameWindow shells without an uncloaked visible CoreWindow
    if (cls == L"ApplicationFrameWindow") {
        bool has_uncloaked_core = false;
        ::EnumChildWindows(
            hwnd,
            [](HWND child, LPARAM lp) noexcept -> BOOL {
                wchar_t cbuf[128]{};
                const int clen = ::GetClassNameW(child, cbuf, static_cast<int>(std::size(cbuf)));
                if (clen > 0 &&
                    std::wstring_view(cbuf, static_cast<size_t>(clen)) ==
                        L"Windows.UI.Core.CoreWindow") {
                    if (::IsWindowVisible(child) && !os::ShellHooks::IsWindowCloaked(child)) {
                        *reinterpret_cast<bool*>(lp) = true;
                        return FALSE;
                    }
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&has_uncloaked_core));
        if (!has_uncloaked_core) {
            return true;
        }
    }

    return false;
}

bool WindowTracker::IsWindowExcludedFromFullscreenOcclusion(HWND hwnd) noexcept {
    // Standard maximized captioned desktop windows (even in AutoHide mode where rcWork == rcMonitor)
    // are MaximizedCovered, NOT FullscreenExclusiveGame!
    return IsWindowIgnoredForOcclusionZOrder(hwnd) ||
           IsStandardMaximizedCaptionedWindow(hwnd);
}

events::OcclusionState WindowTracker::ProbeSingleMonitorOcclusion(
    const os::MonitorInfo& mon) const noexcept {
    auto classify_if_fullscreen = [&](HWND candidate) noexcept
        -> std::optional<events::OcclusionState> {
        RECT rc{};
        if (FAILED(::DwmGetWindowAttribute(
                candidate, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
            (void)::GetWindowRect(candidate, &rc);
        }
        const bool covers_full_screen =
            (rc.right > rc.left && rc.bottom > rc.top &&
             rc.left <= mon.monitor_rect.left &&
             rc.top <= mon.monitor_rect.top &&
             rc.right >= mon.monitor_rect.right &&
             rc.bottom >= mon.monitor_rect.bottom);
        if (!covers_full_screen) {
            return std::nullopt;
        }

        auto tracked_it = tracked_windows_.find(candidate);
        const std::wstring cls = (tracked_it != tracked_windows_.end() &&
                                  !tracked_it->second.class_name.empty())
                                     ? tracked_it->second.class_name
                                     : QueryWindowClassNameSafe(candidate);
        std::wstring exe;
        if (tracked_it != tracked_windows_.end() &&
            !tracked_it->second.exe_path.empty()) {
            exe = tracked_it->second.exe_path;
        } else {
            DWORD pid = 0;
            ::GetWindowThreadProcessId(candidate, &pid);
            exe = QueryProcessImagePath(pid, candidate);
        }
        if (IsRemoteDesktopOrVmProcess(exe, cls)) {
            return events::OcclusionState::FullscreenRemoteOrVm;
        }
        return events::OcclusionState::FullscreenExclusiveGame;
    };

    // 1. Check if the foreground window covers the entire physical monitor (Fullscreen Game or Remote/VM)
    const HWND fg_hwnd = ::GetForegroundWindow();
    const bool fg_on_this_monitor =
        (fg_hwnd != nullptr &&
         ::MonitorFromWindow(fg_hwnd, MONITOR_DEFAULTTONEAREST) == mon.handle);
    if (fg_on_this_monitor && !IsWindowExcludedFromFullscreenOcclusion(fg_hwnd)) {
        if (auto occ = classify_if_fullscreen(fg_hwnd); occ.has_value()) {
            return *occ;
        }
    }

    // 1b. Multi-monitor fullscreen video/app preservation: when focus moves to another monitor
    // (e.g. clicking an app on the primary screen while watching fullscreen video on the secondary
    // screen), inspect the topmost visible non-ignored window on this monitor so its taskbar stays
    // retreated instead of popping up over the video. Stop at the first non-empty visible app
    // window on this monitor (including standard maximized captioned windows) so stacking any
    // normal window above fullscreen video restores the taskbar immediately.
    if (!fg_on_this_monitor) {
        for (HWND hwnd = ::GetTopWindow(nullptr);
             hwnd != nullptr;
             hwnd = ::GetWindow(hwnd, GW_HWNDNEXT)) {
            if (IsWindowIgnoredForOcclusionZOrder(hwnd)) {
                continue;
            }
            if (workspace_manager_ != nullptr &&
                !workspace_manager_->IsWindowVisibleOnActiveWorkspace(hwnd)) {
                continue;
            }
            RECT raw_rc{};
            if (!::GetWindowRect(hwnd, &raw_rc) ||
                raw_rc.right <= raw_rc.left ||
                raw_rc.bottom <= raw_rc.top) {
                continue;
            }
            if (::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) != mon.handle) {
                continue;
            }
            if (!IsStandardMaximizedCaptionedWindow(hwnd)) {
                if (auto occ = classify_if_fullscreen(hwnd); occ.has_value()) {
                    return *occ;
                }
            }
            break;
        }
    }

    // 2. Check if any visible non-cloaked tracked window on this monitor is maximized
    for (const auto& [hwnd, inst] : tracked_windows_) {
        if (workspace_manager_ != nullptr &&
            !workspace_manager_->IsWindowVisibleOnActiveWorkspace(hwnd)) {
            continue;
        }
        if (inst.monitor == mon.handle && !inst.is_minimized && inst.is_maximized &&
            ::IsWindowVisible(hwnd) && !os::ShellHooks::IsWindowCloaked(hwnd) &&
            !os::ShellHooks::IsShellOwnedClass(inst.class_name)) {
            return events::OcclusionState::MaximizedCovered;
        }
    }

    return events::OcclusionState::Normal;
}

bool WindowTracker::IsRemoteDesktopOrVmProcess(
    std::wstring_view exe_path,
    std::wstring_view class_name) noexcept {
    if (class_name == L"TscShellContainerClass" ||
        class_name == L"VMPlayerFrame" ||
        class_name == L"QWidget") {
        if (class_name == L"TscShellContainerClass" || class_name == L"VMPlayerFrame") {
            return true;
        }
    }

    return EndsWithCaseInsensitive(exe_path, L"\\mstsc.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\msrdc.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\vmconnect.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\vmware.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\vmware-vmx.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\vmware-view.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\virtualboxvm.exe") ||
           EndsWithCaseInsensitive(exe_path, L"\\qemu-system-x86_64.exe");
}

// ============================================================================
// Show Desktop Snapshot Stack & 4 Batch Arrange Modes
// ============================================================================

void WindowTracker::InvalidateShowDesktopSnapshotIfBroken(HWND newly_active_or_shown_hwnd) noexcept {
    if (suppress_snapshot_invalidation_ || show_desktop_snapshot_.empty() ||
        newly_active_or_shown_hwnd == nullptr) {
        return;
    }

    // If the user actively opens or restores a window while in Show Desktop state,
    // automatically clear the old snapshot stack so the next click minimizes again instead of restoring stale state.
    if (!::IsIconic(newly_active_or_shown_hwnd) &&
        os::ShellHooks::IsEligibleTaskbarWindow(newly_active_or_shown_hwnd)) {
        show_desktop_snapshot_.clear();
    }
}

void WindowTracker::ExecuteBatchArrange(events::WindowBatchArrangeMode mode) {
    switch (mode) {
        case events::WindowBatchArrangeMode::ToggleShowDesktop:
            ToggleShowDesktop();
            break;
        case events::WindowBatchArrangeMode::MinimizeAll:
            MinimizeAllWindows();
            break;
        case events::WindowBatchArrangeMode::RestoreAll:
            RestoreSnapshotWindows();
            break;
        case events::WindowBatchArrangeMode::ToggleMinimizeOthers:
            ToggleMinimizeOtherWindows();
            break;
    }
}

void WindowTracker::ToggleShowDesktop() {
    if (!show_desktop_snapshot_.empty()) {
        RestoreSnapshotWindows();
        return;
    }
    MinimizeAllWindows();
}

void WindowTracker::MinimizeAllWindows() {
    os::ScopedBoolReset guard(suppress_snapshot_invalidation_);
    suppress_snapshot_invalidation_ = true;

    const std::vector<HWND> z_ordered = os::ShellHooks::EnumerateTaskbarWindows();
    const HWND current_fg = ::GetForegroundWindow();

    std::vector<ShowDesktopSnapshotEntry> snapshot;
    snapshot.reserve(z_ordered.size() + 1);

    bool fg_included = false;
    for (HWND hwnd : z_ordered) {
        if (!::IsWindow(hwnd) || ::IsIconic(hwnd)) {
            continue;
        }
        // EnumerateTaskbarWindows() already filters out shell-owned, tool, cloaked,
        // no-activate, owned, and zero-sized windows. Keep WS_POPUP borderless /
        // fullscreen game windows that strip WS_MINIMIZEBOX and WS_CAPTION.
        ShowDesktopSnapshotEntry entry{};
        entry.hwnd = hwnd;
        entry.was_maximized = (::IsZoomed(hwnd) != FALSE);
        entry.was_foreground = (hwnd == current_fg);
        if (entry.was_foreground) {
            fg_included = true;
        }
        snapshot.push_back(entry);
    }

    // Defensive fallback: if the foreground window is an active fullscreen app (e.g. an owned
    // WS_POPUP DXGI fullscreen surface omitted by taskbar enumeration), still minimize it.
    if (!fg_included && current_fg != nullptr && ::IsWindow(current_fg) &&
        ::IsWindowVisible(current_fg) && !::IsIconic(current_fg)) {
        const HMONITOR fg_mon = ::MonitorFromWindow(current_fg, MONITOR_DEFAULTTONEAREST);
        if (fg_mon != nullptr && os::WorkAreaManager::IsMonitorRunningFullscreenApp(fg_mon)) {
            ShowDesktopSnapshotEntry fg_entry{};
            fg_entry.hwnd = current_fg;
            fg_entry.was_maximized = (::IsZoomed(current_fg) != FALSE);
            fg_entry.was_foreground = true;
            snapshot.insert(snapshot.begin(), fg_entry);
        }
    }

    if (snapshot.empty()) {
        return;
    }

    show_desktop_snapshot_ = std::move(snapshot);

    // Move foreground focus to Desktop first so DXGI exclusive fullscreen apps cleanly yield
    // display ownership and background windows do not steal focus mid-minimize.
    HWND desktop_hwnd = ::GetShellWindow();
    if (desktop_hwnd == nullptr || !::IsWindow(desktop_hwnd)) {
        desktop_hwnd = ::FindWindowW(kDesktopWindowClass, nullptr);
    }
    if (desktop_hwnd != nullptr && ::IsWindow(desktop_hwnd)) {
        if (!::SetForegroundWindow(desktop_hwnd)) {
            (void)os::uiaccess::ActivateWindowViaHelper(desktop_hwnd);
        }
    }

    for (const auto& entry : show_desktop_snapshot_) {
        if (::IsWindow(entry.hwnd)) {
            if (pre_minimize_cb_) {
                pre_minimize_cb_(entry.hwnd);
            }
            (void)os::uiaccess::ShowWindowWithFallback(entry.hwnd, SW_SHOWMINNOACTIVE, true);
        }
    }

    RefreshAllWindows();
}

void WindowTracker::RestoreSnapshotWindows() {
    if (show_desktop_snapshot_.empty()) {
        return;
    }

    os::ScopedBoolReset guard(suppress_snapshot_invalidation_);
    suppress_snapshot_invalidation_ = true;

    std::vector<ShowDesktopSnapshotEntry> snapshot = std::move(show_desktop_snapshot_);
    show_desktop_snapshot_.clear();

    HWND foreground_to_restore = nullptr;
    for (const auto& entry : snapshot) {
        if (entry.was_foreground && ::IsWindow(entry.hwnd)) {
            foreground_to_restore = entry.hwnd;
            break;
        }
    }
    if (foreground_to_restore == nullptr) {
        for (const auto& entry : snapshot) {
            if (::IsWindow(entry.hwnd)) {
                foreground_to_restore = entry.hwnd;
                break;
            }
        }
    }

    const bool anchor_non_topmost =
        foreground_to_restore != nullptr &&
        ::IsWindow(foreground_to_restore) &&
        (::GetWindowLongPtrW(foreground_to_restore, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;

    // Restore non-foreground windows from bottom to top of Z-order using SW_SHOWNOACTIVATE
    // (honors WPF_RESTORETOMAXIMIZED without activating). Because Win32k xxxShowWindow still
    // raises an unminimized SW_SHOWNOACTIVATE window to HWND_TOP asynchronously on its thread,
    // immediately follow with an async SetWindowPos(hwnd, foreground_to_restore, ...) on the
    // same FIFO queue so slower background processes cannot jump above foreground_to_restore.
    for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
        if (!::IsWindow(it->hwnd) || it->hwnd == foreground_to_restore) {
            continue;
        }
        (void)os::uiaccess::ShowWindowWithFallback(it->hwnd, SW_SHOWNOACTIVATE, true);
        if (anchor_non_topmost &&
            (::GetWindowLongPtrW(it->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
            (void)os::uiaccess::SetWindowPosWithFallback(
                it->hwnd,
                foreground_to_restore,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
    }

    if (foreground_to_restore != nullptr && ::IsWindow(foreground_to_restore)) {
        os::ShellHooks::ActivateWindowWithModalFallback(foreground_to_restore);
    }

    RefreshAllWindows();
}

void WindowTracker::ToggleMinimizeOtherWindows() {
    const HWND current_fg = ::GetForegroundWindow();
    if (current_fg == nullptr || !os::ShellHooks::IsEligibleTaskbarWindow(current_fg)) {
        return;
    }

    os::ScopedBoolReset guard(suppress_snapshot_invalidation_);
    suppress_snapshot_invalidation_ = true;

    // If invoked again while keeping the same foreground window and no other windows are unminimized,
    // restore the previously minimized background windows (Win+Home toggle behavior).
    if (minimize_others_keep_hwnd_ == current_fg && !minimize_others_snapshot_.empty()) {
        bool any_other_visible = false;
        for (const auto& [hwnd, inst] : tracked_windows_) {
            if (hwnd != current_fg && !inst.is_minimized && ::IsWindowVisible(hwnd)) {
                any_other_visible = true;
                break;
            }
        }

        if (!any_other_visible) {
            const bool anchor_non_topmost =
                ::IsWindow(current_fg) &&
                (::GetWindowLongPtrW(current_fg, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
            for (auto it = minimize_others_snapshot_.rbegin();
                 it != minimize_others_snapshot_.rend();
                 ++it) {
                if (::IsWindow(it->hwnd) && it->hwnd != current_fg) {
                    (void)os::uiaccess::ShowWindowWithFallback(it->hwnd, SW_SHOWNOACTIVATE, true);
                    if (anchor_non_topmost &&
                        (::GetWindowLongPtrW(it->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
                        (void)os::uiaccess::SetWindowPosWithFallback(
                            it->hwnd,
                            current_fg,
                            0,
                            0,
                            0,
                            0,
                            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                    }
                }
            }
            minimize_others_snapshot_.clear();
            minimize_others_keep_hwnd_ = nullptr;
            os::ShellHooks::ActivateWindowWithModalFallback(current_fg);
            RefreshAllWindows();
            return;
        }
    }

    minimize_others_snapshot_.clear();
    minimize_others_keep_hwnd_ = current_fg;

    const std::vector<HWND> z_ordered = os::ShellHooks::EnumerateTaskbarWindows();
    for (HWND hwnd : z_ordered) {
        if (hwnd == current_fg || !::IsWindow(hwnd) || ::IsIconic(hwnd)) {
            continue;
        }

        ShowDesktopSnapshotEntry entry{};
        entry.hwnd = hwnd;
        entry.was_maximized = (::IsZoomed(hwnd) != FALSE);
        minimize_others_snapshot_.push_back(entry);
        if (pre_minimize_cb_) {
            pre_minimize_cb_(hwnd);
        }
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_SHOWMINNOACTIVE, true);
    }

    RefreshAllWindows();
}

// ============================================================================
// Static Window Metadata Inspection (Non-Blocking SMTO_ABORTIFHUNG)
// ============================================================================

std::wstring WindowTracker::QueryWindowTitleKernelFast(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return {};
    }
    wchar_t buffer[512]{};
    const int len = ::InternalGetWindowText(hwnd, buffer, static_cast<int>(std::size(buffer)));
    if (len > 0) {
        return std::wstring(buffer, static_cast<size_t>(len));
    }
    return {};
}

std::wstring WindowTracker::QueryWindowTitleSafe(HWND hwnd) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return {};
    }

    // Fast kernel-direct window title read (<1us, zero cross-process SendMessage)
    wchar_t buffer[512]{};
    const int kernel_len =
        ::InternalGetWindowText(hwnd, buffer, static_cast<int>(std::size(buffer)));
    if (kernel_len > 0) {
        return std::wstring(buffer, static_cast<size_t>(kernel_len));
    }

    if (!::IsHungAppWindow(hwnd)) {
        DWORD_PTR result = 0;
        if (::SendMessageTimeoutW(
                hwnd,
                WM_GETTEXT,
                static_cast<WPARAM>(std::size(buffer)),
                reinterpret_cast<LPARAM>(buffer),
                SMTO_ABORTIFHUNG | SMTO_NORMAL,
                40,
                &result) != 0 &&
            result > 0) {
            const size_t safe_len = (std::min)(static_cast<size_t>(result), std::size(buffer) - 1);
            return std::wstring(buffer, safe_len);
        }
    }
    return {};
}

std::wstring WindowTracker::QueryWindowClassNameSafe(HWND hwnd) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return {};
    }
    wchar_t cls[256]{};
    const int len = ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    return (len > 0) ? std::wstring(cls, static_cast<size_t>(len)) : std::wstring{};
}

DWORD WindowTracker::QueryEffectiveTargetProcessId(HWND hwnd, DWORD fallback_pid) noexcept {
    DWORD pid = fallback_pid;
    if (pid == 0 && hwnd != nullptr && ::IsWindow(hwnd)) {
        ::GetWindowThreadProcessId(hwnd, &pid);
    }
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        const std::wstring cls = QueryWindowClassNameSafe(hwnd);
        if (cls == L"ApplicationFrameWindow") {
            ChildCoreWindowSearchContext search_ctx{};
            search_ctx.host_pid = pid;
            ::EnumChildWindows(
                hwnd, &FindUwpChildCoreWindowProc, reinterpret_cast<LPARAM>(&search_ctx));
            if (search_ctx.resolved_child_pid != 0) {
                return search_ctx.resolved_child_pid;
            }
        }
    }
    return pid;
}

std::wstring WindowTracker::QueryProcessImagePath(DWORD process_id, HWND hwnd) {
    if (process_id == 0 && hwnd != nullptr) {
        ::GetWindowThreadProcessId(hwnd, &process_id);
    }
    if (process_id == 0) {
        return {};
    }

    auto query_pid_path = [](DWORD pid) -> std::wstring {
        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc) {
            return {};
        }
        wchar_t path_buf[MAX_PATH * 2]{};
        DWORD size = static_cast<DWORD>(std::size(path_buf));
        std::wstring result;
        if (::QueryFullProcessImageNameW(proc, 0, path_buf, &size) != FALSE && size > 0) {
            result.assign(path_buf, size);
        }
        ::CloseHandle(proc);
        return result;
    };

    std::wstring path = query_pid_path(process_id);

    // If hosted inside ApplicationFrameHost.exe, penetrate to child CoreWindow process
    if (hwnd != nullptr && EndsWithCaseInsensitive(path, L"\\applicationframehost.exe")) {
        ChildCoreWindowSearchContext search_ctx{};
        search_ctx.host_pid = process_id;
        ::EnumChildWindows(hwnd, &FindUwpChildCoreWindowProc, reinterpret_cast<LPARAM>(&search_ctx));
        if (search_ctx.resolved_child_pid != 0) {
            std::wstring child_path = query_pid_path(search_ctx.resolved_child_pid);
            if (!child_path.empty()) {
                return child_path;
            }
        }
    }

    return path;
}

std::wstring WindowTracker::QueryWindowAumid(HWND hwnd, DWORD process_id) {
    if (hwnd != nullptr && ::IsWindow(hwnd) && !::IsHungAppWindow(hwnd)) {
        // 1. Query explicit window property store PKEY_AppUserModel_ID (skip if hung)
        Microsoft::WRL::ComPtr<IPropertyStore> prop_store;
        if (SUCCEEDED(::SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&prop_store))) &&
            prop_store != nullptr) {
            PROPVARIANT pv{};
            ::PropVariantInit(&pv);
            if (SUCCEEDED(prop_store->GetValue(PKEY_AppUserModel_ID, &pv))) {
                std::wstring aumid;
                if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
                    aumid = pv.pwszVal;
                }
                ::PropVariantClear(&pv);
                if (!aumid.empty()) {
                    return aumid;
                }
            }
            ::PropVariantClear(&pv);
        }
    }

    if (process_id == 0 && hwnd != nullptr) {
        ::GetWindowThreadProcessId(hwnd, &process_id);
    }

    std::wstring aumid = QueryProcessPackageAumid(process_id);
    if (!aumid.empty()) {
        return aumid;
    }

    // Check child CoreWindow process for UWP apps hosted in ApplicationFrameHost.exe
    const std::wstring cls = (hwnd != nullptr) ? QueryWindowClassNameSafe(hwnd) : std::wstring{};
    if (hwnd != nullptr && cls == L"ApplicationFrameWindow") {
        ChildCoreWindowSearchContext search_ctx{};
        search_ctx.host_pid = process_id;
        ::EnumChildWindows(hwnd, &FindUwpChildCoreWindowProc, reinterpret_cast<LPARAM>(&search_ctx));
        if (search_ctx.resolved_child_pid != 0) {
            aumid = QueryProcessPackageAumid(search_ctx.resolved_child_pid);
        }
        if (aumid.empty() &&
            search_ctx.resolved_child_hwnd != nullptr &&
            !::IsHungAppWindow(search_ctx.resolved_child_hwnd)) {
            Microsoft::WRL::ComPtr<IPropertyStore> child_store;
            if (SUCCEEDED(::SHGetPropertyStoreForWindow(
                    search_ctx.resolved_child_hwnd, IID_PPV_ARGS(&child_store))) &&
                child_store != nullptr) {
                PROPVARIANT pv{};
                ::PropVariantInit(&pv);
                if (SUCCEEDED(child_store->GetValue(PKEY_AppUserModel_ID, &pv))) {
                    if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
                        aumid = pv.pwszVal;
                    }
                }
                ::PropVariantClear(&pv);
            }
        }
    }

    // Check if the window belongs to LiteShell's own FileExplorerWindow / SettingsWnd
    if (aumid.empty() && process_id == ::GetCurrentProcessId()) {
        if (cls.find(L"FileExplorer") != std::wstring::npos ||
            cls.find(L"FileManager") != std::wstring::npos) {
            return kFileManagerAumid;
        }
        if (cls.find(L"SettingsWnd") != std::wstring::npos) {
            return kSettingsAumid;
        }
    }

    return aumid;
}

HICON WindowTracker::QueryWindowHIconHandle(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return nullptr;
    }

    HICON hicon = nullptr;
    const bool is_hung = (::IsHungAppWindow(hwnd) != FALSE);
    DWORD_PTR res = 0;

    if (!is_hung &&
        ::SendMessageTimeoutW(
            hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 40, &res) != 0 &&
        res != 0) {
        hicon = reinterpret_cast<HICON>(res);
    }

    if (hicon == nullptr) {
        hicon = reinterpret_cast<HICON>(::GetClassLongPtrW(hwnd, GCLP_HICON));
    }

    if (hicon == nullptr && !is_hung &&
        ::SendMessageTimeoutW(
            hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 40, &res) != 0 &&
        res != 0) {
        hicon = reinterpret_cast<HICON>(res);
    }

    if (hicon == nullptr) {
        hicon = reinterpret_cast<HICON>(::GetClassLongPtrW(hwnd, GCLP_HICONSM));
    }

    return hicon;
}

os::DecodedIconBitmap WindowTracker::QueryWindowRuntimeIcon(HWND hwnd) noexcept {
    const HICON hicon = QueryWindowHIconHandle(hwnd);
    if (hicon == nullptr) {
        return {};
    }
    return os::TrayProtocolParser::ExtractIconBgraPixels(hicon);
}

std::string WindowTracker::ComputeGroupKey(
    std::wstring_view aumid,
    std::wstring_view exe_or_target_path,
    HWND fallback_hwnd) {
    if (!aumid.empty()) {
        return FormatHashHex64(HashNormalizedPathFnv1a64(aumid));
    }
    if (!exe_or_target_path.empty()) {
        return FormatHashHex64(HashNormalizedPathFnv1a64(exe_or_target_path));
    }
    const uint64_t hwnd_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fallback_hwnd));
    return FormatHashHex64(hwnd_val ^ kFnv1aOffsetBasis64);
}

} // namespace liteshell::modules::taskbar
