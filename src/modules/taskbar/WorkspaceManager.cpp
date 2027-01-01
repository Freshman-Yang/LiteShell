#include "modules/taskbar/WorkspaceManager.h"

#include "common/Constants.h"
#include "common/I18n.h"
#include "common/Logger.h"
#include "modules/taskbar/WindowTracker.h"
#include "os/system/UiAccessClient.h"
#include "os/window/ShellHooks.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>
#include <tlhelp32.h>

namespace liteshell::modules::taskbar {

namespace {

[[nodiscard]] bool IsEligibleOwnedPopupForWorkspace(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd)) {
        return false;
    }
    if (::GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return false;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0) {
        return false;
    }
    wchar_t cls[128]{};
    const int len = ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    if (len > 0 && os::ShellHooks::IsShellOwnedClass(std::wstring_view(cls, static_cast<size_t>(len)))) {
        return false;
    }
    return true;
}

[[nodiscard]] std::string WideToUtf8Simple(std::wstring_view ws) {
    if (ws.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] std::wstring Utf8ToWideSimple(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

[[nodiscard]] DWORD QueryProcessIntegrityRid(HANDLE proc) noexcept {
    if (proc == nullptr) {
        return SECURITY_MANDATORY_MEDIUM_RID;
    }
    HANDLE token = nullptr;
    if (::OpenProcessToken(proc, TOKEN_QUERY, &token) == FALSE || token == nullptr) {
        return (::GetLastError() == ERROR_ACCESS_DENIED)
                   ? SECURITY_MANDATORY_SYSTEM_RID
                   : SECURITY_MANDATORY_MEDIUM_RID;
    }
    DWORD rid = SECURITY_MANDATORY_MEDIUM_RID;
    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &needed);
    if (needed > 0 && needed <= 1024) {
        std::vector<BYTE> buf(needed);
        auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
        if (::GetTokenInformation(token, TokenIntegrityLevel, tml, needed, &needed) != FALSE &&
            tml->Label.Sid != nullptr) {
            const UCHAR sub_count = *::GetSidSubAuthorityCount(tml->Label.Sid);
            if (sub_count > 0) {
                rid = *::GetSidSubAuthority(tml->Label.Sid, sub_count - 1);
            }
        }
    }
    ::CloseHandle(token);
    return rid;
}

[[nodiscard]] bool QueryCurrentProcessHasUIAccess() noexcept {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE || token == nullptr) {
        return false;
    }
    DWORD uiaccess = 0;
    DWORD needed = 0;
    const BOOL ok = ::GetTokenInformation(
        token, TokenUIAccess, &uiaccess, sizeof(uiaccess), &needed);
    ::CloseHandle(token);
    return ok != FALSE && uiaccess != 0;
}

[[nodiscard]] bool IsWindowResponsiveQuick(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || ::IsHungAppWindow(hwnd)) {
        return false;
    }
    DWORD_PTR probe_res = 0;
    ::SetLastError(0);
    if (::SendMessageTimeoutW(
            hwnd,
            WM_NULL,
            0,
            0,
            SMTO_ABORTIFHUNG | SMTO_NORMAL,
            25,
            &probe_res) != 0) {
        return true;
    }
    // From Medium IL, UIPI rejects WM_NULL to High-IL windows with ERROR_ACCESS_DENIED;
    // IsHungAppWindow(hwnd) above has already verified the window is responsive.
    return ::GetLastError() == ERROR_ACCESS_DENIED;
}

void FocusDesktopWithFallback(HWND desktop_hwnd) noexcept {
    if (desktop_hwnd == nullptr || !::IsWindow(desktop_hwnd)) {
        return;
    }
    if (!::SetForegroundWindow(desktop_hwnd)) {
        (void)os::uiaccess::ActivateWindowViaHelper(desktop_hwnd);
    }
}

[[nodiscard]] std::wstring StripExtendedPrefix(std::wstring_view path) {
    if (path.size() >= 4 && path.compare(0, 4, L"\\\\?\\") == 0) {
        return std::wstring(path.substr(4));
    }
    return std::wstring(path);
}

[[nodiscard]] bool EqualsPathIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.empty() || b.empty()) {
        return false;
    }
    if (a.size() >= 4 && a.compare(0, 4, L"\\\\?\\") == 0) {
        a.remove_prefix(4);
    }
    if (b.size() >= 4 && b.compare(0, 4, L"\\\\?\\") == 0) {
        b.remove_prefix(4);
    }
    if (a.size() != b.size()) {
        return false;
    }
    return ::_wcsnicmp(a.data(), b.data(), a.size()) == 0;
}

[[nodiscard]] std::wstring ExtractExeBaseName(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    return std::wstring((slash != std::wstring_view::npos) ? path.substr(slash + 1) : path);
}

[[nodiscard]] uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return ui.QuadPart;
}

[[nodiscard]] DWORD FindRecentlySpawnedMatchingPid(
    const std::wstring& normalized_exe_path,
    const std::wstring& exe_base_name,
    DWORD exclude_pid,
    uint64_t min_creation_ft_100ns) noexcept {
    if (normalized_exe_path.empty() || exe_base_name.empty()) {
        return 0;
    }
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD best_pid = 0;
    uint64_t best_create_ft = 0;
    if (::Process32FirstW(snap, &pe) != FALSE) {
        do {
            if (pe.th32ProcessID == 0 ||
                pe.th32ProcessID == exclude_pid ||
                pe.th32ParentProcessID == exclude_pid) {
                continue;
            }
            if (::_wcsicmp(pe.szExeFile, exe_base_name.c_str()) != 0) {
                continue;
            }
            HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (hp == nullptr) {
                continue;
            }
            FILETIME create_ft{}, exit_ft{}, kernel_ft{}, user_ft{};
            const bool got_times = (::GetProcessTimes(hp, &create_ft, &exit_ft, &kernel_ft, &user_ft) != FALSE);
            wchar_t img[MAX_PATH * 4]{};
            DWORD img_len = static_cast<DWORD>(std::size(img));
            const bool got_img = (::QueryFullProcessImageNameW(hp, 0, img, &img_len) != FALSE && img_len > 0);
            ::CloseHandle(hp);
            if (!got_times || !got_img) {
                continue;
            }
            const uint64_t cft = FileTimeToU64(create_ft);
            if (cft >= min_creation_ft_100ns &&
                EqualsPathIgnoreCase(std::wstring_view(img, img_len), normalized_exe_path) &&
                cft >= best_create_ft) {
                best_create_ft = cft;
                best_pid = pe.th32ProcessID;
            }
        } while (::Process32NextW(snap, &pe) != FALSE);
    }
    ::CloseHandle(snap);
    return best_pid;
}

} // namespace

WorkspaceManager::~WorkspaceManager() noexcept {
    Shutdown(false);
}

bool WorkspaceManager::Initialize(const ShellHostContext& ctx, WindowTracker* window_tracker) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;
    self_il_rid_ = QueryProcessIntegrityRid(::GetCurrentProcess());
    self_has_uiaccess_ = QueryCurrentProcessHasUIAccess();
    last_uiaccess_helper_connected_ = os::uiaccess::IsHelperConnected();
    workspaces_.clear();
    window_workspace_map_.clear();
    pinned_all_hwnds_.clear();
    elevated_sticky_hwnds_.clear();
    parked_hidden_hwnds_.clear();
    recently_shown_hwnds_.clear();
    parked_owned_hwnds_.clear();
    pid_elevated_cache_.clear();
    pending_deferred_adopts_.clear();
    CancelSingleInstanceLaunchWatch();
    dispatch_bridge_ = std::make_shared<DispatchBridge>();
    dispatch_bridge_->bus = ctx_.eventBus;
    dispatch_bridge_->owner = this;
    switch_depth_ = 0;
    last_pid_cache_prune_tick_ = ::GetTickCount64();

    WorkspaceDescriptor first{};
    first.id = 1;
    first.name = FormatDefaultWorkspaceName(1);
    workspaces_.push_back(std::move(first));
    active_workspace_id_ = 1;
    next_workspace_id_ = 2;

    if (!shm_writer_.Initialize()) {
        LS_LOG_WARN("WorkspaceManager", "Failed to initialize Watchdog workspace recovery shared memory");
    }

    initialized_ = true;
    return true;
}

void WorkspaceManager::Shutdown(bool keep_hidden_for_polite_restart) noexcept {
    if (!initialized_) {
        return;
    }
    initialized_ = false;
    CancelSingleInstanceLaunchWatch();
    if (dispatch_bridge_) {
        std::scoped_lock lock(dispatch_bridge_->mutex);
        dispatch_bridge_->alive.store(false, std::memory_order_release);
        dispatch_bridge_->bus = nullptr;
        dispatch_bridge_->owner = nullptr;
    }
    dispatch_bridge_.reset();
    pending_deferred_adopts_.clear();
    state_changed_cb_ = nullptr;
    before_leave_cb_ = nullptr;

    if (keep_hidden_for_polite_restart) {
        SyncRecoverySharedMemory();
        shm_writer_.Shutdown(false);
    } else {
        RestoreAllHiddenWindowsForShutdown();
    }

    workspaces_.clear();
    window_workspace_map_.clear();
    pinned_all_hwnds_.clear();
    elevated_sticky_hwnds_.clear();
    last_uiaccess_helper_connected_ = false;
    parked_hidden_hwnds_.clear();
    recently_shown_hwnds_.clear();
    parked_owned_hwnds_.clear();
    pid_elevated_cache_.clear();
    window_tracker_ = nullptr;
    ctx_ = {};
}

std::wstring WorkspaceManager::FormatDefaultWorkspaceName(uint32_t ordinal) const {
    return std::vformat(
        Tr(StringId::WorkspaceDefaultNameFmt),
        std::make_wformat_args(ordinal));
}

size_t WorkspaceManager::GetActiveWorkspaceIndex() const noexcept {
    for (size_t i = 0; i < workspaces_.size(); ++i) {
        if (workspaces_[i].id == active_workspace_id_) {
            return i;
        }
    }
    return 0;
}

const WorkspaceDescriptor* WorkspaceManager::FindWorkspace(uint32_t id) const noexcept {
    for (const auto& ws : workspaces_) {
        if (ws.id == id) {
            return &ws;
        }
    }
    return nullptr;
}

