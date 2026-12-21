#include "TrayPopupSessionTracker.h"

#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules::taskbar {

namespace {

[[nodiscard]] DWORD QueryParentProcessId(DWORD pid) noexcept {
    if (pid == 0) {
        return 0;
    }
    struct ProcessBasicInfoMin {
        PVOID reserved1;
        PVOID peb_base_address;
        PVOID reserved2[2];
        ULONG_PTR unique_process_id;
        ULONG_PTR inherited_from_unique_process_id;
    };
    using NtQueryInformationProcessFn =
        LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto nt_query_info_process = []() noexcept -> NtQueryInformationProcessFn {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) {
            return nullptr;
        }
        return reinterpret_cast<NtQueryInformationProcessFn>(
            ::GetProcAddress(ntdll, "NtQueryInformationProcess"));
    }();
    if (!nt_query_info_process) {
        return 0;
    }

    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return 0;
    }
    ProcessBasicInfoMin pbi{};
    const LONG status = nt_query_info_process(proc, 0, &pbi, sizeof(pbi), nullptr);
    ::CloseHandle(proc);
    if (status < 0) {
        return 0;
    }
    return static_cast<DWORD>(pbi.inherited_from_unique_process_id);
}

[[nodiscard]] std::wstring QueryProcessExePath(DWORD pid) {
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return {};
    }
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring result;
    if (::QueryFullProcessImageNameW(proc, 0, buf, &len) && len > 0) {
        result.assign(buf, len);
    }
    ::CloseHandle(proc);
    return result;
}

[[nodiscard]] std::wstring NormalizePathLower(std::wstring_view raw_path) {
    std::wstring out(raw_path);
    for (wchar_t& ch : out) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (!out.empty()) {
        ::CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    }
    return out;
}

[[nodiscard]] std::wstring ExtractAppInstallDirLower(std::wstring_view raw_path) {
    std::wstring norm = NormalizePathLower(raw_path);
    const size_t slash = norm.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= norm.size()) {
        return {};
    }
    norm.resize(slash + 1);

    size_t slash_count = 0;
    for (wchar_t ch : norm) {
        if (ch == L'\\') {
            ++slash_count;
        }
    }
    if (slash_count < 2 ||
        norm == L"c:\\windows\\" ||
        norm == L"c:\\windows\\system32\\" ||
        norm == L"c:\\windows\\syswow64\\" ||
        norm == L"c:\\program files\\" ||
        norm == L"c:\\program files (x86)\\" ||
        norm == L"c:\\programdata\\") {
        return {};
    }
    return norm;
}

[[nodiscard]] bool IsHelperOrNonPopupClass(std::wstring_view cls) noexcept {
    return cls == L"SysShadow" ||
           cls == L"tooltips_class32" ||
           cls == L"IME" ||
           cls == L"MSCTFIME UI" ||
           cls == L"DummyDWMListenerWindow";
}

[[nodiscard]] bool IsThreadInMenuMode(DWORD tid) noexcept {
    if (tid == 0) {
        return false;
    }
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (::GetGUIThreadInfo(tid, &gti)) {
        if ((gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) != 0 ||
            gti.hwndMenuOwner != nullptr) {
            return true;
        }
    }
    return false;
}

} // namespace

bool TrayPopupSessionTracker::IsNativePopupMenuVisible() noexcept {
    HWND menu_hwnd = ::FindWindowW(L"#32768", nullptr);
    return menu_hwnd != nullptr && ::IsWindowVisible(menu_hwnd) != FALSE;
}