std::wstring WorkspaceManager::FormatWorkspaceOsdLabel(uint32_t id) const {
    const size_t total = workspaces_.size();
    for (size_t i = 0; i < total; ++i) {
        if (workspaces_[i].id == id) {
            const std::wstring& name = workspaces_[i].name;
            if (total > 1) {
                return std::format(L"{} ({}/{})", name, i + 1, total);
            }
            return name;
        }
    }
    return FormatDefaultWorkspaceName(1);
}

bool WorkspaceManager::IsProcessElevatedCached(DWORD pid) {
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return false;
    }
    if (auto it = pid_elevated_cache_.find(pid); it != pid_elevated_cache_.end()) {
        return it->second;
    }
    if (pid_elevated_cache_.size() > 512) {
        pid_elevated_cache_.clear();
    }

    bool is_elevated = false;
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        is_elevated = (::GetLastError() == ERROR_ACCESS_DENIED);
    } else {
        const DWORD target_rid = QueryProcessIntegrityRid(proc);
        is_elevated = (target_rid > self_il_rid_);
        ::CloseHandle(proc);
    }

    pid_elevated_cache_.emplace(pid, is_elevated);
    return is_elevated;
}

void WorkspaceManager::SyncUiAccessHelperState() noexcept {
    const bool connected = os::uiaccess::IsHelperConnected();
    if (connected && !last_uiaccess_helper_connected_) {
        // UIAccess helper just connected (e.g. shortly after Host startup or after a helper
        // reconnect). Clear any earlier fallback sticky entries so existing elevated windows
        // immediately participate in virtual desktop switching.
        elevated_sticky_hwnds_.clear();
    }
    last_uiaccess_helper_connected_ = connected;
}

bool WorkspaceManager::IsWindowElevatedSticky(HWND hwnd) {
    SyncUiAccessHelperState();
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    if (elevated_sticky_hwnds_.find(hwnd) != elevated_sticky_hwnds_.end()) {
        return true;
    }
    // When Host runs with UIAccess=1 or the UIAccess helper is connected, cross-UIPI
    // window visibility control is available; only windows that actually fail SetWindowPos
    // with ERROR_ACCESS_DENIED become sticky.
    if (self_has_uiaccess_ || last_uiaccess_helper_connected_) {
        return false;
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    // Do NOT permanently insert into elevated_sticky_hwnds_ while the helper is simply not
    // connected yet (e.g. during the ~100ms Host startup window before LiteShell.UIAccess.exe
    // completes its handshake); report sticky dynamically so pre-existing admin windows become
    // switchable the instant the helper connects.
    return (pid != 0 && IsProcessElevatedCached(pid));
}

uint32_t WorkspaceManager::AssignWindowIfUnassigned(HWND hwnd) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return active_workspace_id_;
    }
    (void)IsWindowElevatedSticky(hwnd);
    if (auto it = window_workspace_map_.find(hwnd); it != window_workspace_map_.end()) {
        if (FindWorkspace(it->second) != nullptr) {
            return it->second;
        }
        it->second = active_workspace_id_;
        return active_workspace_id_;
    }
    window_workspace_map_.emplace(hwnd, active_workspace_id_);
    return active_workspace_id_;
}

uint32_t WorkspaceManager::GetWindowWorkspaceId(HWND hwnd) const noexcept {
    if (hwnd == nullptr) {
        return active_workspace_id_;
    }
    if (auto it = window_workspace_map_.find(hwnd); it != window_workspace_map_.end()) {
        return it->second;
    }
    return active_workspace_id_;
}

bool WorkspaceManager::IsWindowPinnedAllWorkspaces(HWND hwnd) const noexcept {
    return hwnd != nullptr &&
           (pinned_all_hwnds_.find(hwnd) != pinned_all_hwnds_.end() ||
            elevated_sticky_hwnds_.find(hwnd) != elevated_sticky_hwnds_.end());
}

bool WorkspaceManager::IsWindowVisibleOnWorkspace(HWND hwnd, uint32_t workspace_id) const noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    if (IsWindowPinnedAllWorkspaces(hwnd)) {
        return true;
    }
    if (auto it = window_workspace_map_.find(hwnd); it != window_workspace_map_.end()) {
        return it->second == workspace_id;
    }
    return workspace_id == active_workspace_id_;
}

bool WorkspaceManager::IsWindowVisibleOnActiveWorkspace(HWND hwnd) const noexcept {
    return IsWindowVisibleOnWorkspace(hwnd, active_workspace_id_);
}

bool WorkspaceManager::IsWindowParkedHidden(HWND hwnd) const noexcept {
    return hwnd != nullptr && parked_hidden_hwnds_.find(hwnd) != parked_hidden_hwnds_.end();
}

bool WorkspaceManager::IsWindowRecentlyShown(HWND hwnd) const noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    const auto it = recently_shown_hwnds_.find(hwnd);
    if (it == recently_shown_hwnds_.end()) {
        return false;
    }
    const uint64_t now_tick = ::GetTickCount64();
    return (now_tick >= it->second) && ((now_tick - it->second) < kRecentShowWindowMs);
}

bool WorkspaceManager::IsWindowProtectedFromEviction(HWND hwnd) const noexcept {
    return IsWindowParkedHidden(hwnd) || IsWindowRecentlyShown(hwnd);
}

std::vector<HWND> WorkspaceManager::GetParkedHiddenHwnds() const {
    std::vector<HWND> result;
    result.reserve(parked_hidden_hwnds_.size());
    for (const auto& [hwnd, _] : parked_hidden_hwnds_) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            result.push_back(hwnd);
        }
    }
    return result;
}

std::vector<HWND> WorkspaceManager::GetRecentlyShownHwnds() const {
    std::vector<HWND> result;
    result.reserve(recently_shown_hwnds_.size());
    const uint64_t now_tick = ::GetTickCount64();
    for (const auto& [hwnd, tick] : recently_shown_hwnds_) {
        if (hwnd != nullptr && ::IsWindow(hwnd) &&
            now_tick >= tick && (now_tick - tick) < kRecentShowWindowMs) {
            result.push_back(hwnd);
        }
    }
    return result;
}

size_t WorkspaceManager::CountWindowsOnWorkspace(uint32_t workspace_id) const noexcept {
    if (window_tracker_ != nullptr) {
        return window_tracker_->CountWindowsForWorkspace(workspace_id);
    }
    size_t count = 0;
    for (const auto& [hwnd, ws_id] : window_workspace_map_) {
        if (::IsWindow(hwnd) && (ws_id == workspace_id || IsWindowPinnedAllWorkspaces(hwnd))) {
            ++count;
        }
    }
    return count;
}

bool WorkspaceManager::SetWindowVisibilityAsync(HWND hwnd, bool visible) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    const UINT flags = (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) |
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                       SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
    return os::uiaccess::SetWindowPosWithFallback(hwnd, nullptr, 0, 0, 0, 0, flags);
}

bool WorkspaceManager::SetWindowVisibilitySyncIfResponsive(HWND hwnd, bool visible) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    UINT flags = (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) |
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
    if (!IsWindowResponsiveQuick(hwnd)) {
        flags |= SWP_ASYNCWINDOWPOS;
    }
    return os::uiaccess::SetWindowPosWithFallback(hwnd, nullptr, 0, 0, 0, 0, flags);
}

void WorkspaceManager::EnsureWindowShownForActivation(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    if (IsWindowParkedHidden(hwnd)) {
        ShowWindowAndOwned(hwnd, true);
        SyncRecoverySharedMemory();
    } else if (!::IsWindowVisible(hwnd)) {
        (void)SetWindowVisibilitySyncIfResponsive(hwnd, true);
    }
}

std::vector<HWND> WorkspaceManager::CollectVisibleOwnedPopups(
    const std::unordered_set<HWND>& root_hwnds) const {
    struct EnumCtx {
        const std::unordered_set<HWND>* roots = nullptr;
        std::vector<HWND> result;
    };
    EnumCtx ectx{&root_hwnds, {}};

    ::EnumWindows(
        [](HWND wnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (!IsEligibleOwnedPopupForWorkspace(wnd)) {
                return TRUE;
            }
            if (c->roots->find(wnd) != c->roots->end()) {
                return TRUE;
            }
            HWND cur = ::GetWindow(wnd, GW_OWNER);
            for (int depth = 0; depth < 8 && cur != nullptr; ++depth) {
                if (c->roots->find(cur) != c->roots->end()) {
                    c->result.push_back(wnd);
                    break;
                }
                cur = ::GetWindow(cur, GW_OWNER);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ectx));

    return ectx.result;
}

void WorkspaceManager::HideWindowAndOwned(
    HWND root_hwnd,
    const std::vector<HWND>& owned_popups,
    uint64_t now_tick) noexcept {
    if (root_hwnd == nullptr || !::IsWindow(root_hwnd)) {
        return;
    }
    // Hide owned popups BEFORE their owner root to avoid transient Z-order / activation artifacts.
    std::vector<HWND> newly_hidden_owned;
    if (!owned_popups.empty()) {
        newly_hidden_owned.reserve(owned_popups.size());
        for (HWND owned : owned_popups) {
            if (owned != nullptr && ::IsWindow(owned) && ::IsWindowVisible(owned)) {
                if (SetWindowVisibilityAsync(owned, false)) {
                    newly_hidden_owned.push_back(owned);
                }
            }
        }
    }
    // Mark parked BEFORE SetWindowPos so synchronous same-thread notifications
    // (e.g. LiteShell's own Settings / FileExplorer windows) recognize intentional parking.
    parked_hidden_hwnds_[root_hwnd] = now_tick;
    recently_shown_hwnds_.erase(root_hwnd);
    if (!SetWindowVisibilityAsync(root_hwnd, false)) {
        const DWORD err = ::GetLastError();
        parked_hidden_hwnds_.erase(root_hwnd);
        // Roll back any owned popups we hid if hiding the root failed.
        for (HWND owned : newly_hidden_owned) {
            if (owned != nullptr && ::IsWindow(owned)) {
                (void)SetWindowVisibilityAsync(owned, true);
            }
        }
        if (err == ERROR_ACCESS_DENIED) {
            // UIPI or protected window refused hide: treat as sticky so it stays tracked & visible
            elevated_sticky_hwnds_.insert(root_hwnd);
        }
        return;
    }
    if (!newly_hidden_owned.empty()) {
        std::vector<HWND>& bucket = parked_owned_hwnds_[root_hwnd];
        for (HWND owned : newly_hidden_owned) {
            if (std::find(bucket.begin(), bucket.end(), owned) == bucket.end()) {
                bucket.push_back(owned);
            }
        }
    }
}

void WorkspaceManager::ShowWindowAndOwned(HWND root_hwnd, bool sync_if_responsive) noexcept {
    parked_hidden_hwnds_.erase(root_hwnd);
    if (root_hwnd != nullptr && ::IsWindow(root_hwnd)) {
        recently_shown_hwnds_[root_hwnd] = ::GetTickCount64();
        if (sync_if_responsive) {
            (void)SetWindowVisibilitySyncIfResponsive(root_hwnd, true);
        } else {
            (void)SetWindowVisibilityAsync(root_hwnd, true);
        }
    }
    if (auto it = parked_owned_hwnds_.find(root_hwnd); it != parked_owned_hwnds_.end()) {
        for (HWND owned : it->second) {
            if (owned != nullptr && ::IsWindow(owned)) {
                if (sync_if_responsive) {
                    (void)SetWindowVisibilitySyncIfResponsive(owned, true);
                } else {
                    (void)SetWindowVisibilityAsync(owned, true);
                }
            }
        }
        parked_owned_hwnds_.erase(it);
    }
}

void WorkspaceManager::SyncRecoverySharedMemory() noexcept {
    std::vector<HWND> flat;
    flat.reserve(parked_hidden_hwnds_.size() + parked_owned_hwnds_.size() * 2);
    for (const auto& [hwnd, _] : parked_hidden_hwnds_) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            flat.push_back(hwnd);
        }
    }
    for (const auto& [root, owned_list] : parked_owned_hwnds_) {
        (void)root;
        for (HWND owned : owned_list) {
            if (owned != nullptr && ::IsWindow(owned)) {
                flat.push_back(owned);
            }
        }
    }
    shm_writer_.WriteHiddenHwnds(flat);
}