bool TrayPopupSessionTracker::IsCandidateTrayPopupWindow(
    HWND hwnd, HWND tray_hwnd, RECT* out_rc) noexcept {
    if (hwnd == nullptr || hwnd == tray_hwnd || !::IsWindow(hwnd) ||
        !::IsWindowVisible(hwnd) || ::IsIconic(hwnd) ||
        ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return false;
    }
    DWORD wnd_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &wnd_pid);
    if (wnd_pid == 0 || wnd_pid == ::GetCurrentProcessId()) {
        return false;
    }
    wchar_t cls_buf[128]{};
    const int cls_len =
        ::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
    if (cls_len > 0) {
        const std::wstring_view cls(cls_buf, static_cast<size_t>(cls_len));
        if (cls == L"#32770" || IsHelperOrNonPopupClass(cls) ||
            os::ShellHooks::IsShellOwnedClass(cls)) {
            return false;
        }
    }
    if (os::ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
        return false;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (style & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0 ||
        (ex_style & (WS_EX_APPWINDOW | WS_EX_TRANSPARENT | WS_EX_DLGMODALFRAME)) != 0) {
        return false;
    }
    const bool is_tool_window = (ex_style & WS_EX_TOOLWINDOW) != 0;
    if (!is_tool_window && (style & WS_CAPTION) == WS_CAPTION) {
        return false;
    }
    if ((style & WS_POPUP) == 0 && (ex_style & (WS_EX_TOOLWINDOW | WS_EX_TOPMOST)) == 0) {
        return false;
    }
    if (os::ShellHooks::IsWindowCloaked(hwnd)) {
        return false;
    }
    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc) ||
        (rc.right - rc.left) <= 4 ||
        (rc.bottom - rc.top) <= 4 ||
        ::MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) == nullptr) {
        return false;
    }
    if (out_rc != nullptr) {
        *out_rc = rc;
    }
    return true;
}

bool TrayPopupSessionTracker::IsOpenedAppOrDialogWindow(
    HWND hwnd, HWND ignore_hwnd) noexcept {
    if (hwnd == nullptr || hwnd == ignore_hwnd || !::IsWindow(hwnd) ||
        !::IsWindowVisible(hwnd) || ::IsIconic(hwnd) ||
        ::GetAncestor(hwnd, GA_ROOT) != hwnd ||
        os::Win32Window::IsTaskbarWindowHandle(hwnd) ||
        os::ShellHooks::IsWindowCloaked(hwnd)) {
        return false;
    }
    wchar_t cls_buf[128]{};
    const int cls_len =
        ::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
    std::wstring_view cls;
    if (cls_len > 0) {
        cls = std::wstring_view(cls_buf, static_cast<size_t>(cls_len));
        if (cls == L"#32768" || IsHelperOrNonPopupClass(cls) ||
            os::ShellHooks::IsShellOwnedClass(cls)) {
            return false;
        }
    }
    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc) ||
        (rc.right - rc.left) <= 16 ||
        (rc.bottom - rc.top) <= 16 ||
        ::MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) == nullptr) {
        return false;
    }
    if (os::ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
        return true;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
        return false;
    }
    if (::GetWindow(hwnd, GW_OWNER) != nullptr &&
        ((style & WS_CAPTION) == WS_CAPTION ||
         (ex_style & WS_EX_DLGMODALFRAME) != 0 ||
         cls == L"#32770")) {
        return true;
    }
    return false;
}

void TrayPopupSessionTracker::BeginInvocation(
    const os::TrayIconEntry& entry,
    ui::MouseButton button,
    bool is_double_click,
    TrayInvocationOrigin origin) {
    const uint64_t now_ms = ::GetTickCount64();
    in_process_menu_owner_hwnd_ = nullptr;

    const uint64_t dblclk_window_ms =
        static_cast<uint64_t>(::GetDoubleClickTime()) + 120;
    const bool is_right_click = (button == ui::MouseButton::Right);
    const bool same_icon_followup =
        IsActive() &&
        is_double_click &&
        invoked_tray_hwnd_ == entry.hwnd &&
        invoked_tray_uid_ == entry.uid &&
        invoked_is_right_click_ == is_right_click &&
        invoked_tick_ms_ != 0 &&
        (now_ms - invoked_tick_ms_ <= dblclk_window_ms);

    if (!same_icon_followup) {
        const bool had_active_session = IsActive();
        const HWND prev_pre_invoke_fg = pre_invoke_fg_hwnd_;
        const HWND prev_latched_popup = latched_popup_hwnd_;
        const HWND prev_tray_hwnd = invoked_tray_hwnd_;
        if (had_active_session && invoked_pid_ != 0) {
            superseded_pid_ = invoked_pid_;
            superseded_tick_ms_ = now_ms;
        }

        const HWND raw_fg = ::GetForegroundWindow();
        bool raw_fg_is_ephemeral_popup = false;
        if (raw_fg != nullptr) {
            wchar_t cls_buf[32]{};
            const int cls_len =
                ::GetClassNameW(raw_fg, cls_buf, static_cast<int>(std::size(cls_buf)));
            const bool is_native_menu =
                (cls_len > 0 && std::wcscmp(cls_buf, L"#32768") == 0);
            raw_fg_is_ephemeral_popup =
                is_native_menu ||
                raw_fg == prev_latched_popup ||
                (had_active_session && IsActiveInvocationPopupWindow(raw_fg)) ||
                IsCandidateTrayPopupWindow(raw_fg, prev_tray_hwnd);
        }

        if (raw_fg_is_ephemeral_popup) {
            if (had_active_session && prev_pre_invoke_fg != nullptr &&
                ::IsWindow(prev_pre_invoke_fg) && prev_pre_invoke_fg != raw_fg) {
                pre_invoke_fg_hwnd_ = prev_pre_invoke_fg;
            } else if (preserved_pre_invoke_fg_hwnd_ != nullptr &&
                       ::IsWindow(preserved_pre_invoke_fg_hwnd_) &&
                       preserved_pre_invoke_fg_tick_ms_ != 0 &&
                       now_ms >= preserved_pre_invoke_fg_tick_ms_ &&
                       (now_ms - preserved_pre_invoke_fg_tick_ms_) <= kSupersededGraceMs &&
                       preserved_pre_invoke_fg_hwnd_ != raw_fg) {
                pre_invoke_fg_hwnd_ = preserved_pre_invoke_fg_hwnd_;
            } else {
                pre_invoke_fg_hwnd_ = ::GetWindow(raw_fg, GW_OWNER);
            }
        } else {
            pre_invoke_fg_hwnd_ = raw_fg;
        }

        pre_invoke_visible_hwnds_.clear();
        pre_invoke_visible_hwnds_.reserve(48);
        ::EnumWindows(
            [](HWND hwnd, LPARAM lparam) -> BOOL {
                if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd) ||
                    os::ShellHooks::IsWindowCloaked(hwnd)) {
                    return TRUE;
                }
                auto* vec = reinterpret_cast<std::vector<HWND>*>(lparam);
                vec->push_back(hwnd);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&pre_invoke_visible_hwnds_));

        invoked_pid_ = 0;
        if (entry.hwnd != nullptr && ::IsWindow(entry.hwnd)) {
            ::GetWindowThreadProcessId(entry.hwnd, &invoked_pid_);
        }
        invoked_parent_pid_ =
            (invoked_pid_ != 0) ? QueryParentProcessId(invoked_pid_) : 0;
        std::wstring exe_src = entry.exe_path;
        if (exe_src.empty() && invoked_pid_ != 0) {
            exe_src = QueryProcessExePath(invoked_pid_);
        }
        invoked_exe_dir_ = ExtractAppInstallDirLower(exe_src);
        related_pid_cache_.clear();
        if (invoked_pid_ != 0) {
            related_pid_cache_.emplace(invoked_pid_, true);
        }
        latched_popup_hwnd_ = nullptr;
        saw_popup_take_foreground_ = false;
    }

    phase_ = TraySessionPhase::Yielding;
    origin_ = origin;
    invoked_tray_hwnd_ = entry.hwnd;
    invoked_tray_uid_ = entry.uid;
    invoked_tick_ms_ = now_ms;
    last_activity_ms_ = now_ms;
    post_menu_watch_start_ms_ = 0;
    saw_popup_or_menu_ = false;
    menu_cancelled_ = false;
    fg_seen_while_menu_open_ = nullptr;
    invoked_is_right_click_ = is_right_click;
    invoked_is_double_click_ = is_double_click;
}