void WorkspaceManager::PublishWorkspaceStateChanged(bool show_osd) const {
    const size_t active_idx = GetActiveWorkspaceIndex();
    const std::wstring active_name =
        (active_idx < workspaces_.size()) ? workspaces_[active_idx].name : FormatDefaultWorkspaceName(1);

    if (ctx_.eventBus) {
        events::WorkspaceStateChangedEvent ev{};
        ev.activeWorkspaceId = active_workspace_id_;
        ev.activeWorkspaceIndex = static_cast<uint32_t>(active_idx);
        ev.workspaceCount = static_cast<uint32_t>(workspaces_.size());
        ev.activeWorkspaceName = active_name;
        ctx_.eventBus->Publish(ev);

        if (show_osd) {
            events::ShowMiniOsdEvent osd{};
            osd.kind = events::MiniOsdKind::Workspace;
            osd.messageText = FormatWorkspaceOsdLabel(active_workspace_id_);
            osd.durationMs = 950;
            ctx_.eventBus->Publish(osd);
        }
    }
}

uint32_t WorkspaceManager::CreateWorkspace(bool switch_to, bool show_osd) {
    if (!initialized_ || IsSwitching()) {
        return 0;
    }
    if (workspaces_.size() >= kMaxWorkspaces) {
        if (show_osd) {
            PublishWorkspaceStateChanged(true);
        }
        return 0;
    }

    WorkspaceDescriptor ws{};
    ws.id = next_workspace_id_++;
    uint32_t ordinal = 1;
    for (; ordinal <= static_cast<uint32_t>(kMaxWorkspaces + 1); ++ordinal) {
        const std::wstring candidate = FormatDefaultWorkspaceName(ordinal);
        const bool in_use = std::any_of(
            workspaces_.begin(),
            workspaces_.end(),
            [&candidate](const WorkspaceDescriptor& existing) {
                return existing.name == candidate;
            });
        if (!in_use) {
            ws.name = candidate;
            break;
        }
    }
    if (ws.name.empty()) {
        ws.name = FormatDefaultWorkspaceName(ws.id);
    }
    const uint32_t created_id = ws.id;
    workspaces_.push_back(std::move(ws));

    if (switch_to) {
        (void)SwitchToWorkspace(created_id, show_osd);
    } else {
        if (state_changed_cb_) {
            state_changed_cb_();
        }
        PublishWorkspaceStateChanged(show_osd);
    }
    return created_id;
}

bool WorkspaceManager::CloseWorkspacesInto(
    const std::unordered_set<uint32_t>& close_ids,
    uint32_t fallback_id,
    bool show_osd,
    bool restore_focus) {
    if (!initialized_ || IsSwitching() || close_ids.empty() || workspaces_.size() <= 1) {
        return false;
    }
    if (close_ids.find(fallback_id) != close_ids.end()) {
        return false;
    }

    size_t fallback_idx = workspaces_.size();
    size_t actual_close_count = 0;
    for (size_t i = 0; i < workspaces_.size(); ++i) {
        const uint32_t id = workspaces_[i].id;
        if (id == fallback_id) {
            fallback_idx = i;
        } else if (close_ids.find(id) != close_ids.end()) {
            ++actual_close_count;
        }
    }
    if (fallback_idx >= workspaces_.size() || actual_close_count == 0 ||
        actual_close_count >= workspaces_.size()) {
        return false;
    }

    const bool closing_active = (close_ids.find(active_workspace_id_) != close_ids.end());
    const bool collapsing_to_single = (workspaces_.size() - actual_close_count == 1);

    // Reassign all windows belonging to any closed workspace into fallback_id (never close user windows)
    std::vector<HWND> inherited_windows;
    for (auto& [hwnd, ws_id] : window_workspace_map_) {
        if (close_ids.find(ws_id) != close_ids.end()) {
            ws_id = fallback_id;
            inherited_windows.push_back(hwnd);
        }
    }

    if (closing_active) {
        // Show fallback_id's parked windows (including parked windows inherited from inactive closed
        // workspaces) while keeping previously active windows visible on fallback_id.
        {
            ScopedSwitchGuard switch_guard(switch_depth_);
            std::vector<HWND> fallback_parked;
            std::unordered_set<HWND> fallback_parked_set;
            for (const auto& [hwnd, ws_id] : window_workspace_map_) {
                if (ws_id == fallback_id && IsWindowParkedHidden(hwnd)) {
                    if (fallback_parked_set.insert(hwnd).second) {
                        fallback_parked.push_back(hwnd);
                    }
                }
            }
            if (collapsing_to_single) {
                for (const auto& [hwnd, _] : parked_hidden_hwnds_) {
                    if (fallback_parked_set.insert(hwnd).second) {
                        fallback_parked.push_back(hwnd);
                    }
                }
            }
            HWND focus_target = workspaces_[fallback_idx].last_active_hwnd;
            const bool focus_in_parked =
                (focus_target != nullptr &&
                 fallback_parked_set.find(focus_target) != fallback_parked_set.end());
            if (focus_target != nullptr &&
                (!::IsWindow(focus_target) || ::IsIconic(focus_target) ||
                 (!focus_in_parked && !::IsWindowVisible(focus_target)))) {
                focus_target = nullptr;
            }
            for (HWND h : fallback_parked) {
                ShowWindowAndOwned(h, restore_focus && (h == focus_target));
            }
            active_workspace_id_ = fallback_id;
            std::erase_if(workspaces_, [&close_ids](const WorkspaceDescriptor& ws) noexcept {
                return close_ids.find(ws.id) != close_ids.end();
            });
            if (restore_focus) {
                if (focus_target == nullptr && window_tracker_ != nullptr) {
                    focus_target = window_tracker_->FindTopWindowForWorkspace(fallback_id, nullptr, false);
                }
                if (focus_target != nullptr) {
                    if (!::IsWindowVisible(focus_target)) {
                        (void)SetWindowVisibilitySyncIfResponsive(focus_target, true);
                    }
                    (void)os::ShellHooks::ActivateWindowWithModalFallback(focus_target);
                } else {
                    HWND desktop_hwnd = ::GetShellWindow();
                    if (desktop_hwnd == nullptr || !::IsWindow(desktop_hwnd)) {
                        desktop_hwnd = ::FindWindowW(kDesktopWindowClass, nullptr);
                    }
                    if (desktop_hwnd != nullptr && ::IsWindow(desktop_hwnd)) {
                        FocusDesktopWithFallback(desktop_hwnd);
                    }
                }
            }
        }
        SyncRecoverySharedMemory();
        if (window_tracker_) {
            window_tracker_->InvalidateShowDesktopSnapshot();
        }
    } else {
        // Closing only inactive workspaces: if fallback_id IS the active workspace, unhide inherited windows!
        if (fallback_id == active_workspace_id_) {
            std::vector<HWND> to_unhide;
            std::unordered_set<HWND> to_unhide_set;
            for (HWND h : inherited_windows) {
                if (IsWindowParkedHidden(h) && to_unhide_set.insert(h).second) {
                    to_unhide.push_back(h);
                }
            }
            if (collapsing_to_single) {
                for (const auto& [hwnd, _] : parked_hidden_hwnds_) {
                    if (to_unhide_set.insert(hwnd).second) {
                        to_unhide.push_back(hwnd);
                    }
                }
            }
            {
                ScopedSwitchGuard switch_guard(switch_depth_);
                for (HWND h : to_unhide) {
                    ShowWindowAndOwned(h);
                }
            }
            SyncRecoverySharedMemory();
            if (window_tracker_) {
                window_tracker_->InvalidateShowDesktopSnapshot();
            }
        }
        std::erase_if(workspaces_, [&close_ids](const WorkspaceDescriptor& ws) noexcept {
            return close_ids.find(ws.id) != close_ids.end();
        });
    }

    if (state_changed_cb_) {
        state_changed_cb_();
    }
    PublishWorkspaceStateChanged(show_osd);
    return true;
}

bool WorkspaceManager::CloseWorkspace(uint32_t workspace_id, bool show_osd, bool restore_focus) {
    if (!initialized_ || IsSwitching() || workspaces_.size() <= 1) {
        return false;
    }

    size_t target_idx = workspaces_.size();
    for (size_t i = 0; i < workspaces_.size(); ++i) {
        if (workspaces_[i].id == workspace_id) {
            target_idx = i;
            break;
        }
    }
    if (target_idx >= workspaces_.size()) {
        return false;
    }

    const size_t fallback_idx = (target_idx > 0) ? (target_idx - 1) : 1;
    const uint32_t fallback_id = workspaces_[fallback_idx].id;
    std::unordered_set<uint32_t> close_ids{workspace_id};
    return CloseWorkspacesInto(close_ids, fallback_id, show_osd, restore_focus);
}

bool WorkspaceManager::CloseWorkspacesToRight(
    uint32_t anchor_workspace_id,
    bool show_osd,
    bool restore_focus) {
    if (!initialized_ || IsSwitching() || workspaces_.size() <= 1) {
        return false;
    }

    size_t anchor_idx = workspaces_.size();
    for (size_t i = 0; i < workspaces_.size(); ++i) {
        if (workspaces_[i].id == anchor_workspace_id) {
            anchor_idx = i;
            break;
        }
    }
    if (anchor_idx >= workspaces_.size() || anchor_idx + 1 >= workspaces_.size()) {
        return false;
    }

    std::unordered_set<uint32_t> close_ids;
    close_ids.reserve(workspaces_.size() - anchor_idx - 1);
    for (size_t i = anchor_idx + 1; i < workspaces_.size(); ++i) {
        close_ids.insert(workspaces_[i].id);
    }
    return CloseWorkspacesInto(close_ids, anchor_workspace_id, show_osd, restore_focus);
}

bool WorkspaceManager::CloseOtherWorkspaces(
    uint32_t keep_workspace_id,
    bool show_osd,
    bool restore_focus) {
    if (!initialized_ || IsSwitching() || workspaces_.size() <= 1) {
        return false;
    }

    bool found_keep = false;
    std::unordered_set<uint32_t> close_ids;
    close_ids.reserve(workspaces_.size() - 1);
    for (const auto& ws : workspaces_) {
        if (ws.id == keep_workspace_id) {
            found_keep = true;
        } else {
            close_ids.insert(ws.id);
        }
    }
    if (!found_keep || close_ids.empty()) {
        return false;
    }
    return CloseWorkspacesInto(close_ids, keep_workspace_id, show_osd, restore_focus);
}

bool WorkspaceManager::RenameWorkspace(uint32_t workspace_id, std::wstring new_name) {
    if (new_name.empty()) {
        return false;
    }
    for (auto& ws : workspaces_) {
        if (ws.id == workspace_id) {
            ws.name = std::move(new_name);
            if (state_changed_cb_) {
                state_changed_cb_();
            }
            PublishWorkspaceStateChanged(false);
            return true;
        }
    }
    return false;
}

bool WorkspaceManager::MoveWorkspace(uint32_t workspace_id, int32_t delta) {
    if (!initialized_ || IsSwitching() || delta == 0 || workspaces_.size() <= 1) {
        return false;
    }
    size_t idx = workspaces_.size();
    for (size_t i = 0; i < workspaces_.size(); ++i) {
        if (workspaces_[i].id == workspace_id) {
            idx = i;
            break;
        }
    }
    if (idx >= workspaces_.size()) {
        return false;
    }
    const int64_t next_signed = static_cast<int64_t>(idx) + static_cast<int64_t>(delta);
    if (next_signed < 0 || next_signed >= static_cast<int64_t>(workspaces_.size())) {
        return false;
    }
    const size_t next_idx = static_cast<size_t>(next_signed);
    if (idx < next_idx) {
        std::rotate(
            workspaces_.begin() + static_cast<ptrdiff_t>(idx),
            workspaces_.begin() + static_cast<ptrdiff_t>(idx + 1),
            workspaces_.begin() + static_cast<ptrdiff_t>(next_idx + 1));
    } else {
        std::rotate(
            workspaces_.begin() + static_cast<ptrdiff_t>(next_idx),
            workspaces_.begin() + static_cast<ptrdiff_t>(idx),
            workspaces_.begin() + static_cast<ptrdiff_t>(idx + 1));
    }
    if (state_changed_cb_) {
        state_changed_cb_();
    }
    PublishWorkspaceStateChanged(false);
    return true;
}

bool WorkspaceManager::SwitchRelative(int32_t delta, bool show_osd) {
    if (!initialized_ || delta == 0 || workspaces_.empty()) {
        return false;
    }
    const size_t cur_idx = GetActiveWorkspaceIndex();
    const int64_t next_signed = static_cast<int64_t>(cur_idx) + static_cast<int64_t>(delta);
    if (next_signed < 0 || next_signed >= static_cast<int64_t>(workspaces_.size())) {
        // Boundary hit: show current workspace OSD as gentle visual confirmation
        if (show_osd && workspaces_.size() > 1) {
            PublishWorkspaceStateChanged(true);
        }
        return false;
    }
    return SwitchToWorkspace(workspaces_[static_cast<size_t>(next_signed)].id, show_osd);
}