void TrayPopupSessionTracker::MarkSupersededByNewTrayClick(uint64_t now_ms) noexcept {
    if (!IsActive()) {
        return;
    }
    menu_cancelled_ = true;
    if (invoked_pid_ != 0) {
        superseded_pid_ = invoked_pid_;
        superseded_tick_ms_ = now_ms;
    }
    if (pre_invoke_fg_hwnd_ != nullptr && ::IsWindow(pre_invoke_fg_hwnd_)) {
        preserved_pre_invoke_fg_hwnd_ = pre_invoke_fg_hwnd_;
        preserved_pre_invoke_fg_tick_ms_ = now_ms;
    }
}

void TrayPopupSessionTracker::TransitionToPostMenuLaunchWatch(uint64_t now_ms) noexcept {
    if (!IsYielding()) {
        Reset();
        return;
    }
    phase_ = TraySessionPhase::PostMenuLaunchWatch;
    post_menu_watch_start_ms_ = now_ms;
    last_activity_ms_ = now_ms;
    latched_popup_hwnd_ = nullptr;
}

void TrayPopupSessionTracker::MarkPopupOrMenuSeen(uint64_t now_ms) noexcept {
    saw_popup_or_menu_ = true;
    last_activity_ms_ = now_ms;
    const HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd != nullptr && IsOpenedAppOrDialogWindow(fg_hwnd)) {
        fg_seen_while_menu_open_ = fg_hwnd;
    }
}

bool TrayPopupSessionTracker::IsSupersededAppPid(
    DWORD pid, uint64_t now_ms) const noexcept {
    return pid != 0 &&
           superseded_pid_ != 0 &&
           pid == superseded_pid_ &&
           now_ms >= superseded_tick_ms_ &&
           (now_ms - superseded_tick_ms_) <= kSupersededGraceMs;
}

void TrayPopupSessionTracker::Reset() noexcept {
    phase_ = TraySessionPhase::Idle;
    origin_ = TrayInvocationOrigin::None;
    invoked_is_right_click_ = false;
    invoked_is_double_click_ = false;
    saw_popup_or_menu_ = false;
    menu_cancelled_ = false;
    saw_popup_take_foreground_ = false;
    invoked_tray_hwnd_ = nullptr;
    invoked_tray_uid_ = 0;
    invoked_pid_ = 0;
    invoked_parent_pid_ = 0;
    invoked_exe_dir_.clear();
    invoked_tick_ms_ = 0;
    last_activity_ms_ = 0;
    post_menu_watch_start_ms_ = 0;
    pre_invoke_fg_hwnd_ = nullptr;
    fg_seen_while_menu_open_ = nullptr;
    latched_popup_hwnd_ = nullptr;
    pre_invoke_visible_hwnds_.clear();
    related_pid_cache_.clear();
}

bool TrayPopupSessionTracker::WasVisibleUnminimizedBeforeInvoke(HWND hwnd) const noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    return std::find(
               pre_invoke_visible_hwnds_.begin(),
               pre_invoke_visible_hwnds_.end(),
               hwnd) != pre_invoke_visible_hwnds_.end();
}

bool TrayPopupSessionTracker::IsRelatedToInvokedTrayApp(DWORD pid) const {
    if (pid == 0 || invoked_pid_ == 0) {
        return false;
    }
    if (pid == invoked_pid_) {
        return true;
    }
    if (invoked_parent_pid_ != 0 && pid == invoked_parent_pid_) {
        return true;
    }
    if (auto it = related_pid_cache_.find(pid); it != related_pid_cache_.end()) {
        return it->second;
    }

    bool related = false;
    if (QueryParentProcessId(pid) == invoked_pid_) {
        related = true;
    } else if (!invoked_exe_dir_.empty()) {
        const std::wstring cand_exe = NormalizePathLower(QueryProcessExePath(pid));
        if (cand_exe.size() > invoked_exe_dir_.size() &&
            cand_exe.compare(0, invoked_exe_dir_.size(), invoked_exe_dir_) == 0) {
            related = true;
        }
    }

    if (related_pid_cache_.size() < 64) {
        related_pid_cache_.emplace(pid, related);
    }
    return related;
}