bool WorkspaceManager::SwitchToWorkspace(uint32_t target_workspace_id, bool show_osd) {
    if (!initialized_ || IsSwitching()) {
        return false;
    }
    if (target_workspace_id == active_workspace_id_) {
        return false;
    }

    auto find_ws_mut = [this](uint32_t id) noexcept -> WorkspaceDescriptor* {
        for (auto& ws : workspaces_) {
            if (ws.id == id) {
                return &ws;
            }
        }
        return nullptr;
    };

    if (find_ws_mut(target_workspace_id) == nullptr) {
        return false;
    }

    CancelSingleInstanceLaunchWatch();
    SyncUiAccessHelperState();

    // Prune dead handles without flushing SHM twice (we flush once at end of switch).
    PruneDeadWindows(/*sync_shm=*/false);

    // 1. Capture leaving workspace's last active foreground window
    HWND leaving_last_active = nullptr;
    if (WorkspaceDescriptor* leaving_ws = find_ws_mut(active_workspace_id_);
        leaving_ws != nullptr && window_tracker_ != nullptr) {
        const HWND fg = window_tracker_->ResolveEffectiveActiveWindow(::GetForegroundWindow());
        if (fg != nullptr && GetWindowWorkspaceId(fg) == leaving_ws->id) {
            leaving_ws->last_active_hwnd = fg;
        }
        leaving_last_active = leaving_ws->last_active_hwnd;
    }

    // 2. Partition windows to show vs hide
    const uint64_t partition_tick = ::GetTickCount64();
    std::vector<HWND> hwnds_to_hide;
    std::vector<HWND> hwnds_to_show;
    for (const auto& [hwnd, ws_id] : window_workspace_map_) {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            continue;
        }
        if (IsWindowPinnedAllWorkspaces(hwnd) || IsWindowElevatedSticky(hwnd)) {
            continue;
        }
        if (ws_id == active_workspace_id_) {
            // Skip already-minimized (WS_ICONIC) windows: they are already off-screen and
            // filtered by workspace_id in Taskbar / Alt+Tab / Win+Tab, while toggling
            // SWP_HIDEWINDOW -> SWP_SHOWWINDOW on an iconic window causes Win32k/DWM to
            // evict its hibernated live composition surface into a synthetic icon placeholder.
            if (!IsWindowParkedHidden(hwnd) && !::IsIconic(hwnd)) {
                bool visible_or_pending_show = (::IsWindowVisible(hwnd) != FALSE);
                if (!visible_or_pending_show) {
                    if (auto rit = recently_shown_hwnds_.find(hwnd);
                        rit != recently_shown_hwnds_.end() &&
                        (partition_tick - rit->second) < kRecentShowWindowMs) {
                        visible_or_pending_show = true;
                    }
                }
                if (visible_or_pending_show) {
                    hwnds_to_hide.push_back(hwnd);
                }
            }
        } else if (ws_id == target_workspace_id) {
            if (IsWindowParkedHidden(hwnd)) {
                hwnds_to_show.push_back(hwnd);
            }
        }
    }

    // Put leaving workspace's MRU foreground window first so before_leave_cb_ captures it first.
    if (leaving_last_active != nullptr) {
        if (auto it = std::find(hwnds_to_hide.begin(), hwnds_to_hide.end(), leaving_last_active);
            it != hwnds_to_hide.end() && it != hwnds_to_hide.begin()) {
            std::iter_swap(hwnds_to_hide.begin(), it);
        }
    }

    // Hold switch guard across before_leave_cb_ and visibility mutations to prevent re-entrancy.
    {
        ScopedSwitchGuard switch_guard(switch_depth_);

        if (before_leave_cb_) {
            before_leave_cb_(active_workspace_id_, hwnds_to_hide);
        }

        // Re-lookup target_ws by ID after callback in case workspaces_ changed defensively.
        WorkspaceDescriptor* target_ws = find_ws_mut(target_workspace_id);
        if (target_ws == nullptr) {
            return false;
        }

        // Collect owned popups for leaving windows BEFORE mutating visibility
        std::unordered_set<HWND> hide_root_set(hwnds_to_hide.begin(), hwnds_to_hide.end());
        const std::vector<HWND> all_owned_to_hide = CollectVisibleOwnedPopups(hide_root_set);
        std::unordered_map<HWND, std::vector<HWND>> owned_by_root;
        for (HWND owned : all_owned_to_hide) {
            HWND cur = ::GetWindow(owned, GW_OWNER);
            for (int depth = 0; depth < 8 && cur != nullptr; ++depth) {
                if (hide_root_set.find(cur) != hide_root_set.end()) {
                    owned_by_root[cur].push_back(owned);
                    break;
                }
                cur = ::GetWindow(cur, GW_OWNER);
            }
        }

        // Determine focus target on target workspace BEFORE unhiding so we can unhide it synchronously
        // (avoiding Win32k SetForegroundWindow rejection against async SWP_SHOWWINDOW).
        std::unordered_set<HWND> show_set(hwnds_to_show.begin(), hwnds_to_show.end());
        HWND focus_target = nullptr;
        if (target_ws->last_active_hwnd != nullptr &&
            ::IsWindow(target_ws->last_active_hwnd) &&
            !::IsIconic(target_ws->last_active_hwnd) &&
            IsWindowVisibleOnWorkspace(target_ws->last_active_hwnd, target_workspace_id) &&
            (show_set.find(target_ws->last_active_hwnd) != show_set.end() ||
             ::IsWindowVisible(target_ws->last_active_hwnd))) {
            focus_target = target_ws->last_active_hwnd;
        }
        if (focus_target == nullptr && window_tracker_ != nullptr) {
            focus_target = window_tracker_->FindTopWindowForWorkspace(
                target_workspace_id, nullptr, false, &show_set);
        }

        const uint64_t now_tick = ::GetTickCount64();

        // 3. Show focus_target synchronously first and advance active_workspace_id_
        if (focus_target != nullptr && show_set.find(focus_target) != show_set.end()) {
            ShowWindowAndOwned(focus_target, true);
        }

        // 4. Advance active_workspace_id_
        active_workspace_id_ = target_workspace_id;

        // 5. Move foreground focus BEFORE unhiding background windows / hiding old workspace windows
        if (focus_target != nullptr) {
            (void)os::ShellHooks::ActivateWindowWithModalFallback(focus_target);
        } else {
            HWND desktop_hwnd = ::GetShellWindow();
            if (desktop_hwnd == nullptr || !::IsWindow(desktop_hwnd)) {
                desktop_hwnd = ::FindWindowW(kDesktopWindowClass, nullptr);
            }
            if (desktop_hwnd != nullptr && ::IsWindow(desktop_hwnd)) {
                FocusDesktopWithFallback(desktop_hwnd);
            }
        }

        // 5b. Show remaining target workspace windows (preserving existing Win32 Z-order via
        //     SWP_NOZORDER). Only if any non-topmost, non-iconic sibling from this workspace
        //     actually sits above focus_target in Z-order, sink those specific windows below
        //     focus_target in GW_HWNDPREV order (closest-to-focus first, highest last) so their
        //     relative Z-order is preserved without scrambling the rest of the workspace.
        for (HWND h : hwnds_to_show) {
            if (h == focus_target) {
                continue;
            }
            ShowWindowAndOwned(h, false);
        }
        const bool check_above_focus =
            focus_target != nullptr &&
            ::IsWindow(focus_target) &&
            ::IsWindowVisible(focus_target) &&
            (::GetWindowLongPtrW(focus_target, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
        if (check_above_focus) {
            std::vector<HWND> above_focus;
            HWND cur = ::GetWindow(focus_target, GW_HWNDPREV);
            for (int hops = 0; cur != nullptr && hops < 512; ++hops, cur = ::GetWindow(cur, GW_HWNDPREV)) {
                if (cur == focus_target || show_set.find(cur) == show_set.end()) {
                    continue;
                }
                if (::IsIconic(cur) ||
                    (::GetWindowLongPtrW(cur, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                    continue;
                }
                above_focus.push_back(cur);
            }
            for (HWND h : above_focus) {
                if (::IsWindow(h)) {
                    (void)os::uiaccess::SetWindowPosWithFallback(
                        h,
                        focus_target,
                        0,
                        0,
                        0,
                        0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                }
            }
        }

        // 6. Hide leaving workspace windows + their owned popups
        for (HWND h : hwnds_to_hide) {
            auto owned_it = owned_by_root.find(h);
            if (owned_it != owned_by_root.end()) {
                HideWindowAndOwned(h, owned_it->second, now_tick);
            } else {
                static const std::vector<HWND> kEmptyOwned;
                HideWindowAndOwned(h, kEmptyOwned, now_tick);
            }
        }
    }

    SyncRecoverySharedMemory();

    if (window_tracker_) {
        window_tracker_->InvalidateShowDesktopSnapshot();
    }
    if (state_changed_cb_) {
        state_changed_cb_();
    }
    PublishWorkspaceStateChanged(show_osd);
    return true;
}

bool WorkspaceManager::MoveWindowToWorkspace(
    HWND hwnd,
    uint32_t target_workspace_id,
    bool show_osd_if_blocked) {
    if (!initialized_ || IsSwitching() || hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    if (FindWorkspace(target_workspace_id) == nullptr) {
        return false;
    }

    if (IsWindowElevatedSticky(hwnd)) {
        if (show_osd_if_blocked && ctx_.eventBus) {
            events::ShowMiniOsdEvent osd{};
            osd.kind = events::MiniOsdKind::Workspace;
            osd.messageText = std::wstring(Tr(StringId::WorkspaceElevatedStickyHint));
            osd.durationMs = 1500;
            ctx_.eventBus->Publish(osd);
        }
        return false;
    }

    // Dropping an already-pinned window onto the currently active workspace should not silently unpin it.
    if (pinned_all_hwnds_.find(hwnd) != pinned_all_hwnds_.end() &&
        target_workspace_id == active_workspace_id_) {
        return true;
    }

    pinned_all_hwnds_.erase(hwnd);
    window_workspace_map_[hwnd] = target_workspace_id;

    {
        ScopedSwitchGuard switch_guard(switch_depth_);
        if (target_workspace_id != active_workspace_id_) {
            // Transfer foreground away BEFORE hiding if this window or any owned dialog holds focus
            const HWND cur_fg = ::GetForegroundWindow();
            if (cur_fg != nullptr && (cur_fg == hwnd || ResolveTrackedOwnerRoot(cur_fg) == hwnd)) {
                HWND next_focus = nullptr;
                if (window_tracker_ != nullptr) {
                    next_focus = window_tracker_->FindTopWindowForWorkspace(
                        active_workspace_id_, hwnd, true);
                }
                if (next_focus != nullptr) {
                    (void)os::ShellHooks::ActivateWindowWithModalFallback(next_focus);
                } else {
                    HWND desktop_hwnd = ::GetShellWindow();
                    if (desktop_hwnd == nullptr || !::IsWindow(desktop_hwnd)) {
                        desktop_hwnd = ::FindWindowW(kDesktopWindowClass, nullptr);
                    }
                    if (desktop_hwnd != nullptr && ::IsWindow(desktop_hwnd)) {
                        FocusDesktopWithFallback(desktop_hwnd);
                    }
                }
            }
            if (!IsWindowParkedHidden(hwnd) && ::IsWindowVisible(hwnd) && !::IsIconic(hwnd)) {
                if (before_leave_cb_) {
                    before_leave_cb_(active_workspace_id_, std::vector<HWND>{hwnd});
                }
                if (::IsWindow(hwnd) && !IsWindowParkedHidden(hwnd) &&
                    ::IsWindowVisible(hwnd) && !::IsIconic(hwnd)) {
                    std::unordered_set<HWND> root_set{hwnd};
                    const std::vector<HWND> owned = CollectVisibleOwnedPopups(root_set);
                    HideWindowAndOwned(hwnd, owned, ::GetTickCount64());
                }
            }
        } else {
            if (IsWindowParkedHidden(hwnd)) {
                ShowWindowAndOwned(hwnd);
            }
        }
    }

    SyncRecoverySharedMemory();

    if (state_changed_cb_) {
        state_changed_cb_();
    }
    PublishWorkspaceStateChanged(false);
    return true;
}

bool WorkspaceManager::TogglePinWindowAllWorkspaces(HWND hwnd) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    if (IsWindowElevatedSticky(hwnd)) {
        return true;
    }
    const bool currently_pinned = (pinned_all_hwnds_.find(hwnd) != pinned_all_hwnds_.end());
    return SetWindowPinnedAllWorkspaces(hwnd, !currently_pinned);
}

bool WorkspaceManager::SetWindowPinnedAllWorkspaces(HWND hwnd, bool pinned) {
    if (!initialized_ || IsSwitching() || hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    if (IsWindowElevatedSticky(hwnd)) {
        return true;
    }

    if (pinned) {
        pinned_all_hwnds_.insert(hwnd);
        if (IsWindowParkedHidden(hwnd)) {
            {
                ScopedSwitchGuard switch_guard(switch_depth_);
                ShowWindowAndOwned(hwnd);
            }
            SyncRecoverySharedMemory();
        }
    } else {
        pinned_all_hwnds_.erase(hwnd);
        window_workspace_map_[hwnd] = active_workspace_id_;
    }

    if (state_changed_cb_) {
        state_changed_cb_();
    }
    PublishWorkspaceStateChanged(false);
    return true;
}

HWND WorkspaceManager::ResolveTrackedOwnerRoot(HWND hwnd) const noexcept {
    HWND cur = hwnd;
    for (int depth = 0; depth < 8 && cur != nullptr; ++depth) {
        if (window_workspace_map_.find(cur) != window_workspace_map_.end() ||
            parked_hidden_hwnds_.find(cur) != parked_hidden_hwnds_.end()) {
            return cur;
        }
        cur = ::GetWindow(cur, GW_OWNER);
    }
    return hwnd;
}

void WorkspaceManager::OnWindowDestroyed(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    bool shm_dirty = false;
    window_workspace_map_.erase(hwnd);
    pinned_all_hwnds_.erase(hwnd);
    elevated_sticky_hwnds_.erase(hwnd);
    recently_shown_hwnds_.erase(hwnd);
    if (parked_hidden_hwnds_.erase(hwnd) > 0) {
        shm_dirty = true;
    }
    if (parked_owned_hwnds_.erase(hwnd) > 0) {
        shm_dirty = true;
    }
    for (auto it = parked_owned_hwnds_.begin(); it != parked_owned_hwnds_.end();) {
        const size_t before = it->second.size();
        std::erase(it->second, hwnd);
        if (it->second.size() != before) {
            shm_dirty = true;
        }
        if (it->second.empty()) {
            it = parked_owned_hwnds_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& ws : workspaces_) {
        if (ws.last_active_hwnd == hwnd) {
            ws.last_active_hwnd = nullptr;
        }
    }
    if (shm_dirty) {
        SyncRecoverySharedMemory();
    }
}

bool WorkspaceManager::OnWindowExternallyShownOrActivated(HWND hwnd, bool is_activation) {
    if (!initialized_ || IsSwitching() || hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    const HWND root = ResolveTrackedOwnerRoot(hwnd);
    auto parked_it = parked_hidden_hwnds_.find(root);
    if (parked_it == parked_hidden_hwnds_.end()) {
        // Minimized windows on inactive workspaces are intentionally kept out of
        // parked_hidden_hwnds_ (no SWP_HIDEWINDOW) to preserve DWM hibernated surfaces.
        // If such a window (or a foreground owned dialog of it) becomes visible while
        // another workspace is active, either auto-switch on foreground activation or
        // adopt a non-foreground root restore onto the active workspace so it never
        // becomes a taskbar-less ghost window.
        if (IsWindowPinnedAllWorkspaces(root) || IsWindowElevatedSticky(root)) {
            return false;
        }
        const uint32_t root_ws_id = GetWindowWorkspaceId(root);
        if (root_ws_id == 0 || root_ws_id == active_workspace_id_ ||
            FindWorkspace(root_ws_id) == nullptr) {
            return false;
        }
        const HWND check_hwnd = (hwnd != root) ? hwnd : root;
        if (::IsIconic(check_hwnd) || !::IsWindowVisible(check_hwnd)) {
            return false;
        }
        const HWND fg = ::GetForegroundWindow();
        const bool fg_matches =
            (fg == hwnd || fg == root || (fg != nullptr && ResolveTrackedOwnerRoot(fg) == root));
        if (fg_matches ||
            os::ShellHooks::MatchesPendingOrRecentUserLaunch(hwnd) ||
            (root != hwnd && os::ShellHooks::MatchesPendingOrRecentUserLaunch(root))) {
            LS_LOG_INFO(
                "WorkspaceManager",
                "External activation on inactive-workspace HWND 0x{:X}; auto-switching to workspace {}",
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(root)),
                root_ws_id);
            if (SwitchToWorkspace(root_ws_id, true)) {
                (void)os::ShellHooks::ActivateWindowWithModalFallback(hwnd);
                return true;
            }
            return false;
        }
        if (!is_activation && hwnd == root) {
            ScheduleDeferredNonForegroundAdopt(root);
        }
        return false;
    }

    if (IsWindowElevatedSticky(root)) {
        parked_hidden_hwnds_.erase(parked_it);
        SyncRecoverySharedMemory();
        return false;
    }

    const uint64_t now_tick = ::GetTickCount64();
    const bool root_currently_visible = (::IsWindowVisible(root) != FALSE);
    const HWND fg = ::GetForegroundWindow();
    const bool fg_matches = (fg == hwnd || fg == root);

    // Stale WinEvent debounce for non-foreground events: HideWindowAndOwned uses
    // SWP_ASYNCWINDOWPOS, so a slow/busy app (e.g. Electron / ARM64) may still report
    // IsWindowVisible == TRUE briefly while SWP_HIDEWINDOW is queued. Real foreground
    // activations (fg_matches == true, e.g. user clicked tray/notification) bypass this
    // debounce so they are never dropped into taskbar-less ghosts.
    if (!fg_matches && now_tick >= parked_it->second &&
        (now_tick - parked_it->second) < kExternalShowDebounceMs) {
        return false;
    }

    if (is_activation) {
        if (!fg_matches && !root_currently_visible) {
            return false;
        }
    } else {
        if (!root_currently_visible) {
            // A parked app spawned a new owned popup/dialog while its owner root stays hidden
            // on an inactive workspace. Park the popup alongside its owner so it does not float
            // orphaned on the active workspace and reappears cleanly when switching back.
            if (hwnd != root && ::IsWindowVisible(hwnd) && IsEligibleOwnedPopupForWorkspace(hwnd)) {
                ScopedSwitchGuard switch_guard(switch_depth_);
                if (SetWindowVisibilityAsync(hwnd, false)) {
                    auto& bucket = parked_owned_hwnds_[root];
                    if (std::find(bucket.begin(), bucket.end(), hwnd) == bucket.end()) {
                        bucket.push_back(hwnd);
                    }
                    SyncRecoverySharedMemory();
                }
            }
            return false;
        }
        if (!fg_matches) {
            const bool matches_launch =
                os::ShellHooks::MatchesPendingOrRecentUserLaunch(hwnd) ||
                (root != hwnd && os::ShellHooks::MatchesPendingOrRecentUserLaunch(root));
            if (!matches_launch) {
                // Defer adoption briefly (150ms) so apps that call ShowWindow(SW_SHOW) right
                // before SetForegroundWindow (e.g. tray icon click / external launcher / toast)
                // still trigger auto-switch to their owning workspace, while genuinely non-foreground
                // popups / rejected SWP_HIDEWINDOW are adopted instead of stranding invisible.
                ScheduleDeferredNonForegroundAdopt(root);
                return false;
            }
            // Awakened during an active user launch (single-instance handoff where
            // EVENT_OBJECT_SHOW fired before SetForegroundWindow / under Foreground Lock):
            // fall through to auto-switch back to its owning workspace.
        }
    }

    const uint32_t target_ws_id = GetWindowWorkspaceId(root);
    if (target_ws_id == active_workspace_id_ || FindWorkspace(target_ws_id) == nullptr) {
        {
            ScopedSwitchGuard switch_guard(switch_depth_);
            ShowWindowAndOwned(root, false);
        }
        SyncRecoverySharedMemory();
        return false;
    }

    LS_LOG_INFO(
        "WorkspaceManager",
        "External activation/show on parked HWND 0x{:X}; auto-switching to workspace {}",
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(root)),
        target_ws_id);

    if (SwitchToWorkspace(target_ws_id, true)) {
        (void)os::ShellHooks::ActivateWindowWithModalFallback(hwnd);
        return true;
    }
    return false;
}

void WorkspaceManager::ScheduleDeferredNonForegroundAdopt(HWND root) noexcept {
    if (!initialized_ || !ctx_.eventBus || !dispatch_bridge_ || root == nullptr || !::IsWindow(root)) {
        return;
    }
    if (!pending_deferred_adopts_.insert(root).second) {
        return;
    }

    auto bridge = dispatch_bridge_;
    try {
        std::thread([bridge = std::move(bridge), root]() {
            ::Sleep(150);
            std::scoped_lock lock(bridge->mutex);
            if (!bridge->alive.load(std::memory_order_acquire) ||
                bridge->bus == nullptr ||
                bridge->owner == nullptr) {
                return;
            }
            bridge->bus->PostCallbackToMainThread([bridge, root]() {
                WorkspaceManager* self = nullptr;
                {
                    std::scoped_lock inner_lock(bridge->mutex);
                    if (!bridge->alive.load(std::memory_order_acquire) || bridge->owner == nullptr) {
                        return;
                    }
                    self = bridge->owner;
                }
                if (!self->initialized_) {
                    return;
                }
                self->pending_deferred_adopts_.erase(root);
                if (self->IsSwitching() || !::IsWindow(root) || !::IsWindowVisible(root) || ::IsIconic(root)) {
                    return;
                }
                if (self->IsWindowPinnedAllWorkspaces(root) || self->IsWindowElevatedSticky(root)) {
                    return;
                }
                const uint32_t root_ws_id = self->GetWindowWorkspaceId(root);
                if (root_ws_id == 0 || root_ws_id == self->active_workspace_id_ ||
                    self->FindWorkspace(root_ws_id) == nullptr) {
                    return;
                }
                const HWND fg = ::GetForegroundWindow();
                if (fg == root || (fg != nullptr && self->ResolveTrackedOwnerRoot(fg) == root)) {
                    LS_LOG_INFO(
                        "WorkspaceManager",
                        "Deferred foreground activation on inactive-workspace HWND 0x{:X}; auto-switching to workspace {}",
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(root)),
                        root_ws_id);
                    if (self->SwitchToWorkspace(root_ws_id, true)) {
                        (void)os::ShellHooks::ActivateWindowWithModalFallback(root);
                    }
                    return;
                }
                if (self->IsWindowParkedHidden(root)) {
                    ScopedSwitchGuard switch_guard(self->switch_depth_);
                    self->ShowWindowAndOwned(root, false);
                }
                self->window_workspace_map_[root] = self->active_workspace_id_;
                self->SyncRecoverySharedMemory();
                if (self->state_changed_cb_) {
                    self->state_changed_cb_();
                }
            });
        }).detach();
    } catch (...) {
        pending_deferred_adopts_.erase(root);
    }
}

void WorkspaceManager::CancelSingleInstanceLaunchWatch() noexcept {
    active_launch_watch_id_ = 0;
    launch_watch_active_ws_ = 0;
    launch_watch_baseline_active_hwnd_ = nullptr;
    launch_watch_exe_path_.clear();
    launch_watch_aumid_.clear();
    if (launch_watch_cancel_flag_) {
        launch_watch_cancel_flag_->store(true, std::memory_order_release);
        launch_watch_cancel_flag_.reset();
    }
}

void WorkspaceManager::NotifyActiveWorkspaceExternalWindowActivity(
    HWND hwnd,
    bool is_newly_tracked) noexcept {
    if (active_launch_watch_id_ == 0 || hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ::GetCurrentProcessId() || hwnd == ::GetShellWindow()) {
        return;
    }
    if (is_newly_tracked) {
        CancelSingleInstanceLaunchWatch();
        return;
    }
    // If the user's launch woke an already-open window of the same app on the active workspace,
    // or the user explicitly activated a different existing window (not just Start Menu closing
    // and returning focus to the pre-launch window), cancel the inactive-workspace fallback.
    if (window_tracker_ != nullptr) {
        if (const TrackedWindowInstance* inst = window_tracker_->FindWindow(hwnd)) {
            const bool same_exe = !launch_watch_exe_path_.empty() &&
                                  EqualsPathIgnoreCase(inst->exe_path, launch_watch_exe_path_);
            const bool same_aumid = !launch_watch_aumid_.empty() && !inst->aumid.empty() &&
                                    ::_wcsicmp(inst->aumid.c_str(), launch_watch_aumid_.c_str()) == 0;
            if (same_exe || same_aumid) {
                CancelSingleInstanceLaunchWatch();
                return;
            }
        }
    }
    if (hwnd != launch_watch_baseline_active_hwnd_ &&
        ResolveTrackedOwnerRoot(hwnd) != launch_watch_baseline_active_hwnd_) {
        CancelSingleInstanceLaunchWatch();
    }
}

void WorkspaceManager::OnUserAppLaunched(
    uint64_t /*token*/,
    uint32_t child_pid,
    std::wstring resolved_exe_path,
    std::wstring aumid) {
    if (!initialized_ || IsSwitching() || workspaces_.size() <= 1 ||
        window_tracker_ == nullptr || !ctx_.eventBus || !dispatch_bridge_) {
        return;
    }
    if (resolved_exe_path.empty() && aumid.empty()) {
        return;
    }

    const std::wstring normalized_exe = StripExtendedPrefix(resolved_exe_path);

    // Find the best matching window on an INACTIVE workspace (e.g. a single-instance app like
    // NetEase Cloud Music parked hidden via SWP_HIDEWINDOW on Desktop 1, whose SetForegroundWindow
    // silently fails on WS_VISIBLE == 0 when a second instance delegates via IPC and exits).
    HWND best_hwnd = nullptr;
    uint32_t best_ws_id = 0;
    DWORD best_pid = 0;
    bool best_is_parked_or_iconic = false;
    uint64_t best_mru = 0;

    for (const auto& [hwnd, ws_id] : window_workspace_map_) {
        if (hwnd == nullptr || !::IsWindow(hwnd) ||
            ws_id == 0 || ws_id == active_workspace_id_ || FindWorkspace(ws_id) == nullptr) {
            continue;
        }
        if (IsWindowPinnedAllWorkspaces(hwnd) || IsWindowElevatedSticky(hwnd)) {
            continue;
        }
        const TrackedWindowInstance* inst = window_tracker_->FindWindow(hwnd);
        if (inst == nullptr) {
            continue;
        }
        if (child_pid != 0 && inst->process_id == child_pid) {
            continue;
        }
        const bool exe_match = !normalized_exe.empty() &&
                               EqualsPathIgnoreCase(inst->exe_path, normalized_exe);
        const bool aumid_match = !aumid.empty() && !inst->aumid.empty() &&
                                 ::_wcsicmp(inst->aumid.c_str(), aumid.c_str()) == 0;
        if (!exe_match && !aumid_match) {
            continue;
        }
        const bool parked_or_iconic = IsWindowParkedHidden(hwnd) || (::IsIconic(hwnd) != FALSE);
        if (best_hwnd == nullptr ||
            (parked_or_iconic && !best_is_parked_or_iconic) ||
            (parked_or_iconic == best_is_parked_or_iconic && inst->mru_sequence > best_mru)) {
            best_hwnd = hwnd;
            best_ws_id = ws_id;
            best_pid = inst->process_id;
            best_is_parked_or_iconic = parked_or_iconic;
            best_mru = inst->mru_sequence;
        }
    }

    if (best_hwnd == nullptr) {
        return;
    }

    // If the app already has a visible window on the active workspace, do not yank away.
    for (const auto& [hwnd, ws_id] : window_workspace_map_) {
        if (ws_id != active_workspace_id_ || hwnd == nullptr || !::IsWindow(hwnd)) {
            continue;
        }
        if (const TrackedWindowInstance* inst = window_tracker_->FindWindow(hwnd)) {
            const bool exe_match = !normalized_exe.empty() &&
                                   EqualsPathIgnoreCase(inst->exe_path, normalized_exe);
            const bool aumid_match = !aumid.empty() && !inst->aumid.empty() &&
                                     ::_wcsicmp(inst->aumid.c_str(), aumid.c_str()) == 0;
            if (exe_match || aumid_match) {
                return;
            }
        }
    }

    CancelSingleInstanceLaunchWatch();

    const uint64_t watch_id = ++launch_watch_seq_;
    active_launch_watch_id_ = watch_id;
    launch_watch_active_ws_ = active_workspace_id_;
    launch_watch_baseline_active_hwnd_ = window_tracker_->GetActiveWindow();
    launch_watch_exe_path_ = normalized_exe;
    launch_watch_aumid_ = aumid;
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    launch_watch_cancel_flag_ = cancel_flag;

    FILETIME now_ft{};
    ::GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now_100ns = FileTimeToU64(now_ft);
    const uint64_t min_creation_100ns = (now_100ns > 30000000ULL) ? (now_100ns - 30000000ULL) : 0ULL;
    const std::wstring exe_base_name = ExtractExeBaseName(normalized_exe);

    auto bridge = dispatch_bridge_;
    const uint32_t expected_active_ws = active_workspace_id_;
    const HWND baseline_fg = ::GetForegroundWindow();

    try {
        std::thread([bridge = std::move(bridge),
                     cancel_flag = std::move(cancel_flag),
                     watch_id,
                     child_pid,
                     normalized_exe,
                     exe_base_name,
                     best_hwnd,
                     best_ws_id,
                     best_pid,
                     expected_active_ws,
                     baseline_fg,
                     min_creation_100ns]() {
            const auto sleep_cancelable = [&](uint32_t total_ms) -> bool {
                uint32_t elapsed = 0;
                while (elapsed < total_ms) {
                    if (!bridge->alive.load(std::memory_order_acquire) ||
                        cancel_flag->load(std::memory_order_acquire)) {
                        return false;
                    }
                    const uint32_t chunk = (std::min)(50u, total_ms - elapsed);
                    ::Sleep(chunk);
                    elapsed += chunk;
                }
                return bridge->alive.load(std::memory_order_acquire) &&
                       !cancel_flag->load(std::memory_order_acquire);
            };

            DWORD watch_pid = child_pid;
            if (watch_pid == 0 && !normalized_exe.empty()) {
                watch_pid = FindRecentlySpawnedMatchingPid(
                    normalized_exe, exe_base_name, best_pid, min_creation_100ns);
                if (watch_pid == 0) {
                    if (!sleep_cancelable(150u)) {
                        return;
                    }
                    watch_pid = FindRecentlySpawnedMatchingPid(
                        normalized_exe, exe_base_name, best_pid, min_creation_100ns);
                }
            }

            if (watch_pid != 0) {
                HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, watch_pid);
                if (hp != nullptr) {
                    bool exited = false;
                    uint32_t waited_ms = 0;
                    constexpr uint32_t kMaxWaitMs = 4000u;
                    while (waited_ms < kMaxWaitMs) {
                        if (!bridge->alive.load(std::memory_order_acquire) ||
                            cancel_flag->load(std::memory_order_acquire)) {
                            ::CloseHandle(hp);
                            return;
                        }
                        const DWORD wr = ::WaitForSingleObject(hp, 50u);
                        if (wr == WAIT_OBJECT_0) {
                            exited = true;
                            break;
                        }
                        if (wr != WAIT_TIMEOUT) {
                            ::CloseHandle(hp);
                            return;
                        }
                        waited_ms += 50u;
                    }
                    if (!exited) {
                        // Process stayed alive -> long-running new instance, not a single-instance forwarder.
                        ::CloseHandle(hp);
                        return;
                    }
                    DWORD exit_code = 0;
                    const bool got_code = (::GetExitCodeProcess(hp, &exit_code) != FALSE);
                    ::CloseHandle(hp);
                    if (got_code && exit_code != 0) {
                        return;
                    }
                } else if (::GetLastError() == ERROR_ACCESS_DENIED) {
                    // Elevated or protected new instance that Medium IL cannot inspect:
                    // do not mistake an inaccessible running process for a clean stub exit.
                    return;
                }
                // Post-exit grace window so multi-instance IPC forwarders (e.g. Chrome/VSCode)
                // finish creating their new window on the active workspace and cancel this watch.
                if (!sleep_cancelable(350u)) {
                    return;
                }
            } else {
                // Stub process already exited before snapshot (or UWP/delegate launch):
                // allow enough grace for any newly created window to show up and cancel us.
                if (!sleep_cancelable(500u)) {
                    return;
                }
            }

            std::scoped_lock lock(bridge->mutex);
            if (!bridge->alive.load(std::memory_order_acquire) ||
                cancel_flag->load(std::memory_order_acquire) ||
                bridge->bus == nullptr ||
                bridge->owner == nullptr) {
                return;
            }

            bridge->bus->PostCallbackToMainThread([bridge, watch_id, best_hwnd, best_ws_id, expected_active_ws, baseline_fg]() {
                WorkspaceManager* self = nullptr;
                {
                    std::scoped_lock inner_lock(bridge->mutex);
                    if (!bridge->alive.load(std::memory_order_acquire) || bridge->owner == nullptr) {
                        return;
                    }
                    self = bridge->owner;
                }
                if (!self->initialized_ || self->IsSwitching()) {
                    return;
                }
                if (self->active_launch_watch_id_ != watch_id || self->active_workspace_id_ != expected_active_ws) {
                    return;
                }
                const HWND saved_baseline_active = self->launch_watch_baseline_active_hwnd_;
                self->CancelSingleInstanceLaunchWatch();

                if (!::IsWindow(best_hwnd) ||
                    self->IsWindowPinnedAllWorkspaces(best_hwnd) ||
                    self->IsWindowElevatedSticky(best_hwnd)) {
                    return;
                }
                const uint32_t current_ws = self->GetWindowWorkspaceId(best_hwnd);
                if (current_ws == 0 || current_ws == self->active_workspace_id_ ||
                    self->FindWorkspace(current_ws) == nullptr) {
                    return;
                }
                if (!self->IsWindowParkedHidden(best_hwnd) && !::IsIconic(best_hwnd) &&
                    ::IsWindowVisible(best_hwnd)) {
                    return;
                }

                // Abort if foreground moved to a different external app while waiting.
                const HWND fg = ::GetForegroundWindow();
                if (fg != nullptr && fg != baseline_fg && fg != best_hwnd &&
                    fg != ::GetShellWindow() && fg != saved_baseline_active) {
                    DWORD fg_pid = 0;
                    ::GetWindowThreadProcessId(fg, &fg_pid);
                    if (fg_pid != 0 && fg_pid != ::GetCurrentProcessId()) {
                        return;
                    }
                }

                LS_LOG_INFO(
                    "WorkspaceManager",
                    "Single-instance launch delegated to inactive-workspace HWND 0x{:X}; auto-switching to workspace {}",
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(best_hwnd)),
                    current_ws);
                if (self->SwitchToWorkspace(current_ws, true)) {
                    (void)os::ShellHooks::ActivateWindowWithModalFallback(best_hwnd);
                }
            });
        }).detach();
    } catch (...) {
        CancelSingleInstanceLaunchWatch();
    }
}

void WorkspaceManager::PruneDeadWindows(bool sync_shm) noexcept {
    bool shm_dirty = false;
    const uint64_t prune_tick = ::GetTickCount64();
    if (pid_elevated_cache_.size() > 256 ||
        (prune_tick >= last_pid_cache_prune_tick_ &&
         (prune_tick - last_pid_cache_prune_tick_) >= kPidCachePruneIntervalMs)) {
        pid_elevated_cache_.clear();
        last_pid_cache_prune_tick_ = prune_tick;
    }
    std::erase_if(window_workspace_map_, [](const auto& kv) noexcept {
        return kv.first == nullptr || !::IsWindow(kv.first);
    });
    std::erase_if(pinned_all_hwnds_, [](HWND h) noexcept {
        return h == nullptr || !::IsWindow(h);
    });
    std::erase_if(elevated_sticky_hwnds_, [](HWND h) noexcept {
        return h == nullptr || !::IsWindow(h);
    });
    std::erase_if(recently_shown_hwnds_, [prune_tick](const auto& kv) noexcept {
        return kv.first == nullptr || !::IsWindow(kv.first) ||
               (prune_tick >= kv.second && (prune_tick - kv.second) >= kRecentShowWindowMs);
    });
    for (auto it = parked_hidden_hwnds_.begin(); it != parked_hidden_hwnds_.end();) {
        if (it->first == nullptr || !::IsWindow(it->first)) {
            it = parked_hidden_hwnds_.erase(it);
            shm_dirty = true;
        } else {
            ++it;
        }
    }
    for (auto it = parked_owned_hwnds_.begin(); it != parked_owned_hwnds_.end();) {
        std::erase_if(it->second, [](HWND h) noexcept {
            return h == nullptr || !::IsWindow(h);
        });
        if (it->second.empty() || !::IsWindow(it->first)) {
            it = parked_owned_hwnds_.erase(it);
            shm_dirty = true;
        } else {
            ++it;
        }
    }
    for (auto& ws : workspaces_) {
        if (ws.last_active_hwnd != nullptr && !::IsWindow(ws.last_active_hwnd)) {
            ws.last_active_hwnd = nullptr;
        }
    }
    if (sync_shm && shm_dirty) {
        SyncRecoverySharedMemory();
    }
}

void WorkspaceManager::RestoreAllHiddenWindowsForShutdown() noexcept {
    for (const auto& [root, _] : parked_hidden_hwnds_) {
        if (root != nullptr && ::IsWindow(root)) {
            SetWindowVisibilityAsync(root, true);
        }
    }
    for (const auto& [root, owned_list] : parked_owned_hwnds_) {
        (void)root;
        for (HWND owned : owned_list) {
            if (owned != nullptr && ::IsWindow(owned)) {
                SetWindowVisibilityAsync(owned, true);
            }
        }
    }
    parked_hidden_hwnds_.clear();
    recently_shown_hwnds_.clear();
    parked_owned_hwnds_.clear();
    shm_writer_.Shutdown(true);
}

bool WorkspaceManager::SaveRestartSnapshot(const std::filesystem::path& path) const {
    if (!initialized_ || (workspaces_.size() <= 1 && parked_hidden_hwnds_.empty())) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path tmp_path = path;
    tmp_path += L".tmp";
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }

    ofs << "version=1\n";
    ofs << "saved_tick_ms=" << ::GetTickCount64() << "\n";
    ofs << "active_id=" << active_workspace_id_ << "\n";
    ofs << "next_id=" << next_workspace_id_ << "\n";

    for (const auto& ws : workspaces_) {
        std::string utf8_name = WideToUtf8Simple(ws.name);
        std::replace(utf8_name.begin(), utf8_name.end(), '\n', ' ');
        std::replace(utf8_name.begin(), utf8_name.end(), '\r', ' ');
        ofs << "ws=" << ws.id << "|"
            << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ws.last_active_hwnd)) << "|"
            << utf8_name << "\n";
    }
    for (const auto& [hwnd, ws_id] : window_workspace_map_) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ofs << "map=" << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))
                << "|" << ws_id << "\n";
        }
    }
    for (HWND hwnd : pinned_all_hwnds_) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ofs << "pin=" << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)) << "\n";
        }
    }
    for (const auto& [hwnd, _] : parked_hidden_hwnds_) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ofs << "parked=" << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)) << "\n";
        }
    }
    for (const auto& [root, owned_list] : parked_owned_hwnds_) {
        for (HWND owned : owned_list) {
            if (owned != nullptr && ::IsWindow(owned)) {
                ofs << "owned=" << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(root))
                    << "|" << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(owned)) << "\n";
            }
        }
    }
    ofs.flush();
    const bool ok = ofs.good();
    ofs.close();
    if (!ok) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    if (::MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    return true;
}