bool TrayPopupSessionTracker::IsActiveInvocationPopupWindow(
    HWND hwnd, RECT* out_rc) const {
    if (!IsYielding() || hwnd == nullptr ||
        (invoked_tray_hwnd_ == nullptr && invoked_pid_ == 0)) {
        return false;
    }
    if (!IsCandidateTrayPopupWindow(hwnd, invoked_tray_hwnd_, out_rc)) {
        return false;
    }

    const HWND fg_hwnd = ::GetForegroundWindow();
    // Ignore pre-existing passive desktop floating widgets (e.g. speed meters / pinned images)
    // unless clicking the tray icon explicitly shifted foreground to that popup.
    if (WasVisibleUnminimizedBeforeInvoke(hwnd) &&
        (hwnd != fg_hwnd || hwnd == pre_invoke_fg_hwnd_)) {
        return false;
    }

    if (hwnd == latched_popup_hwnd_) {
        if (hwnd == fg_hwnd) {
            saw_popup_take_foreground_ = true;
        }
        return true;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (IsRelatedToInvokedTrayApp(pid)) {
        if (hwnd == fg_hwnd) {
            saw_popup_take_foreground_ = true;
        }
        return true;
    }

    if (hwnd == fg_hwnd && hwnd != pre_invoke_fg_hwnd_ &&
        invoked_tick_ms_ != 0 &&
        (::GetTickCount64() - invoked_tick_ms_ <= kForegroundLatchWindowMs)) {
        latched_popup_hwnd_ = hwnd;
        saw_popup_take_foreground_ = true;
        return true;
    }

    return false;
}

bool TrayPopupSessionTracker::IsNativeMenuOrMenuModeActive() const noexcept {
    if (in_process_menu_owner_hwnd_ != nullptr) {
        if (ui::PopupMenuWindow::IsSharedMenuOpenForOwner(in_process_menu_owner_hwnd_)) {
            return true;
        }
        in_process_menu_owner_hwnd_ = nullptr;
    }

    if (invoked_tray_hwnd_ != nullptr &&
        ui::PopupMenuWindow::IsSharedMenuOpenForOwner(invoked_tray_hwnd_)) {
        return true;
    }

    if (IsNativePopupMenuVisible()) {
        return true;
    }

    const HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd != nullptr &&
        IsThreadInMenuMode(::GetWindowThreadProcessId(fg_hwnd, nullptr))) {
        return true;
    }

    if (IsYielding() && invoked_tray_hwnd_ != nullptr && ::IsWindow(invoked_tray_hwnd_)) {
        const DWORD invoked_tid =
            ::GetWindowThreadProcessId(invoked_tray_hwnd_, nullptr);
        if (IsThreadInMenuMode(invoked_tid)) {
            return true;
        }
    }

    return false;
}

bool TrayPopupSessionTracker::IsTrayMenuOrPopupActive() const noexcept {
    if (IsNativeMenuOrMenuModeActive()) {
        return true;
    }

    if (!IsYielding()) {
        return false;
    }

    const HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd != nullptr && IsActiveInvocationPopupWindow(fg_hwnd)) {
        return true;
    }

    if (invoked_tray_hwnd_ != nullptr || invoked_pid_ != 0) {
        struct EnumCtx {
            const TrayPopupSessionTracker* self = nullptr;
            bool found = false;
        } ctx{this, false};

        ::EnumWindows(
            [](HWND hwnd, LPARAM lparam) -> BOOL {
                auto* c = reinterpret_cast<EnumCtx*>(lparam);
                if (!::IsWindowVisible(hwnd)) {
                    return TRUE;
                }
                if (c->self->IsActiveInvocationPopupWindow(hwnd)) {
                    c->found = true;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));

        if (ctx.found) {
            return true;
        }
    }
    return false;
}

HWND TrayPopupSessionTracker::GetActiveForegroundPopupHwnd() const noexcept {
    if (!IsYielding()) {
        return nullptr;
    }

    const HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd != nullptr && ::IsWindowVisible(fg_hwnd) != FALSE &&
        IsActiveInvocationPopupWindow(fg_hwnd)) {
        return fg_hwnd;
    }

    if (latched_popup_hwnd_ != nullptr && ::IsWindowVisible(latched_popup_hwnd_) != FALSE &&
        IsActiveInvocationPopupWindow(latched_popup_hwnd_)) {
        return latched_popup_hwnd_;
    }

    return nullptr;
}

bool TrayPopupSessionTracker::IsPointInsideActiveTrayMenu(PointI screen_pt) const noexcept {
    if (in_process_menu_owner_hwnd_ != nullptr) {
        if (ui::PopupMenuWindow::IsSharedMenuOpenForOwner(in_process_menu_owner_hwnd_)) {
            if (ui::PopupMenuWindow::Shared().GetWindowBounds().Contains(screen_pt)) {
                return true;
            }
        } else {
            in_process_menu_owner_hwnd_ = nullptr;
        }
    }

    if (invoked_tray_hwnd_ != nullptr &&
        ui::PopupMenuWindow::IsSharedMenuOpenForOwner(invoked_tray_hwnd_) &&
        ui::PopupMenuWindow::Shared().GetWindowBounds().Contains(screen_pt)) {
        return true;
    }

    const POINT pt{screen_pt.x, screen_pt.y};
    HWND hit_hwnd = ::WindowFromPoint(pt);
    if (hit_hwnd == nullptr) {
        return false;
    }

    for (HWND cur = hit_hwnd; cur != nullptr; cur = ::GetParent(cur)) {
        wchar_t cls_buf[64]{};
        if (::GetClassNameW(cur, cls_buf, static_cast<int>(std::size(cls_buf))) > 0 &&
            std::wcscmp(cls_buf, L"#32768") == 0) {
            return true;
        }
    }

    const HWND root_hwnd = ::GetAncestor(hit_hwnd, GA_ROOT);
    const HWND check_hwnd = (root_hwnd != nullptr) ? root_hwnd : hit_hwnd;
    return IsActiveInvocationPopupWindow(check_hwnd);
}

bool TrayPopupSessionTracker::ShouldTreatAsOpenedAppWindow(
    HWND hwnd, bool from_activation, HWND ignore_hwnd) const {
    const uint64_t now_ms = ::GetTickCount64();
    if (!IsActive() || !IsOpenedAppOrDialogWindow(hwnd, ignore_hwnd)) {
        return false;
    }
    if (IsYielding() && IsTrayMenuOrPopupActive()) {
        return false;
    }
    if (IsPostMenuLaunchWatch() && IsPostMenuLaunchWatchExpired(now_ms)) {
        return false;
    }

    if (!WasVisibleUnminimizedBeforeInvoke(hwnd)) {
        return true;
    }

    if (!from_activation && hwnd != ::GetForegroundWindow()) {
        return false;
    }

    DWORD hwnd_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &hwnd_pid);

    // When switching directly from Menu 1 to Icon 2, ignore Menu 1's process regaining
    // focus during Icon 2's initial grace window.
    if (IsSupersededAppPid(hwnd_pid, now_ms) && !saw_popup_or_menu_ &&
        IsWithinInitialGrace(now_ms)) {
        return false;
    }

    if (IsPostMenuLaunchWatch()) {
        if (menu_cancelled_) {
            return false;
        }
        return hwnd != pre_invoke_fg_hwnd_ && hwnd != fg_seen_while_menu_open_;
    }

    if (hwnd != pre_invoke_fg_hwnd_) {
        if (menu_cancelled_) {
            return false;
        }
        if (invoked_is_right_click_ &&
            (hwnd == invoked_tray_hwnd_ || IsRelatedToInvokedTrayApp(hwnd_pid))) {
            const bool within_pre_menu =
                !saw_popup_or_menu_ &&
                invoked_tick_ms_ != 0 &&
                (now_ms - invoked_tick_ms_ < kRightClickPreMenuWindowMs);
            if (within_pre_menu) {
                return false;
            }
        }
        return true;
    }

    if (invoked_is_double_click_ && !saw_popup_or_menu_ && !IsTrayMenuOrPopupActive()) {
        if (IsRelatedToInvokedTrayApp(hwnd_pid)) {
            return true;
        }
    }

    return false;
}