bool WorkspaceManager::AdoptRestartSnapshot(const std::filesystem::path& path) {
    if (!initialized_) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        // Fresh start or crash-restart without polite snapshot: recover any High-IL or Medium-IL
        // hidden windows left behind in SHM using Host's own UIAccess token.
        (void)workspace_recovery::RestoreHiddenWindowsFromShmEx();
        return false;
    }

    std::ifstream ifs(path, std::ios::binary);
    std::string content;
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        content = ss.str();
        ifs.close();
    }
    std::filesystem::remove(path, ec);

    if (content.empty()) {
        (void)workspace_recovery::RestoreHiddenWindowsFromShmEx();
        return false;
    }

    uint64_t saved_tick = 0;
    uint32_t parsed_active_id = 1;
    uint32_t parsed_next_id = 2;
    std::vector<WorkspaceDescriptor> parsed_workspaces;
    std::unordered_set<uint32_t> seen_ws_ids;
    std::unordered_map<HWND, uint32_t> parsed_map;
    std::unordered_set<HWND> parsed_pins;
    std::unordered_map<HWND, uint64_t> parsed_parked;
    std::unordered_map<HWND, std::vector<HWND>> parsed_owned;
    const uint64_t now_tick = ::GetTickCount64();

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string_view key(line.data(), eq);
        const std::string_view val(line.data() + eq + 1, line.size() - eq - 1);

        try {
            if (key == "saved_tick_ms") {
                saved_tick = std::stoull(std::string(val));
            } else if (key == "active_id") {
                parsed_active_id = static_cast<uint32_t>(std::stoul(std::string(val)));
            } else if (key == "next_id") {
                parsed_next_id = static_cast<uint32_t>(std::stoul(std::string(val)));
            } else if (key == "ws") {
                if (parsed_workspaces.size() >= kMaxWorkspaces) {
                    continue;
                }
                const size_t p1 = val.find('|');
                const size_t p2 = (p1 != std::string_view::npos) ? val.find('|', p1 + 1) : std::string_view::npos;
                if (p1 != std::string_view::npos && p2 != std::string_view::npos) {
                    WorkspaceDescriptor d{};
                    d.id = static_cast<uint32_t>(std::stoul(std::string(val.substr(0, p1))));
                    if (d.id == 0 || !seen_ws_ids.insert(d.id).second) {
                        continue;
                    }
                    const uint64_t last_raw = std::stoull(std::string(val.substr(p1 + 1, p2 - p1 - 1)));
                    HWND last_h = reinterpret_cast<HWND>(static_cast<uintptr_t>(last_raw));
                    d.last_active_hwnd = (last_h != nullptr && ::IsWindow(last_h)) ? last_h : nullptr;
                    d.name = Utf8ToWideSimple(val.substr(p2 + 1));
                    if (d.name.empty()) {
                        d.name = FormatDefaultWorkspaceName(static_cast<uint32_t>(parsed_workspaces.size() + 1));
                    }
                    parsed_workspaces.push_back(std::move(d));
                }
            } else if (key == "map") {
                const size_t p1 = val.find('|');
                if (p1 != std::string_view::npos) {
                    HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(
                        std::stoull(std::string(val.substr(0, p1)))));
                    const uint32_t ws_id = static_cast<uint32_t>(std::stoul(std::string(val.substr(p1 + 1))));
                    if (h != nullptr && ::IsWindow(h)) {
                        parsed_map[h] = ws_id;
                    }
                }
            } else if (key == "pin") {
                HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(std::stoull(std::string(val))));
                if (h != nullptr && ::IsWindow(h)) {
                    parsed_pins.insert(h);
                }
            } else if (key == "parked") {
                HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(std::stoull(std::string(val))));
                if (h != nullptr && ::IsWindow(h) && !::IsWindowVisible(h)) {
                    parsed_parked[h] = now_tick;
                }
            } else if (key == "owned") {
                const size_t p1 = val.find('|');
                if (p1 != std::string_view::npos) {
                    HWND root = reinterpret_cast<HWND>(static_cast<uintptr_t>(
                        std::stoull(std::string(val.substr(0, p1)))));
                    HWND owned = reinterpret_cast<HWND>(static_cast<uintptr_t>(
                        std::stoull(std::string(val.substr(p1 + 1)))));
                    if (root != nullptr && owned != nullptr &&
                        ::IsWindow(root) && ::IsWindow(owned) && !::IsWindowVisible(owned)) {
                        parsed_owned[root].push_back(owned);
                    }
                }
            }
        } catch (...) {
            // Skip malformed line defensively
        }
    }

    if (saved_tick == 0 || now_tick < saved_tick ||
        (now_tick - saved_tick) > kRestartSnapshotTtlMs ||
        parsed_workspaces.empty()) {
        // Stale snapshot: ensure nothing stays stranded hidden
        (void)workspace_recovery::RestoreHiddenWindowsFromShmEx();
        return false;
    }

    workspaces_ = std::move(parsed_workspaces);
    active_workspace_id_ = parsed_active_id;
    if (FindWorkspace(active_workspace_id_) == nullptr) {
        active_workspace_id_ = workspaces_.front().id;
    }
    uint32_t max_ws_id = 0;
    for (const auto& ws : workspaces_) {
        max_ws_id = (std::max)(max_ws_id, ws.id);
    }
    next_workspace_id_ = (std::max)(parsed_next_id, max_ws_id + 1);
    window_workspace_map_ = std::move(parsed_map);
    pinned_all_hwnds_ = std::move(parsed_pins);
    parked_hidden_hwnds_ = std::move(parsed_parked);
    parked_owned_hwnds_ = std::move(parsed_owned);

    SyncRecoverySharedMemory();
    LS_LOG_INFO(
        "WorkspaceManager",
        "Adopted polite restart workspace snapshot ({} workspaces, active={}, {} parked windows)",
        workspaces_.size(),
        active_workspace_id_,
        parked_hidden_hwnds_.size());
    return true;
}

} // namespace liteshell::modules::taskbar