bool TrayPopupSessionTracker::HasForegroundShiftedToUnrelatedWindow() const noexcept {
    if (!IsYielding() || IsNativeMenuOrMenuModeActive()) {
        return false;
    }

    const HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd == nullptr) {
        return false;
    }

    DWORD fg_pid = 0;
    ::GetWindowThreadProcessId(fg_hwnd, &fg_pid);
    if (fg_pid == ::GetCurrentProcessId()) {
        // Ignore temporary foreground acquisition on Shell_TrayWnd during dispatch.
        if (os::Win32Window::IsTaskbarWindowHandle(fg_hwnd)) {
            return false;
        }
        return true;
    }

    if (fg_hwnd == latched_popup_hwnd_ || IsActiveInvocationPopupWindow(fg_hwnd)) {
        saw_popup_take_foreground_ = true;
        return false;
    }

    if (fg_hwnd == invoked_tray_hwnd_ || IsRelatedToInvokedTrayApp(fg_pid)) {
        return false;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (IsSupersededAppPid(fg_pid, now_ms) && !saw_popup_or_menu_ &&
        IsWithinInitialGrace(now_ms)) {
        return false;
    }

    // Foreground belongs to an unrelated process: either it moved away from a popup that had
    // previously taken foreground (even back to pre_invoke_fg_hwnd_), or it switched to a new app.
    return saw_popup_take_foreground_ || (fg_hwnd != pre_invoke_fg_hwnd_);
}

void TrayPopupSessionTracker::DemoteWindowBehindActivePopups(HWND target_hwnd) const noexcept {
    if (target_hwnd == nullptr || !::IsWindow(target_hwnd) || !::IsWindowVisible(target_hwnd)) {
        return;
    }

    const bool has_topmost =
        (::GetWindowLongPtrW(target_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    if (has_topmost) {
        ::SetWindowPos(
            target_hwnd,
            HWND_NOTOPMOST,
            0,
            0,
            0,
            0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }

    RECT target_rc{};
    if (!::GetWindowRect(target_hwnd, &target_rc)) {
        return;
    }

    struct ZOrderCtx {
        const TrayPopupSessionTracker* self = nullptr;
        HWND target_hwnd = nullptr;
        RECT target_rc{};
        bool seen_target = false;
        HWND lowest_occluded_popup = nullptr;
    } zctx{this, target_hwnd, target_rc, false, nullptr};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<ZOrderCtx*>(lparam);
            if (hwnd == c->target_hwnd) {
                c->seen_target = true;
                return TRUE;
            }
            if (!c->seen_target || !::IsWindowVisible(hwnd)) {
                return TRUE;
            }
            RECT rc{};
            bool is_popup = false;
            wchar_t cls_buf[32]{};
            if (::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf))) > 0 &&
                std::wcscmp(cls_buf, L"#32768") == 0) {
                is_popup = (::GetWindowRect(hwnd, &rc) != FALSE);
            } else {
                is_popup = c->self->IsActiveInvocationPopupWindow(hwnd, &rc);
            }
            if (!is_popup) {
                return TRUE;
            }
            RECT overlap{};
            if (::IntersectRect(&overlap, &c->target_rc, &rc)) {
                c->lowest_occluded_popup = hwnd;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&zctx));

    if (zctx.lowest_occluded_popup != nullptr) {
        ::SetWindowPos(
            target_hwnd,
            zctx.lowest_occluded_popup,
            0,
            0,
            0,
            0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
}

} // namespace liteshell::modules::taskbar
