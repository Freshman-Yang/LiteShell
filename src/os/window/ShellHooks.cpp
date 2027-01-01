#include "os/pch.h"
#include "os/window/ShellHooks.h"
#include "os/system/UiAccessClient.h"
#include "common/Logger.h"

namespace liteshell::os {

namespace {

using SetShellWindowFn = BOOL(WINAPI*)(HWND);
using SetTaskmanWindowFn = BOOL(WINAPI*)(HWND);
using RegisterShellHookFn = BOOL(WINAPI*)(HWND, DWORD);

RegisterShellHookFn GetRegisterShellHookFn() noexcept {
    static const auto fn = []() noexcept -> RegisterShellHookFn {
        HMODULE shell32 = ::GetModuleHandleW(L"shell32.dll");
        if (!shell32) {
            shell32 = ::LoadLibraryW(L"shell32.dll");
        }
        if (!shell32) {
            return nullptr;
        }
        return reinterpret_cast<RegisterShellHookFn>(
            ::GetProcAddress(shell32, MAKEINTRESOURCEA(181)));
    }();
    return fn;
}

struct ShellHookGetMinRectInfo {
    HWND hwnd;
    SHORT left;
    SHORT top;
    SHORT right;
    SHORT bottom;
};

std::atomic<HWND> g_suppress_min_rect_hwnd{nullptr};

SetShellWindowFn GetSetShellWindowFn() noexcept {
    static const auto fn = []() noexcept -> SetShellWindowFn {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        if (!user32) {
            return nullptr;
        }
        return reinterpret_cast<SetShellWindowFn>(
            ::GetProcAddress(user32, "SetShellWindow"));
    }();
    return fn;
}

SetTaskmanWindowFn GetSetTaskmanWindowFn() noexcept {
    static const auto fn = []() noexcept -> SetTaskmanWindowFn {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        if (!user32) {
            return nullptr;
        }
        return reinterpret_cast<SetTaskmanWindowFn>(
            ::GetProcAddress(user32, "SetTaskmanWindow"));
    }();
    return fn;
}

using GhostWindowFromHungWindowFn = HWND(WINAPI*)(HWND);
using GetWindowBandFn = BOOL(WINAPI*)(HWND, DWORD*);

struct NtProcessBasicInformation {
    LONG ExitStatus;
    PVOID PebBaseAddress;
    ULONG_PTR AffinityMask;
    LONG BasePriority;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR InheritedFromUniqueProcessId;
};
static_assert(sizeof(NtProcessBasicInformation) == 48, "64-bit PROCESS_BASIC_INFORMATION layout");

using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

GetWindowBandFn GetGetWindowBandFn() noexcept {
    static const auto fn = []() noexcept -> GetWindowBandFn {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        if (!user32) {
            return nullptr;
        }
        return reinterpret_cast<GetWindowBandFn>(
            ::GetProcAddress(user32, "GetWindowBand"));
    }();
    return fn;
}

[[nodiscard]] DWORD GetDirectParentPid(DWORD pid) noexcept {
    if (pid == 0) {
        return 0;
    }
    static const auto pfn = []() noexcept -> NtQueryInformationProcessFn {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) {
            return nullptr;
        }
        return reinterpret_cast<NtQueryInformationProcessFn>(
            ::GetProcAddress(ntdll, "NtQueryInformationProcess"));
    }();
    if (!pfn) {
        return 0;
    }
    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hproc == nullptr) {
        return 0;
    }
    NtProcessBasicInformation pbi{};
    ULONG ret_len = 0;
    const LONG status = pfn(hproc, 0 /* ProcessBasicInformation */, &pbi, sizeof(pbi), &ret_len);
    ::CloseHandle(hproc);
    if (status < 0) {
        return 0;
    }
    return static_cast<DWORD>(pbi.InheritedFromUniqueProcessId);
}

[[nodiscard]] bool IsSameOrDescendantPid(DWORD pid, DWORD ancestor_pid) noexcept {
    if (pid == 0 || ancestor_pid == 0) {
        return false;
    }
    if (pid == ancestor_pid) {
        return true;
    }
    DWORD cur = pid;
    for (int depth = 0; depth < 4 && cur != 0; ++depth) {
        const DWORD parent = GetDirectParentPid(cur);
        if (parent == 0 || parent == cur) {
            break;
        }
        if (parent == ancestor_pid) {
            return true;
        }
        cur = parent;
    }
    return false;
}

[[nodiscard]] bool IsProcessExited(DWORD pid) noexcept {
    if (pid == 0) {
        return true;
    }
    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hproc == nullptr) {
        return ::GetLastError() == ERROR_INVALID_PARAMETER;
    }
    DWORD exit_code = STILL_ACTIVE;
    const BOOL ok = ::GetExitCodeProcess(hproc, &exit_code);
    ::CloseHandle(hproc);
    return ok != FALSE && exit_code != STILL_ACTIVE;
}

[[nodiscard]] std::wstring QueryProcessImagePathQuick(DWORD pid) noexcept {
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return {};
    }
    wchar_t img[MAX_PATH * 4]{};
    DWORD len = static_cast<DWORD>(std::size(img));
    std::wstring result;
    if (::QueryFullProcessImageNameW(proc, 0, img, &len) != FALSE && len > 0) {
        result.assign(img, len);
    }
    ::CloseHandle(proc);
    return result;
}

[[nodiscard]] std::wstring_view StripExtendedPathPrefix(std::wstring_view path) noexcept {
    if (path.size() >= 4 && path.compare(0, 4, L"\\\\?\\") == 0) {
        return path.substr(4);
    }
    return path;
}

[[nodiscard]] bool EqualsImagePathIgnoreCase(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    const std::wstring_view sa = StripExtendedPathPrefix(a);
    const std::wstring_view sb = StripExtendedPathPrefix(b);
    if (sa.empty() || sa.size() != sb.size()) {
        return false;
    }
    return ::_wcsnicmp(sa.data(), sb.data(), sa.size()) == 0;
}

[[nodiscard]] bool DoesWindowMatchExpectedLaunchPid(
    HWND hwnd,
    DWORD wnd_pid,
    uint32_t expected_pid,
    std::wstring_view expected_exe_path,
    bool allow_empty_pid_wildcard = true) noexcept {
    if (expected_pid == 0 && expected_exe_path.empty()) {
        return allow_empty_pid_wildcard;
    }
    if (expected_pid != 0 && IsSameOrDescendantPid(wnd_pid, expected_pid)) {
        return true;
    }
    if (!expected_exe_path.empty()) {
        const std::wstring wnd_img = QueryProcessImagePathQuick(wnd_pid);
        if (EqualsImagePathIgnoreCase(wnd_img, expected_exe_path)) {
            return true;
        }
    }
    // UWP / packaged apps activated via IApplicationActivationManager host their UI inside
    // ApplicationFrameWindow (owned by ApplicationFrameHost.exe), while expected_pid is the
    // CoreWindow app process PID. Inspect the inner CoreWindow's PID before rejecting.
    wchar_t cls[64]{};
    if (::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0 &&
        std::wcscmp(cls, L"ApplicationFrameWindow") == 0) {
        if (const HWND core = ::FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
            core != nullptr) {
            DWORD core_pid = 0;
            ::GetWindowThreadProcessId(core, &core_pid);
            if (expected_pid != 0 && IsSameOrDescendantPid(core_pid, expected_pid)) {
                return true;
            }
        }
    }
    if (expected_pid == 0) {
        // When ShellExecuteExW returned no process handle (child_pid == 0), launcher-wrapper
        // shortcuts (e.g. Squirrel Update.exe --processStart App.exe) spawn a different exe than
        // the .lnk target. Allow promotion under the short-lived shell-holds-foreground guard,
        // while strict cross-workspace callers pass allow_empty_pid_wildcard=false.
        return allow_empty_pid_wildcard;
    }
    // Transient stub/single-instance forwarders (e.g. Chrome/Edge/VSCode/Notepad++ opening
    // a new window in an existing instance) exit immediately after delegating via IPC.
    // Once expected_pid has exited, allow the newly shown window under the existing
    // short-lived, shell-holds-foreground, single-shot guards.
    return IsProcessExited(expected_pid);
}

[[nodiscard]] bool GetVisibleFrameRect(HWND hwnd, RECT& out_rc) noexcept {
    if (SUCCEEDED(::DwmGetWindowAttribute(
            hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &out_rc, sizeof(out_rc))) &&
        (out_rc.right - out_rc.left) > 0 &&
        (out_rc.bottom - out_rc.top) > 0) {
        return true;
    }
    return ::GetWindowRect(hwnd, &out_rc) != FALSE &&
           (out_rc.right - out_rc.left) > 0 &&
           (out_rc.bottom - out_rc.top) > 0;
}

struct PendingUserLaunchState {
    uint64_t token = 0;
    uint64_t deadline_ms = 0;
    uint32_t expected_pid = 0;
    std::wstring expected_exe_path;
};

struct PendingLaunchRelocationState {
    uint64_t token = 0;
    uint64_t deadline_ms = 0;
    HMONITOR target_monitor = nullptr;
    ShellHooks::LaunchRelocateMatcher matcher = ShellHooks::LaunchRelocateMatcher::None;
    std::vector<HWND> excluded_hwnds;
};

struct PendingRelocationSettleState {
    HWND hwnd = nullptr;
    HMONITOR target_monitor = nullptr;
    bool restore_maximized = false;
    bool enforce_center = false;
    uint8_t remaining_passes = 0;
    uint8_t total_passes = 0;
};

std::mutex g_pending_launch_mutex;
PendingUserLaunchState g_pending_launch{};
std::atomic<uint64_t> g_pending_launch_deadline_atomic{0};
PendingLaunchRelocationState g_pending_relocate{};
std::atomic<uint64_t> g_pending_relocate_deadline_atomic{0};
PendingRelocationSettleState g_pending_relocate_settle{};
HWND g_recent_promoted_hwnd = nullptr;
uint64_t g_recent_promoted_deadline_ms = 0;
std::atomic<uint64_t> g_recent_promoted_deadline_atomic{0};
std::atomic<uint64_t> g_next_launch_token{1};
std::mutex g_user_launch_cb_mutex;
ShellHooks::UserLaunchCompletedCallback g_user_launch_completed_cb;

void ClearPendingUserLaunchIfTokenMatches(uint64_t token, bool force_clear = false) noexcept {
    std::scoped_lock lock(g_pending_launch_mutex);
    if (force_clear || g_pending_launch.token == token) {
        g_pending_launch = {};
        g_pending_launch_deadline_atomic.store(0, std::memory_order_release);
    }
}

void ClearPendingLaunchRelocationIfTokenMatches(uint64_t token, bool force_clear = false) noexcept {
    std::scoped_lock lock(g_pending_launch_mutex);
    if (force_clear || g_pending_relocate.token == token) {
        g_pending_relocate = {};
        g_pending_relocate_deadline_atomic.store(0, std::memory_order_release);
    }
}

[[nodiscard]] std::wstring_view ExtractImageBasenameView(std::wstring_view path) noexcept {
    const size_t slash = path.find_last_of(L"\\/");
    return (slash != std::wstring_view::npos) ? path.substr(slash + 1) : path;
}

[[nodiscard]] bool EqualsAsciiIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() && ::_wcsnicmp(a.data(), b.data(), a.size()) == 0;
}

[[nodiscard]] bool StartsWithAsciiIgnoreCase(std::wstring_view s, std::wstring_view prefix) noexcept {
    return s.size() >= prefix.size() && ::_wcsnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}

[[nodiscard]] UINT QueryMonitorDpiSafe(HMONITOR monitor) noexcept {
    if (monitor == nullptr) {
        return 96u;
    }
    using FnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static const FnGetDpiForMonitor s_get_dpi_for_monitor = []() noexcept {
        HMODULE shcore = ::GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        return (shcore != nullptr)
            ? reinterpret_cast<FnGetDpiForMonitor>(::GetProcAddress(shcore, "GetDpiForMonitor"))
            : nullptr;
    }();
    UINT dpi_x = 96u;
    UINT dpi_y = 96u;
    if (s_get_dpi_for_monitor != nullptr &&
        SUCCEEDED(s_get_dpi_for_monitor(monitor, 0 /* MDT_EFFECTIVE_DPI */, &dpi_x, &dpi_y)) &&
        dpi_x >= 96u) {
        return dpi_x;
    }
    return 96u;
}

[[nodiscard]] bool IsWindowPerMonitorDpiAware(HWND hwnd) noexcept {
    using FnGetWindowDpiAwarenessContext = DPI_AWARENESS_CONTEXT(WINAPI*)(HWND);
    using FnGetAwarenessFromDpiAwarenessContext = DPI_AWARENESS(WINAPI*)(DPI_AWARENESS_CONTEXT);
    static const auto s_get_ctx = []() noexcept {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        return (user32 != nullptr)
            ? reinterpret_cast<FnGetWindowDpiAwarenessContext>(
                  ::GetProcAddress(user32, "GetWindowDpiAwarenessContext"))
            : nullptr;
    }();
    static const auto s_get_awareness = []() noexcept {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        return (user32 != nullptr)
            ? reinterpret_cast<FnGetAwarenessFromDpiAwarenessContext>(
                  ::GetProcAddress(user32, "GetAwarenessFromDpiAwarenessContext"))
            : nullptr;
    }();
    if (s_get_ctx == nullptr || s_get_awareness == nullptr) {
        return false;
    }
    const DPI_AWARENESS_CONTEXT ctx = s_get_ctx(hwnd);
    return ctx != nullptr && s_get_awareness(ctx) == DPI_AWARENESS_PER_MONITOR_AWARE;
}

[[nodiscard]] bool IsRelocatableTopLevelWindow(
    HWND hwnd,
    ShellHooks::LaunchRelocateMatcher matcher,
    std::wstring_view class_name) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd) ||
        ::IsIconic(hwnd) || ShellHooks::IsWindowCloaked(hwnd)) {
        return false;
    }
    if (::GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return false;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) != 0) {
        return false;
    }
    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 64 || (rc.bottom - rc.top) < 64) {
        return false;
    }
    if (ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
        return true;
    }
    // Classic Win32 Control Panel PropertySheets (e.g. sysdm.cpl -> SystemPropertiesComputerName /
    // rundll32.exe) are #32770 dialogs owned by a hidden 0x0 helper window.
    if (matcher == ShellHooks::LaunchRelocateMatcher::ControlPanelCpl &&
        class_name == L"#32770") {
        const HWND owner = ::GetWindow(hwnd, GW_OWNER);
        return (owner == nullptr || !::IsWindowVisible(owner));
    }
    return false;
}

[[nodiscard]] bool DoesWindowMatchRelocateMatcher(
    DWORD wnd_pid,
    std::wstring_view class_name,
    ShellHooks::LaunchRelocateMatcher matcher) noexcept {
    switch (matcher) {
        case ShellHooks::LaunchRelocateMatcher::MmcConsole: {
            if (EqualsAsciiIgnoreCase(class_name, L"MMCMainFrame")) {
                return true;
            }
            const std::wstring img = QueryProcessImagePathQuick(wnd_pid);
            return EqualsAsciiIgnoreCase(ExtractImageBasenameView(img), L"mmc.exe");
        }
        case ShellHooks::LaunchRelocateMatcher::ControlPanelCpl: {
            const bool is_cabinet = EqualsAsciiIgnoreCase(class_name, L"CabinetWClass");
            const bool is_dialog = (!is_cabinet && class_name == L"#32770");
            if (!is_cabinet && !is_dialog) {
                return false;
            }
            const std::wstring img = QueryProcessImagePathQuick(wnd_pid);
            const std::wstring_view base = ExtractImageBasenameView(img);
            if (is_cabinet) {
                return EqualsAsciiIgnoreCase(base, L"explorer.exe");
            }
            return EqualsAsciiIgnoreCase(base, L"rundll32.exe") ||
                   EqualsAsciiIgnoreCase(base, L"control.exe") ||
                   EqualsAsciiIgnoreCase(base, L"dllhost.exe") ||
                   StartsWithAsciiIgnoreCase(base, L"systemproperties");
        }
        case ShellHooks::LaunchRelocateMatcher::TaskManager: {
            if (EqualsAsciiIgnoreCase(class_name, L"TaskManagerWindow")) {
                return true;
            }
            const std::wstring img = QueryProcessImagePathQuick(wnd_pid);
            return EqualsAsciiIgnoreCase(ExtractImageBasenameView(img), L"taskmgr.exe");
        }
        case ShellHooks::LaunchRelocateMatcher::Terminal: {
            if (EqualsAsciiIgnoreCase(class_name, L"CASCADIA_HOSTING_WINDOW_CLASS") ||
                EqualsAsciiIgnoreCase(class_name, L"ConsoleWindowClass")) {
                return true;
            }
            const std::wstring img = QueryProcessImagePathQuick(wnd_pid);
            const std::wstring_view base = ExtractImageBasenameView(img);
            return EqualsAsciiIgnoreCase(base, L"windowsterminal.exe") ||
                   EqualsAsciiIgnoreCase(base, L"powershell.exe") ||
                   EqualsAsciiIgnoreCase(base, L"pwsh.exe") ||
                   EqualsAsciiIgnoreCase(base, L"cmd.exe") ||
                   EqualsAsciiIgnoreCase(base, L"conhost.exe");
        }
        case ShellHooks::LaunchRelocateMatcher::None:
        default:
            return false;
    }
}

void MoveWindowCenteredToWorkArea(
    HWND hwnd,
    const RECT& work,
    int cur_w,
    int cur_h,
    int est_w,
    int est_h) noexcept {
    const int work_w = work.right - work.left;
    const int work_h = work.bottom - work.top;
    const bool resizable = (::GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_THICKFRAME) != 0;
    if (resizable && (cur_w > work_w || cur_h > work_h)) {
        const int clamped_w = (std::min)(cur_w, work_w);
        const int clamped_h = (std::min)(cur_h, work_h);
        const int cx = work.left + (std::max)(0, (work_w - clamped_w) / 2);
        const int cy = work.top + (std::max)(0, (work_h - clamped_h) / 2);
        (void)uiaccess::SetWindowPosWithFallback(
            hwnd,
            nullptr,
            cx,
            cy,
            clamped_w,
            clamped_h,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        return;
    }
    const int target_x = work.left + (std::max)(0, (work_w - est_w) / 2);
    const int target_y = work.top + (std::max)(0, (work_h - est_h) / 2);
    (void)uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        target_x,
        target_y,
        0,
        0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

void PerformWindowMonitorRelocationStep(
    HWND hwnd,
    HMONITOR target_monitor,
    bool is_settle_pass,
    bool& inout_restore_maximized,
    bool& inout_enforce_center) noexcept {
    if (hwnd == nullptr || target_monitor == nullptr || !::IsWindow(hwnd) ||
        !::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return;
    }

    MONITORINFO target_mi{};
    target_mi.cbSize = sizeof(target_mi);
    if (::GetMonitorInfoW(target_monitor, &target_mi) == FALSE) {
        return;
    }

    const RECT work = target_mi.rcWork;
    const int work_w = work.right - work.left;
    const int work_h = work.bottom - work.top;
    if (work_w <= 0 || work_h <= 0) {
        return;
    }

    const HMONITOR cur_mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const bool zoomed = (::IsZoomed(hwnd) != FALSE);

    RECT rc{};
    if (::GetWindowRect(hwnd, &rc) == FALSE) {
        return;
    }
    const int cur_w = rc.right - rc.left;
    const int cur_h = rc.bottom - rc.top;
    if (cur_w <= 0 || cur_h <= 0) {
        return;
    }

    if (!is_settle_pass) {
        if (cur_mon == target_monitor) {
            return;
        }
        if (zoomed) {
            // Un-maximize first and let the settle pass move once normal so cross-process
            // SW_SHOWNORMAL does not race ahead/behind SetWindowPos and restore rcNormalPosition.
            inout_restore_maximized = true;
            (void)uiaccess::ShowWindowWithFallback(hwnd, SW_SHOWNORMAL, true);
            return;
        }
        int est_w = cur_w;
        int est_h = cur_h;
        if (IsWindowPerMonitorDpiAware(hwnd)) {
            const UINT cur_dpi = QueryMonitorDpiSafe(cur_mon);
            const UINT target_dpi = QueryMonitorDpiSafe(target_monitor);
            if (cur_dpi != 0 && target_dpi != 0 && cur_dpi != target_dpi) {
                est_w = ::MulDiv(cur_w, static_cast<int>(target_dpi), static_cast<int>(cur_dpi));
                est_h = ::MulDiv(cur_h, static_cast<int>(target_dpi), static_cast<int>(cur_dpi));
            }
        }
        MoveWindowCenteredToWorkArea(hwnd, work, cur_w, cur_h, est_w, est_h);
        return;
    }

    // Settle pass: restore maximized state once landed on target monitor, or re-center/clamp
    // after cross-DPI WM_DPICHANGED resizing / late app-side SetWindowPlacement.
    if (inout_restore_maximized) {
        if (zoomed) {
            if (cur_mon == target_monitor) {
                inout_restore_maximized = false;
            } else {
                (void)uiaccess::ShowWindowWithFallback(hwnd, SW_SHOWNORMAL, true);
            }
            return;
        }
        if (cur_mon != target_monitor) {
            MoveWindowCenteredToWorkArea(hwnd, work, cur_w, cur_h, cur_w, cur_h);
        } else {
            (void)uiaccess::ShowWindowWithFallback(hwnd, SW_SHOWMAXIMIZED, true);
            inout_restore_maximized = false;
        }
        return;
    }

    if (zoomed && cur_mon == target_monitor) {
        return;
    }

    const int ideal_x = work.left + (std::max)(0, (work_w - cur_w) / 2);
    const int ideal_y = work.top + (std::max)(0, (work_h - cur_h) / 2);
    const bool wrong_monitor = (cur_mon != target_monitor);
    if (wrong_monitor) {
        inout_enforce_center = true;
    }
    const bool clipped =
        (rc.left < work.left || rc.top < work.top ||
         rc.right > work.right || rc.bottom > work.bottom);
    const bool off_center =
        inout_enforce_center &&
        (std::abs(rc.left - ideal_x) > 48 || std::abs(rc.top - ideal_y) > 48);

    if (!wrong_monitor && !clipped && !off_center) {
        return;
    }

    if (zoomed && wrong_monitor) {
        inout_restore_maximized = true;
        (void)uiaccess::ShowWindowWithFallback(hwnd, SW_SHOWNORMAL, true);
        return;
    }

    MoveWindowCenteredToWorkArea(hwnd, work, cur_w, cur_h, cur_w, cur_h);
}

void TryRelocatePendingUserLaunchWindow(
    HWND hwnd,
    HWND timer_host_hwnd,
    UINT_PTR settle_timer_id,
    UINT settle_interval_ms,
    bool& timer_armed) noexcept {
    const uint64_t deadline_fast =
        g_pending_relocate_deadline_atomic.load(std::memory_order_acquire);
    if (deadline_fast == 0 || hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms > deadline_fast) {
        std::scoped_lock lock(g_pending_launch_mutex);
        if (g_pending_relocate.deadline_ms != 0 && now_ms > g_pending_relocate.deadline_ms) {
            g_pending_relocate = {};
            g_pending_relocate_deadline_atomic.store(0, std::memory_order_release);
        }
        return;
    }

    const DWORD self_pid = ::GetCurrentProcessId();
    DWORD wnd_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &wnd_pid);
    if (wnd_pid == 0 || wnd_pid == self_pid || hwnd == ::GetShellWindow()) {
        return;
    }

    PendingLaunchRelocationState snap{};
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        snap = g_pending_relocate;
    }
    if (snap.token == 0 || snap.target_monitor == nullptr ||
        snap.matcher == ShellHooks::LaunchRelocateMatcher::None ||
        now_ms > snap.deadline_ms) {
        ClearPendingLaunchRelocationIfTokenMatches(snap.token);
        return;
    }

    wchar_t class_buf[128]{};
    const int class_len = ::GetClassNameW(hwnd, class_buf, static_cast<int>(std::size(class_buf)));
    const std::wstring_view class_name(
        class_buf, class_len > 0 ? static_cast<size_t>(class_len) : 0u);

    if (!IsRelocatableTopLevelWindow(hwnd, snap.matcher, class_name)) {
        return;
    }

    if (std::find(snap.excluded_hwnds.begin(), snap.excluded_hwnds.end(), hwnd) !=
        snap.excluded_hwnds.end()) {
        return;
    }

    if (!DoesWindowMatchRelocateMatcher(wnd_pid, class_name, snap.matcher)) {
        return;
    }

    // Consume one-shot pending launch relocation now that we matched the new window.
    ClearPendingLaunchRelocationIfTokenMatches(snap.token);

    bool restore_maximized = false;
    const HMONITOR cur_mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const bool needs_move = (cur_mon != snap.target_monitor);
    bool enforce_center = needs_move;
    if (needs_move) {
        PerformWindowMonitorRelocationStep(
            hwnd,
            snap.target_monitor,
            /*is_settle_pass=*/false,
            restore_maximized,
            enforce_center);
    }

    // Arm short settle passes for cross-DPI WM_DPICHANGED re-centering and late app
    // SetWindowPlacement (notably mmc.exe restoring hardcoded .msc XML coordinates).
    if ((needs_move || snap.matcher == ShellHooks::LaunchRelocateMatcher::MmcConsole) &&
        timer_host_hwnd != nullptr && ::IsWindow(timer_host_hwnd)) {
        {
            std::scoped_lock lock(g_pending_launch_mutex);
            g_pending_relocate_settle.hwnd = hwnd;
            g_pending_relocate_settle.target_monitor = snap.target_monitor;
            g_pending_relocate_settle.restore_maximized = restore_maximized;
            g_pending_relocate_settle.enforce_center = enforce_center;
            g_pending_relocate_settle.remaining_passes = 2u;
            g_pending_relocate_settle.total_passes = 0u;
        }
        if (::SetTimer(timer_host_hwnd, settle_timer_id, settle_interval_ms, nullptr) != 0) {
            timer_armed = true;
        }
    }
}

void EnsureForegroundAndRaised(HWND target) noexcept {
    if (target == nullptr || !::IsWindow(target)) {
        return;
    }
    const bool same_thread =
        (::GetWindowThreadProcessId(target, nullptr) == ::GetCurrentThreadId());
    if (::GetForegroundWindow() == target) {
        if (ShellHooks::IsWindowOccludedByNormalSibling(target)) {
            UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
            if (!same_thread) {
                flags |= SWP_ASYNCWINDOWPOS;
            }
            (void)uiaccess::SetWindowPosWithFallback(target, HWND_TOP, 0, 0, 0, 0, flags);
        }
        return;
    }
    const BOOL fg_ok = ::SetForegroundWindow(target);
    if (same_thread) {
        if (!fg_ok || ::GetForegroundWindow() != target ||
            ShellHooks::IsWindowOccludedByNormalSibling(target)) {
            (void)::SetWindowPos(
                target,
                HWND_TOP,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            ::SwitchToThisWindow(target, TRUE);
        }
        return;
    }
    // Cross-thread SetForegroundWindow posts QEVENT_ACTIVATE asynchronously, so
    // GetForegroundWindow() does not update synchronously on return. Never call blocking
    // BringWindowToTop/synchronous SetWindowPos on a foreign thread (risks UI deadlock on
    // busy/hung apps); only fall back to UIAccess helper or async SwitchToThisWindow if denied.
    if (!fg_ok) {
        if (!uiaccess::ActivateWindowViaHelper(target)) {
            ::SwitchToThisWindow(target, TRUE);
        }
    }
}

void TryPromotePendingUserLaunchWindow(HWND hwnd) noexcept {
    const uint64_t deadline_fast = g_pending_launch_deadline_atomic.load(std::memory_order_acquire);
    if (deadline_fast == 0 || hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms > deadline_fast) {
        ClearPendingUserLaunchIfTokenMatches(0, /*force_clear=*/true);
        return;
    }

    const DWORD self_pid = ::GetCurrentProcessId();
    DWORD wnd_pid = 0;
    ::GetWindowThreadProcessId(hwnd, &wnd_pid);
    if (wnd_pid == 0 || wnd_pid == self_pid || hwnd == ::GetShellWindow()) {
        return;
    }

    if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd) || ShellHooks::IsWindowCloaked(hwnd)) {
        return;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)) != 0) {
        return;
    }
    if (!ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
        return;
    }

    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 64 || (rc.bottom - rc.top) < 64) {
        return;
    }

    const HWND fg = ::GetForegroundWindow();
    if (fg == hwnd) {
        ClearPendingUserLaunchIfTokenMatches(0, /*force_clear=*/true);
        if (ShellHooks::IsWindowOccludedByNormalSibling(hwnd)) {
            EnsureForegroundAndRaised(hwnd);
        }
        return;
    }

    bool shell_holds_fg = (fg == nullptr || fg == ::GetShellWindow());
    if (!shell_holds_fg) {
        DWORD fg_pid = 0;
        ::GetWindowThreadProcessId(fg, &fg_pid);
        shell_holds_fg = (fg_pid == self_pid);
    }
    if (!shell_holds_fg) {
        // User has already moved foreground to another external app; do not steal focus.
        ClearPendingUserLaunchIfTokenMatches(0, /*force_clear=*/true);
        return;
    }

    PendingUserLaunchState snap{};
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        snap = g_pending_launch;
    }
    if (snap.token == 0 || now_ms > snap.deadline_ms) {
        ClearPendingUserLaunchIfTokenMatches(snap.token);
        return;
    }

    if (!DoesWindowMatchExpectedLaunchPid(hwnd, wnd_pid, snap.expected_pid, snap.expected_exe_path)) {
        return;
    }

    {
        std::scoped_lock lock(g_pending_launch_mutex);
        if (g_pending_launch.token == snap.token) {
            g_pending_launch = {};
            g_pending_launch_deadline_atomic.store(0, std::memory_order_release);
        }
        const uint64_t recent_deadline = now_ms + 500ULL;
        g_recent_promoted_hwnd = hwnd;
        g_recent_promoted_deadline_ms = recent_deadline;
        g_recent_promoted_deadline_atomic.store(recent_deadline, std::memory_order_release);
    }
    (void)::AllowSetForegroundWindow(wnd_pid);
    EnsureForegroundAndRaised(hwnd);
}

GhostWindowFromHungWindowFn GetGhostWindowFromHungWindowFn() noexcept {
    static const auto fn = []() noexcept -> GhostWindowFromHungWindowFn {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        if (!user32) {
            return nullptr;
        }
        return reinterpret_cast<GhostWindowFromHungWindowFn>(
            ::GetProcAddress(user32, "GhostWindowFromHungWindow"));
    }();
    return fn;
}

[[nodiscard]] HWND TryGetGhostWindowForHungWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return nullptr;
    }
    if (auto fn = GetGhostWindowFromHungWindowFn()) {
        const HWND ghost = fn(hwnd);
        if (ghost != nullptr && ::IsWindow(ghost)) {
            return ghost;
        }
    }
    return nullptr;
}

std::mutex g_active_instances_mutex;
std::vector<ShellHooks*> g_active_instances;

struct ChildWindowCheckContext {
    bool has_active_uwp_child = false;
};

BOOL CALLBACK CheckUwpFrameChildProc(HWND child_hwnd, LPARAM lparam) noexcept {
    auto* ctx = reinterpret_cast<ChildWindowCheckContext*>(lparam);
    if (!ctx) {
        return FALSE;
    }
    wchar_t cls[128]{};
    const int len = ::GetClassNameW(child_hwnd, cls, static_cast<int>(std::size(cls)));
    if (len > 0) {
        std::wstring_view view(cls, static_cast<size_t>(len));
        if (view == L"Windows.UI.Core.CoreWindow") {
            if (::IsWindowVisible(child_hwnd) && !ShellHooks::IsWindowCloaked(child_hwnd)) {
                ctx->has_active_uwp_child = true;
                return FALSE;
            }
        }
    }
    return TRUE;
}

[[nodiscard]] bool IsIgnoredFloatingOverlayWindow(HWND hwnd, LONG_PTR ex_style) noexcept {
    if ((ex_style & WS_EX_APPWINDOW) != 0) {
        return false;
    }
    const bool is_tool_window = (ex_style & WS_EX_TOOLWINDOW) != 0;
    const bool is_no_activate = (ex_style & WS_EX_NOACTIVATE) != 0;
    const bool is_transparent = (ex_style & WS_EX_TRANSPARENT) != 0;
    if ((is_tool_window && (is_transparent || is_no_activate)) ||
        (is_no_activate && is_transparent)) {
        return true;
    }
    // Reject UpdateLayeredWindow per-pixel alpha tool overlays (e.g. unlocked
    // desktop lyrics / widgets / OSDs) that emit EVENT_OBJECT_LOCATIONCHANGE on
    // every animation frame even without WS_EX_TRANSPARENT / WS_EX_NOACTIVATE.
    if (is_tool_window && (ex_style & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (::GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) == FALSE) {
            return true;
        }
    }
    return false;
}

void ClampMisplacedOpenWithDialog(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    wchar_t cls[64]{};
    const int len = ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    if (len <= 0 || cls[0] != L'O') {
        return;
    }
    const std::wstring_view view(cls, static_cast<size_t>(len));
    if (view != L"Open With" && view != L"Open With Dummy Window Class For Interim Dialog") {
        return;
    }

    RECT rc{};
    if (::GetWindowRect(hwnd, &rc) == FALSE) {
        return;
    }
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 200) {
        return;
    }

    const int cur_center_x = rc.left + w / 2;
    const int cur_center_y = rc.top + h / 2;

    HMONITOR wnd_mon = ::MonitorFromPoint(
        POINT{cur_center_x, cur_center_y}, MONITOR_DEFAULTTONEAREST);
    MONITORINFO wnd_mi{sizeof(wnd_mi)};
    if (h >= 200 && wnd_mon != nullptr && ::GetMonitorInfoW(wnd_mon, &wnd_mi) != FALSE) {
        const RECT& work = wnd_mi.rcWork;
        const bool jumped_to_origin =
            (std::abs(cur_center_x) <= 24 && std::abs(cur_center_y) <= 24);
        const bool out_of_work_area =
            (rc.left < work.left - 16) ||
            (rc.top < work.top - 16) ||
            (rc.right > work.right + 16) ||
            (rc.bottom > work.bottom + 16);
        if (!jumped_to_origin && !out_of_work_area) {
            return;
        }
    }

    POINT cursor_pt{};
    ::GetCursorPos(&cursor_pt);
    HMONITOR target_mon = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO target_mi{sizeof(target_mi)};
    RECT work_rc{0, 0, 1920, 1080};
    if (target_mon != nullptr && ::GetMonitorInfoW(target_mon, &target_mi) != FALSE) {
        work_rc = target_mi.rcWork;
    } else if (wnd_mon != nullptr && wnd_mi.rcWork.right > wnd_mi.rcWork.left) {
        work_rc = wnd_mi.rcWork;
    }

    const int work_w = (std::max)(1, static_cast<int>(work_rc.right - work_rc.left));
    const int work_h = (std::max)(1, static_cast<int>(work_rc.bottom - work_rc.top));

    if (h < 200) {
        const UINT dpi = ::GetDpiForWindow(hwnd);
        const float dpi_scale = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
        const int init_w = (std::max)(w, static_cast<int>(std::lround(448.0f * dpi_scale)));
        const int init_h = (std::min)(
            static_cast<int>(std::lround(624.0f * dpi_scale)),
            (std::max)(320, work_h - static_cast<int>(std::lround(50.0f * dpi_scale))));

        const int min_x = static_cast<int>(work_rc.left) + 8;
        const int min_y = static_cast<int>(work_rc.top) + 8;
        const int max_x = (std::max)(min_x, static_cast<int>(work_rc.right) - init_w - 8);
        const int max_y = (std::max)(min_y, static_cast<int>(work_rc.bottom) - init_h - 8);
        const int target_x = std::clamp(static_cast<int>(work_rc.left) + (work_w - init_w) / 2, min_x, max_x);
        const int target_y = std::clamp(static_cast<int>(work_rc.top) + (work_h - init_h) / 2, min_y, max_y);

        (void)uiaccess::SetWindowPosWithFallback(
            hwnd,
            nullptr,
            target_x,
            target_y,
            init_w,
            init_h,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        return;
    }

    const int min_x = static_cast<int>(work_rc.left) + 8;
    const int min_y = static_cast<int>(work_rc.top) + 8;
    const int max_x = (std::max)(min_x, static_cast<int>(work_rc.right) - w - 8);
    const int max_y = (std::max)(min_y, static_cast<int>(work_rc.bottom) - h - 8);
    const int target_x = std::clamp(static_cast<int>(work_rc.left) + (work_w - w) / 2, min_x, max_x);
    const int target_y = std::clamp(static_cast<int>(work_rc.top) + (work_h - h) / 2, min_y, max_y);

    (void)uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        target_x,
        target_y,
        0,
        0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

} // namespace

ShellHooks::~ShellHooks() noexcept {
    Shutdown();
}

bool ShellHooks::Initialize(HWND host_hwnd, EventCallback callback) {
    if (initialized_) {
        Shutdown();
    }
    if (host_hwnd == nullptr || !::IsWindow(host_hwnd)) {
        return false;
    }

    host_hwnd_ = host_hwnd;
    callback_ = std::move(callback);

    shell_hook_msg_id_ = ::RegisterWindowMessageW(L"SHELLHOOK");
    taskbar_button_created_msg_id_ = ::RegisterWindowMessageW(L"TaskbarButtonCreated");

    // Hide minimized window boxes so Windows never parks minimized windows
    // as small white title boxes at the bottom-left corner of the desktop.
    {
        MINIMIZEDMETRICS mm{};
        mm.cbSize = sizeof(MINIMIZEDMETRICS);
        if (::SystemParametersInfoW(SPI_GETMINIMIZEDMETRICS, sizeof(mm), &mm, 0)) {
            if ((mm.iArrange & ARW_HIDE) == 0) {
                mm.iArrange |= ARW_HIDE;
                (void)::SystemParametersInfoW(SPI_SETMINIMIZEDMETRICS, sizeof(mm), &mm, 0);
            }
        }
    }

    // Claim system Taskman window sovereignty before registering ShellHook
    RegisterAsTaskmanWindow(host_hwnd_);

    shell_hook_registered_ = (::RegisterShellHookWindow(host_hwnd_) != FALSE);
    if (auto reg_shell_hook = GetRegisterShellHookFn()) {
        if (reg_shell_hook(host_hwnd_, 3u) != FALSE) {
            shell_hook_registered_ = true;
        }
    }

    {
        std::scoped_lock lock(g_active_instances_mutex);
        if (std::find(g_active_instances.begin(), g_active_instances.end(), this) ==
            g_active_instances.end()) {
            g_active_instances.push_back(this);
        }
    }

    // Omit WINEVENT_SKIPOWNPROCESS so in-process top-level app windows (such as
    // FileExplorerWindow / LiteShell_FileExplorerWnd with WS_EX_APPWINDOW) receive full
    // show/hide/minimize/title/location/foreground events; own-process shell chrome
    // windows are fast-rejected at the top of WinEventProc.
    constexpr DWORD kHookFlags = WINEVENT_OUTOFCONTEXT;

    const auto add_hook = [&](DWORD event_min, DWORD event_max) {
        HWINEVENTHOOK hook = ::SetWinEventHook(
            event_min,
            event_max,
            nullptr,
            &ShellHooks::WinEventProc,
            0,
            0,
            kHookFlags);
        if (hook != nullptr) {
            win_event_hooks_.push_back(hook);
        }
    };

    // System foreground, move/size & minimize state events
    add_hook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    add_hook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND);
    add_hook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);

    // Object lifecycle, visibility, location, title & DWM cloak events
    add_hook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE);
    add_hook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE);
    add_hook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED);

    initialized_ = true;
    return shell_hook_registered_ || !win_event_hooks_.empty();
}

void ShellHooks::Shutdown(bool clear_observers) noexcept {
    {
        std::scoped_lock lock(g_active_instances_mutex);
        std::erase(g_active_instances, this);
    }

    for (HWINEVENTHOOK hook : win_event_hooks_) {
        if (hook != nullptr) {
            ::UnhookWinEvent(hook);
        }
    }
    win_event_hooks_.clear();

    if (host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
        if (location_timer_armed_) {
            ::KillTimer(host_hwnd_, kTimerIdCoalescedLocation);
        }
        if (title_timer_armed_) {
            ::KillTimer(host_hwnd_, kTimerIdCoalescedTitle);
        }
        if (relocate_settle_timer_armed_) {
            ::KillTimer(host_hwnd_, kTimerIdLaunchRelocateSettle);
        }
        if (shell_hook_registered_) {
            if (auto reg_shell_hook = GetRegisterShellHookFn()) {
                (void)reg_shell_hook(host_hwnd_, 0u);
            }
            ::DeregisterShellHookWindow(host_hwnd_);
        }
    }
    location_timer_armed_ = false;
    title_timer_armed_ = false;
    relocate_settle_timer_armed_ = false;
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        g_pending_relocate_settle = {};
    }
    active_move_size_hwnd_ = nullptr;
    pending_location_hwnds_.clear();
    pending_title_hwnds_.clear();
    shell_hook_registered_ = false;

    if (host_hwnd_ != nullptr) {
        RegisterAsTaskmanWindow(nullptr);
    }

    host_hwnd_ = nullptr;
    callback_ = nullptr;
    get_min_rect_callback_ = nullptr;
    if (clear_observers) {
        observers_.clear();
    }
    initialized_ = false;
}

bool ShellHooks::ProcessWindowMessage(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    if (!initialized_) {
        return false;
    }

    if (msg == WM_TIMER) {
        if (wparam == kTimerIdCoalescedLocation) {
            if (location_timer_armed_ && hwnd != nullptr) {
                ::KillTimer(hwnd, kTimerIdCoalescedLocation);
            }
            location_timer_armed_ = false;
            FlushCoalescedLocationEvents();
            return true;
        }
        if (wparam == kTimerIdCoalescedTitle) {
            if (title_timer_armed_ && hwnd != nullptr) {
                ::KillTimer(hwnd, kTimerIdCoalescedTitle);
            }
            title_timer_armed_ = false;
            FlushCoalescedTitleEvents();
            return true;
        }
        if (wparam == kTimerIdLaunchRelocateSettle) {
            PendingRelocationSettleState settle{};
            {
                std::scoped_lock lock(g_pending_launch_mutex);
                settle = g_pending_relocate_settle;
            }
            bool keep_armed = false;
            if (settle.hwnd != nullptr && settle.target_monitor != nullptr &&
                (settle.remaining_passes > 0 || settle.restore_maximized) &&
                settle.total_passes < 4u && ::IsWindow(settle.hwnd) &&
                ::IsWindowVisible(settle.hwnd) && !::IsIconic(settle.hwnd) &&
                !uiaccess::IsAsyncKeyDownWithFallback(VK_LBUTTON)) {
                PerformWindowMonitorRelocationStep(
                    settle.hwnd,
                    settle.target_monitor,
                    /*is_settle_pass=*/true,
                    settle.restore_maximized,
                    settle.enforce_center);
                if (settle.remaining_passes > 0) {
                    --settle.remaining_passes;
                }
                ++settle.total_passes;
                keep_armed =
                    (settle.remaining_passes > 0) ||
                    (settle.restore_maximized && settle.total_passes < 4u);
            }
            {
                std::scoped_lock lock(g_pending_launch_mutex);
                if (keep_armed) {
                    g_pending_relocate_settle = settle;
                } else {
                    g_pending_relocate_settle = {};
                }
            }
            if (!keep_armed) {
                if (relocate_settle_timer_armed_ && hwnd != nullptr) {
                    ::KillTimer(hwnd, kTimerIdLaunchRelocateSettle);
                }
                relocate_settle_timer_armed_ = false;
            }
            return true;
        }
        return false;
    }

    if (shell_hook_msg_id_ == 0 || msg != shell_hook_msg_id_) {
        return false;
    }

    const UINT raw_code = static_cast<UINT>(wparam & 0x7FFFu);
    if (raw_code != 0x0005 /* HSHELL_GETMINRECT */ &&
        raw_code != HSHELL_APPCOMMAND &&
        (::InSendMessageEx(nullptr) & ISMEX_SEND) != 0) {
        // Unblock cross-process synchronous SendMessageW callers (e.g. ExplorerFrame.dll!CITaskbarList::AddTab /
        // DeleteTab / ActivateTab) immediately and defer handling to the posted queue so we never
        // synchronously re-enter a caller's locked WndProc via KiUserCallbackDispatcher.
        (void)::ReplyMessage(0);
        if (hwnd != nullptr && ::PostMessageW(hwnd, msg, wparam, lparam) != FALSE) {
            return true;
        }
    }

    const bool high_bit = (wparam & 0x8000u) != 0;
    HWND target_hwnd = reinterpret_cast<HWND>(lparam);

    ShellWindowEvent ev{};
    ev.hwnd = target_hwnd;

    switch (raw_code) {
        case HSHELL_WINDOWCREATED:
            TryRelocatePendingUserLaunchWindow(
                target_hwnd,
                host_hwnd_,
                kTimerIdLaunchRelocateSettle,
                kLaunchRelocateSettleIntervalMs,
                relocate_settle_timer_armed_);
            TryPromotePendingUserLaunchWindow(target_hwnd);
            ev.type = ShellWindowEventType::WindowCreated;
            EmitEvent(ev);
            return true;

        case HSHELL_WINDOWDESTROYED:
            ev.type = ShellWindowEventType::WindowDestroyed;
            EmitEvent(ev);
            return true;

        case HSHELL_WINDOWACTIVATED:
            ev.type = ShellWindowEventType::WindowActivated;
            ev.is_rude_activation = high_bit;
            EmitEvent(ev);
            return true;

        case HSHELL_REDRAW:
            if (high_bit) {
                ev.type = ShellWindowEventType::WindowFlash;
                ev.is_flashing = true;
            } else {
                ev.type = ShellWindowEventType::WindowRedraw;
            }
            EmitEvent(ev);
            return true;

        case 0x0005: { // HSHELL_GETMINRECT
            if (lparam == 0) {
                return false;
            }
            auto* min_info = reinterpret_cast<ShellHookGetMinRectInfo*>(lparam);
            if (min_info->hwnd != nullptr &&
                min_info->hwnd == g_suppress_min_rect_hwnd.load(std::memory_order_acquire)) {
                return false;
            }
            RECT btn_rc{};
            bool resolved = false;
            if (get_min_rect_callback_ && min_info->hwnd != nullptr) {
                resolved = get_min_rect_callback_(min_info->hwnd, btn_rc);
            }
            if (!resolved && host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
                RECT tb_rc{};
                if (::GetWindowRect(host_hwnd_, &tb_rc)) {
                    const LONG cx = (tb_rc.left + tb_rc.right) / 2;
                    const LONG cy = (tb_rc.top + tb_rc.bottom) / 2;
                    btn_rc.left = cx - 20;
                    btn_rc.top = cy - 20;
                    btn_rc.right = cx + 20;
                    btn_rc.bottom = cy + 20;
                    resolved = true;
                }
            }
            if (resolved) {
                min_info->left = static_cast<SHORT>(std::clamp<LONG>(btn_rc.left, SHRT_MIN, SHRT_MAX));
                min_info->top = static_cast<SHORT>(std::clamp<LONG>(btn_rc.top, SHRT_MIN, SHRT_MAX));
                min_info->right = static_cast<SHORT>(std::clamp<LONG>(btn_rc.right, SHRT_MIN, SHRT_MAX));
                min_info->bottom = static_cast<SHORT>(std::clamp<LONG>(btn_rc.bottom, SHRT_MIN, SHRT_MAX));
                return true;
            }
            return false;
        }

        case HSHELL_APPCOMMAND: {
            const int app_cmd = GET_APPCOMMAND_LPARAM(lparam);
            if (app_cmd != APPCOMMAND_VOLUME_UP &&
                app_cmd != APPCOMMAND_VOLUME_DOWN &&
                app_cmd != APPCOMMAND_VOLUME_MUTE) {
                return false;
            }
            ev.type = ShellWindowEventType::AppCommand;
            ev.hwnd = nullptr;
            ev.app_command = app_cmd;
            EmitEvent(ev);
            return true;
        }

        case 16: // HSHELL_MONITORCHANGED
            ev.type = ShellWindowEventType::MonitorChanged;
            EmitEvent(ev);
            return true;

        default:
            return false;
    }
}

bool ShellHooks::DismissForeignExplorerShell(uint32_t timeout_ms) noexcept {
    constexpr UINT kWmExitExplorer = WM_USER + 436; // 0x05B4 official Explorer clean shell exit
    const DWORD self_pid = ::GetCurrentProcessId();
    DWORD self_session = 0;
    (void)::ProcessIdToSessionId(self_pid, &self_session);

    auto is_foreign_session_window = [&](HWND hwnd, DWORD* out_pid = nullptr) noexcept -> bool {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            return false;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == self_pid) {
            return false;
        }
        DWORD wnd_session = 0;
        if (::ProcessIdToSessionId(pid, &wnd_session) != FALSE && wnd_session != self_session) {
            return false;
        }
        if (out_pid != nullptr) {
            *out_pid = pid;
        }
        return true;
    };

    auto is_explorer_process = [&](DWORD pid) noexcept -> bool {
        if (pid == 0 || pid == self_pid) {
            return false;
        }
        HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hp == nullptr) {
            return false;
        }
        wchar_t img[MAX_PATH * 2]{};
        DWORD len = static_cast<DWORD>(std::size(img));
        bool match = false;
        if (::QueryFullProcessImageNameW(hp, 0, img, &len) != FALSE && len > 0) {
            const std::wstring base =
                std::filesystem::path(std::wstring_view(img, len)).filename().wstring();
            match = (::_wcsicmp(base.c_str(), L"explorer.exe") == 0);
        }
        ::CloseHandle(hp);
        return match;
    };

    auto collect_foreign_shell_state = [&](std::vector<HWND>& out_trays,
                                           std::vector<HWND>& out_progmans,
                                           std::vector<DWORD>& out_pids) noexcept {
        out_trays.clear();
        out_progmans.clear();
        out_pids.clear();

        auto add_unique_pid = [&](DWORD pid) {
            if (pid != 0 && pid != self_pid &&
                std::find(out_pids.begin(), out_pids.end(), pid) == out_pids.end()) {
                out_pids.push_back(pid);
            }
        };

        for (HWND h = ::FindWindowExW(nullptr, nullptr, kSystemTrayWindowClass, nullptr);
             h != nullptr;
             h = ::FindWindowExW(nullptr, h, kSystemTrayWindowClass, nullptr)) {
            DWORD pid = 0;
            if (is_foreign_session_window(h, &pid)) {
                out_trays.push_back(h);
                if (is_explorer_process(pid)) {
                    add_unique_pid(pid);
                }
            }
        }

        for (HWND h = ::FindWindowExW(nullptr, nullptr, L"Progman", nullptr);
             h != nullptr;
             h = ::FindWindowExW(nullptr, h, L"Progman", nullptr)) {
            DWORD pid = 0;
            if (is_foreign_session_window(h, &pid)) {
                out_progmans.push_back(h);
                if (is_explorer_process(pid)) {
                    add_unique_pid(pid);
                }
            }
        }

        const HWND shell_wnd = ::GetShellWindow();
        DWORD shell_pid = 0;
        if (is_foreign_session_window(shell_wnd, &shell_pid) && is_explorer_process(shell_pid)) {
            add_unique_pid(shell_pid);
        }
    };

    std::vector<HWND> foreign_trays;
    std::vector<HWND> foreign_progmans;
    std::vector<DWORD> explorer_pids;
    collect_foreign_shell_state(foreign_trays, foreign_progmans, explorer_pids);

    const HWND initial_shell = ::GetShellWindow();
    if (foreign_trays.empty() && foreign_progmans.empty() &&
        !is_foreign_session_window(initial_shell)) {
        return true;
    }

    // 1. Polite clean shell exit via WM_USER + 436 (0x05B4) to Explorer's Shell_TrayWnd
    for (HWND tray : foreign_trays) {
        (void)::PostMessageW(tray, kWmExitExplorer, 0, 0);
    }

    // If Explorer holds Progman without a Shell_TrayWnd (split-ownership recovery), nudge Progman too
    if (foreign_trays.empty()) {
        for (HWND pm : foreign_progmans) {
            (void)::PostMessageW(pm, WM_CLOSE, 0, 0);
        }
    }

    const uint64_t start_tick = ::GetTickCount64();
    const uint64_t polite_deadline = start_tick + timeout_ms;
    bool sent_close_fallback = false;

    while (::GetTickCount64() < polite_deadline) {
        collect_foreign_shell_state(foreign_trays, foreign_progmans, explorer_pids);
        if (foreign_trays.empty() && foreign_progmans.empty() &&
            !is_foreign_session_window(::GetShellWindow())) {
            return true;
        }

        if (!sent_close_fallback && (::GetTickCount64() - start_tick) >= (timeout_ms / 2)) {
            for (HWND tray : foreign_trays) {
                (void)::PostMessageW(tray, WM_CLOSE, 0, 0);
            }
            for (HWND pm : foreign_progmans) {
                (void)::PostMessageW(pm, WM_CLOSE, 0, 0);
            }
            sent_close_fallback = true;
        }
        ::Sleep(40);
    }

    // 2. Fallback: terminate remaining Explorer PIDs owning Progman / Shell_TrayWnd / GetShellWindow
    //    with exit code 0 so Winlogon treats termination as an intentional clean exit.
    collect_foreign_shell_state(foreign_trays, foreign_progmans, explorer_pids);
    for (DWORD pid : explorer_pids) {
        HANDLE hp = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (hp != nullptr) {
            if (::TerminateProcess(hp, 0) != FALSE) {
                ::WaitForSingleObject(hp, 800);
            }
            ::CloseHandle(hp);
        }
    }

    const uint64_t teardown_deadline = ::GetTickCount64() + 1000ULL;
    while (::GetTickCount64() < teardown_deadline) {
        collect_foreign_shell_state(foreign_trays, foreign_progmans, explorer_pids);
        if (foreign_trays.empty() && foreign_progmans.empty() &&
            !is_foreign_session_window(::GetShellWindow())) {
            return true;
        }
        ::Sleep(30);
    }

    return !is_foreign_session_window(::GetShellWindow());
}

bool ShellHooks::RegisterAsDesktopShellWindow(HWND desktop_hwnd) noexcept {
    auto fn = GetSetShellWindowFn();
    if (!fn) {
        return false;
    }

    if (desktop_hwnd == nullptr) {
        return fn(nullptr) != FALSE;
    }

    // win32kfull!xxxSetShellWindow unconditionally returns FALSE if GetShellWindow() is non-null.
    // If a foreign shell (e.g. Explorer's Progman) currently holds GetShellWindow(), dismiss it first.
    const HWND current_shell = ::GetShellWindow();
    if (current_shell == desktop_hwnd) {
        return true;
    }
    if (current_shell != nullptr) {
        DWORD owner_pid = 0;
        ::GetWindowThreadProcessId(current_shell, &owner_pid);
        if (owner_pid != 0 && owner_pid != ::GetCurrentProcessId()) {
            (void)DismissForeignExplorerShell(2000);
        } else if (owner_pid == ::GetCurrentProcessId()) {
            (void)fn(nullptr);
        }
    }

    for (int attempt = 0; attempt < 12; ++attempt) {
        if (fn(desktop_hwnd) != FALSE) {
            return true;
        }
        if (::GetShellWindow() == desktop_hwnd) {
            return true;
        }
        ::Sleep(35);
    }
    return false;
}

bool ShellHooks::RegisterAsTaskmanWindow(HWND taskbar_hwnd) noexcept {
    auto fn = GetSetTaskmanWindowFn();
    if (!fn) {
        return false;
    }
    return fn(taskbar_hwnd) != FALSE;
}

void ShellHooks::SignalShellDesktopSwitchEvent() noexcept {
    // Signals Winlogon's session-scoped "ShellDesktopSwitchEvent" (when HandlesShellDesktopSwitchEvent=1
    // is registered under HKLM\...\Winlogon\ShellPrograms) so LogonUI transitions directly onto
    // LiteShell's already-painted desktop & taskbar instead of exposing uDWM's #141414 placeholder.
    HANDLE switch_event = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, L"ShellDesktopSwitchEvent");
    if (switch_event != nullptr) {
        ::SetEvent(switch_event);
        ::CloseHandle(switch_event);
    }
}

bool ShellHooks::BroadcastTaskbarCreated() noexcept {
    const UINT msg = ::RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == 0) {
        return false;
    }
    return ::PostMessageW(HWND_BROADCAST, msg, 0, 0) != FALSE;
}

bool ShellHooks::NotifyTaskbarButtonCreated(HWND target_hwnd) noexcept {
    if (target_hwnd == nullptr || !::IsWindow(target_hwnd)) {
        return false;
    }
    static const UINT msg = ::RegisterWindowMessageW(L"TaskbarButtonCreated");
    if (msg == 0) {
        return false;
    }
    return ::PostMessageW(target_hwnd, msg, 0, 0) != FALSE;
}

bool ShellHooks::IsWindowCloaked(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    DWORD cloaked = 0;
    const HRESULT hr = ::DwmGetWindowAttribute(
        hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) && (cloaked != 0);
}

bool ShellHooks::IsTaskListDeleted(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    return ::GetPropW(hwnd, L"ITaskList_Deleted") != nullptr;
}

bool ShellHooks::IsShellOwnedClass(std::wstring_view class_name) noexcept {
    if (class_name == kDesktopWindowClass ||
        class_name == kSystemTrayWindowClass ||
        class_name == kSecondaryTaskbarWindowClass ||
        class_name == kTrayNotifyWindowClass ||
        class_name == L"Progman" ||
        class_name == L"WorkerW" ||
        class_name == L"Ghost" ||
        class_name == L"Windows.UI.Core.CoreWindow" ||
        class_name == L"XamlExplorerHostIslandWindow") {
        return true;
    }

    // Treat LiteShell's own non-app shell chrome / flyout / tooltip / drag-ghost windows as shell-owned,
    // while keeping FileExplorerWindow / FileManager top-level app windows eligible.
    constexpr std::wstring_view kLiteShellPrefix = L"LiteShell_";
    if (class_name.size() > kLiteShellPrefix.size() &&
        class_name.substr(0, kLiteShellPrefix.size()) == kLiteShellPrefix) {
        if (class_name.find(L"FileExplorer") == std::wstring_view::npos &&
            class_name.find(L"FileManager") == std::wstring_view::npos &&
            class_name.find(L"SettingsWnd") == std::wstring_view::npos &&
            class_name.find(L"Test") == std::wstring_view::npos) {
            return true;
        }
    }
    return false;
}

bool ShellHooks::IsEligibleTaskbarWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    if (!::IsWindowVisible(hwnd)) {
        const HWND ghost = TryGetGhostWindowForHungWindow(hwnd);
        if (ghost == nullptr || !::IsWindowVisible(ghost)) {
            return false;
        }
    }

    // Must be a top-level root window
    if (::GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return false;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    if ((style & WS_CHILD) != 0) {
        return false;
    }

    const bool has_app_window = (ex_style & WS_EX_APPWINDOW) != 0;
    const bool is_tool_window = (ex_style & WS_EX_TOOLWINDOW) != 0;
    const bool is_no_activate = (ex_style & WS_EX_NOACTIVATE) != 0;

    if (!has_app_window) {
        if (is_tool_window || is_no_activate) {
            return false;
        }
        if (::GetWindow(hwnd, GW_OWNER) != nullptr) {
            return false;
        }
    }

    if (IsTaskListDeleted(hwnd) || IsWindowCloaked(hwnd)) {
        return false;
    }

    wchar_t class_buf[256]{};
    const int class_len = ::GetClassNameW(
        hwnd, class_buf, static_cast<int>(std::size(class_buf)));
    if (class_len > 0) {
        std::wstring_view class_name(class_buf, static_cast<size_t>(class_len));
        if (IsShellOwnedClass(class_name)) {
            return false;
        }

        // Filter UWP ApplicationFrameWindow shells that have no active uncloaked CoreWindow.
        // Note: when a UWP app is minimized (IsIconic == TRUE) while uncloaked at the frame
        // level, DWM may hide/cloak the inner CoreWindow; retain it if it has a title/frame bar.
        if (class_name == L"ApplicationFrameWindow") {
            if (::IsIconic(hwnd)) {
                const bool has_frame_child =
                    ::FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr) != nullptr ||
                    ::FindWindowExW(hwnd, nullptr, L"ApplicationFrameTitleBarWindow", nullptr) != nullptr;
                if (!has_frame_child) {
                    wchar_t title_probe[4]{};
                    if (::InternalGetWindowText(
                            hwnd,
                            title_probe,
                            static_cast<int>(std::size(title_probe))) <= 0) {
                        return false;
                    }
                }
            } else {
                ChildWindowCheckContext ctx{};
                ::EnumChildWindows(
                    hwnd, &CheckUwpFrameChildProc, reinterpret_cast<LPARAM>(&ctx));
                if (!ctx.has_active_uwp_child) {
                    return false;
                }
            }
        }
    }

    // Ignore zero-sized invisible stub windows unless minimized
    if (!::IsIconic(hwnd)) {
        RECT rc{};
        if (::GetWindowRect(hwnd, &rc)) {
            if ((rc.right - rc.left) <= 0 || (rc.bottom - rc.top) <= 0) {
                return false;
            }
        }
    }

    return true;
}

std::vector<HWND> ShellHooks::EnumerateTaskbarWindows() {
    std::vector<HWND> result;
    result.reserve(32);

    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) noexcept -> BOOL {
            auto* out = reinterpret_cast<std::vector<HWND>*>(lparam);
            if (out && ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
                out->push_back(hwnd);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&result));

    return result;
}

namespace {

[[nodiscard]] bool IsValidModalPopupTarget(HWND owner_hwnd, HWND candidate) noexcept {
    if (candidate == nullptr || candidate == owner_hwnd || !::IsWindow(candidate)) {
        return false;
    }
    if (!::IsWindowVisible(candidate) ||
        ShellHooks::IsWindowCloaked(candidate) ||
        ShellHooks::IsTaskListDeleted(candidate)) {
        return false;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(candidate, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(candidate, GWL_EXSTYLE);
    if ((style & (WS_CHILD | WS_DISABLED)) != 0) {
        return false;
    }
    if ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
        return false;
    }

    wchar_t cls[128]{};
    const int cls_len = ::GetClassNameW(candidate, cls, static_cast<int>(std::size(cls)));
    if (cls_len > 0 &&
        ShellHooks::IsShellOwnedClass(std::wstring_view(cls, static_cast<size_t>(cls_len)))) {
        return false;
    }

    if (!::IsIconic(candidate)) {
        RECT rc{};
        if (!::GetWindowRect(candidate, &rc) ||
            (rc.right - rc.left) <= 0 ||
            (rc.bottom - rc.top) <= 0) {
            return false;
        }
    }

    return true;
}

} // namespace

void ShellHooks::ActivateWindowWithModalFallback(HWND hwnd) noexcept {
    ActivateWindowWithModalFallback(hwnd, false);
}

void ShellHooks::ActivateWindowWithModalFallback(
    HWND hwnd,
    bool skip_restore_animation) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }

    if (const HWND ghost = TryGetGhostWindowForHungWindow(hwnd);
        ghost != nullptr && ::IsWindowVisible(ghost)) {
        if (::IsIconic(ghost)) {
            ::ShowWindowAsync(ghost, SW_RESTORE);
        }
        DWORD ghost_pid = 0;
        ::GetWindowThreadProcessId(ghost, &ghost_pid);
        if (ghost_pid != 0) {
            ::AllowSetForegroundWindow(ghost_pid);
        }
        EnsureForegroundAndRaised(ghost);
        return;
    }

    // Check if the target window owns a valid modal popup dialog
    const HWND candidate = ::GetLastActivePopup(hwnd);
    const HWND target = IsValidModalPopupTarget(hwnd, candidate) ? candidate : hwnd;

    const bool hwnd_iconic = (::IsIconic(hwnd) != FALSE);
    const bool target_iconic = (target != hwnd && ::IsIconic(target) != FALSE);
    const bool suppress_transitions = skip_restore_animation && (hwnd_iconic || target_iconic);

    const DWORD current_tid = ::GetCurrentThreadId();
    DWORD hwnd_pid = 0;
    const DWORD hwnd_tid = ::GetWindowThreadProcessId(hwnd, &hwnd_pid);
    DWORD target_pid = hwnd_pid;
    const DWORD target_tid = (target == hwnd)
        ? hwnd_tid
        : ::GetWindowThreadProcessId(target, &target_pid);
    if (target_pid != 0) {
        ::AllowSetForegroundWindow(target_pid);
    }

    if (suppress_transitions) {
        g_suppress_min_rect_hwnd.store(hwnd, std::memory_order_release);
        BOOL disable_transitions = TRUE;
        const HRESULT dwm_hr = ::DwmSetWindowAttribute(
            hwnd,
            DWMWA_TRANSITIONS_FORCEDISABLED,
            &disable_transitions,
            sizeof(disable_transitions));
        HRESULT target_dwm_hr = S_OK;
        if (target != hwnd) {
            target_dwm_hr = ::DwmSetWindowAttribute(
                target,
                DWMWA_TRANSITIONS_FORCEDISABLED,
                &disable_transitions,
                sizeof(disable_transitions));
        }

        if (SUCCEEDED(dwm_hr)) {
            // When skipping restore animation (e.g. clicking a preview card after Live Peek),
            // restore responsive windows synchronously while DWMWA_TRANSITIONS_FORCEDISABLED
            // is active so DWM does not play the taskbar fly-out animation.
            auto restore_sync_if_responsive = [](HWND w) noexcept {
                DWORD_PTR probe_res = 0;
                const bool is_responsive =
                    !::IsHungAppWindow(w) &&
                    (::SendMessageTimeoutW(
                         w,
                         WM_NULL,
                         0,
                         0,
                         SMTO_ABORTIFHUNG | SMTO_NORMAL,
                         50,
                         &probe_res) != 0);
                if (is_responsive) {
                    (void)uiaccess::ShowWindowWithFallback(w, SW_RESTORE, false);
                }
            };

            if (hwnd_iconic) {
                restore_sync_if_responsive(hwnd);
            }
            if (target_iconic) {
                restore_sync_if_responsive(target);
            }
        }

        bool still_hwnd_iconic = (::IsIconic(hwnd) != FALSE);
        bool still_target_iconic = (target != hwnd && ::IsIconic(target) != FALSE);
        if (target_tid == current_tid && (still_hwnd_iconic || still_target_iconic)) {
            if (still_hwnd_iconic) {
                if (hwnd_tid == current_tid) {
                    ::ShowWindow(hwnd, SW_RESTORE);
                } else if (target != hwnd) {
                    ::PostMessageW(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
                }
            }
            if (still_target_iconic) {
                ::ShowWindow(target, SW_RESTORE);
            }
            still_hwnd_iconic = (::IsIconic(hwnd) != FALSE);
            still_target_iconic = (target != hwnd && ::IsIconic(target) != FALSE);
        }
        if (still_hwnd_iconic && target != hwnd) {
            (void)uiaccess::PostMessageWithFallback(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
        }
        if (still_target_iconic || still_hwnd_iconic) {
            if (!uiaccess::IsWindowElevatedOrUiAccess(target) ||
                !uiaccess::ActivateWindowViaHelper(target)) {
                ::SwitchToThisWindow(target, TRUE);
            }
        } else {
            EnsureForegroundAndRaised(target);
        }

        BOOL disable_transitions_off = FALSE;
        if (SUCCEEDED(dwm_hr)) {
            (void)::DwmSetWindowAttribute(
                hwnd,
                DWMWA_TRANSITIONS_FORCEDISABLED,
                &disable_transitions_off,
                sizeof(disable_transitions_off));
        }
        if (target != hwnd && SUCCEEDED(target_dwm_hr)) {
            (void)::DwmSetWindowAttribute(
                target,
                DWMWA_TRANSITIONS_FORCEDISABLED,
                &disable_transitions_off,
                sizeof(disable_transitions_off));
        }
        g_suppress_min_rect_hwnd.store(nullptr, std::memory_order_release);
        return;
    }

    if (hwnd_iconic || target_iconic) {
        // Own-thread app windows (e.g. FileExplorerWindow) share the UI thread with
        // LiteShell_DesktopHostWnd (GetShellWindow()). When GetShellWindow() is foreground,
        // SwitchToThisWindow(target, TRUE) activates the iconic window without restoring it
        // and triggers a system beep (whereas native Explorer runs Progman and CabinetWClass
        // on separate threads). Restore own-thread iconic windows directly before foregrounding.
        if (target_tid == current_tid) {
            if (hwnd_iconic) {
                if (hwnd_tid == current_tid) {
                    ::ShowWindow(hwnd, SW_RESTORE);
                } else if (target != hwnd) {
                    ::PostMessageW(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
                }
            }
            if (target_iconic) {
                ::ShowWindow(target, SW_RESTORE);
            }
            EnsureForegroundAndRaised(target);
            return;
        }

        // Use standard shell/Alt+Tab restoration (SwitchToThisWindow(..., TRUE) / SC_RESTORE)
        // rather than ShowWindowAsync(SW_RESTORE) + SetForegroundWindow, because windows such
        // as consent.exe's minimized UAC placeholder rely on WM_SYSCOMMAND(SC_RESTORE) and
        // SwitchToThisWindow to wake up and transition to the Secure Desktop.
        if (hwnd_iconic && target != hwnd) {
            (void)uiaccess::PostMessageWithFallback(hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
        }
        if (!uiaccess::IsWindowElevatedOrUiAccess(target) ||
            !uiaccess::ActivateWindowViaHelper(target)) {
            ::SwitchToThisWindow(target, TRUE);
        }
        return;
    }

    EnsureForegroundAndRaised(target);
}

bool ShellHooks::IsWindowOccludedByNormalSibling(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return false;
    }
    const LONG_PTR target_ex = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((target_ex & WS_EX_TOPMOST) != 0) {
        return false;
    }
    RECT target_rc{};
    if (!GetVisibleFrameRect(hwnd, target_rc)) {
        return false;
    }

    const HWND shell_wnd = ::GetShellWindow();
    const HWND target_root_owner = ::GetAncestor(hwnd, GA_ROOTOWNER);
    const auto get_band = GetGetWindowBandFn();

    HWND cur = ::GetWindow(hwnd, GW_HWNDPREV);
    for (int hops = 0; cur != nullptr && hops < 512; ++hops, cur = ::GetWindow(cur, GW_HWNDPREV)) {
        if (cur == shell_wnd || !::IsWindowVisible(cur) || ::IsIconic(cur)) {
            continue;
        }
        const LONG_PTR ex = ::GetWindowLongPtrW(cur, GWL_EXSTYLE);
        if ((ex & (WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) != 0) {
            continue;
        }
        if ((ex & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD lwa_flags = 0;
            if (::GetLayeredWindowAttributes(cur, nullptr, &alpha, &lwa_flags) != FALSE &&
                (lwa_flags & LWA_ALPHA) != 0 && alpha == 0) {
                continue;
            }
        }
        if (get_band != nullptr) {
            DWORD band = 0;
            if (get_band(cur, &band) != FALSE && band > 1u) {
                continue;
            }
        }
        if (IsWindowCloaked(cur)) {
            continue;
        }
        // Ignore windows owned by hwnd or sharing the same root owner popup group.
        bool owned_by_target = false;
        HWND owner = ::GetWindow(cur, GW_OWNER);
        for (int oh = 0; owner != nullptr && oh < 4; ++oh, owner = ::GetWindow(owner, GW_OWNER)) {
            if (owner == hwnd || (target_root_owner != nullptr && owner == target_root_owner)) {
                owned_by_target = true;
                break;
            }
        }
        if (owned_by_target) {
            continue;
        }
        RECT cur_rc{};
        if (!GetVisibleFrameRect(cur, cur_rc) ||
            (cur_rc.right - cur_rc.left) < 16 ||
            (cur_rc.bottom - cur_rc.top) < 16) {
            continue;
        }
        RECT overlap{};
        if (::IntersectRect(&overlap, &target_rc, &cur_rc) != FALSE &&
            (overlap.right - overlap.left) >= 4 &&
            (overlap.bottom - overlap.top) >= 4) {
            return true;
        }
    }
    return false;
}

uint64_t ShellHooks::NotifyUserLaunchStarted(
    uint32_t expected_pid,
    uint32_t timeout_ms) noexcept {
    const uint64_t token = g_next_launch_token.fetch_add(1, std::memory_order_relaxed);
    const uint64_t deadline = ::GetTickCount64() + static_cast<uint64_t>(timeout_ms);
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        g_pending_launch.token = token;
        g_pending_launch.deadline_ms = deadline;
        g_pending_launch.expected_pid = expected_pid;
        g_pending_launch.expected_exe_path.clear();
        g_pending_launch_deadline_atomic.store(deadline, std::memory_order_release);
    }
    return token;
}

void ShellHooks::ArmLaunchMonitorRelocation(
    uint64_t token,
    HMONITOR target_monitor,
    LaunchRelocateMatcher matcher,
    uint32_t timeout_ms) noexcept {
    if (token == 0 || target_monitor == nullptr || matcher == LaunchRelocateMatcher::None) {
        return;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(target_monitor, &mi) == FALSE) {
        return;
    }

    // Snapshot currently visible matching windows BEFORE the launch executes so we never
    // hijack an already-open window that the user positioned on another monitor.
    struct EnumCtx {
        LaunchRelocateMatcher matcher;
        DWORD self_pid;
        std::vector<HWND> existing;
    } enum_ctx{matcher, ::GetCurrentProcessId(), {}};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) noexcept -> BOOL {
            auto* ctx = reinterpret_cast<EnumCtx*>(lparam);
            if (ctx == nullptr || !::IsWindowVisible(hwnd)) {
                return TRUE;
            }
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == ctx->self_pid) {
                return TRUE;
            }
            wchar_t cls[128]{};
            const int len = ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
            const std::wstring_view class_name(cls, len > 0 ? static_cast<size_t>(len) : 0u);
            if (DoesWindowMatchRelocateMatcher(pid, class_name, ctx->matcher)) {
                ctx->existing.push_back(hwnd);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&enum_ctx));

    const uint64_t deadline = ::GetTickCount64() + static_cast<uint64_t>(timeout_ms);
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        g_pending_relocate.token = token;
        g_pending_relocate.deadline_ms = deadline;
        g_pending_relocate.target_monitor = target_monitor;
        g_pending_relocate.matcher = matcher;
        g_pending_relocate.excluded_hwnds = std::move(enum_ctx.existing);
        g_pending_relocate_deadline_atomic.store(deadline, std::memory_order_release);
    }
}

void ShellHooks::UpdateUserLaunchPid(
    uint64_t token,
    uint32_t child_pid,
    std::wstring_view resolved_exe_path,
    std::wstring_view aumid) noexcept {
    if (token == 0 || (child_pid == 0 && resolved_exe_path.empty() && aumid.empty())) {
        return;
    }
    std::wstring exe_copy(resolved_exe_path);
    if (exe_copy.empty() && child_pid != 0) {
        exe_copy = QueryProcessImagePathQuick(child_pid);
    }
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        if (g_pending_launch.token == token) {
            if (child_pid != 0) {
                g_pending_launch.expected_pid = child_pid;
            }
            if (!exe_copy.empty()) {
                g_pending_launch.expected_exe_path = exe_copy;
            }
        }
    }
    // Skip callback if a newer user launch has already superseded this token.
    if (token + 1 < g_next_launch_token.load(std::memory_order_acquire)) {
        return;
    }
    UserLaunchCompletedCallback cb_copy;
    {
        std::scoped_lock lock(g_user_launch_cb_mutex);
        cb_copy = g_user_launch_completed_cb;
    }
    if (cb_copy) {
        try {
            cb_copy(token, child_pid, std::move(exe_copy), std::wstring(aumid));
        } catch (...) {
        }
    }
}

void ShellHooks::CancelUserLaunch(uint64_t token) noexcept {
    if (token == 0) {
        return;
    }
    ClearPendingUserLaunchIfTokenMatches(token);
    ClearPendingLaunchRelocationIfTokenMatches(token);
}

bool ShellHooks::MatchesPendingOrRecentUserLaunch(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    const uint64_t now_ms = ::GetTickCount64();
    const uint64_t pending_dl = g_pending_launch_deadline_atomic.load(std::memory_order_acquire);
    const uint64_t recent_dl = g_recent_promoted_deadline_atomic.load(std::memory_order_acquire);
    const bool pending_active = (pending_dl != 0 && now_ms <= pending_dl);
    const bool recent_active = (recent_dl != 0 && now_ms <= recent_dl);
    if (!pending_active && !recent_active) {
        return false;
    }

    PendingUserLaunchState snap{};
    HWND recent_hwnd = nullptr;
    uint64_t recent_deadline = 0;
    {
        std::scoped_lock lock(g_pending_launch_mutex);
        snap = g_pending_launch;
        recent_hwnd = g_recent_promoted_hwnd;
        recent_deadline = g_recent_promoted_deadline_ms;
    }

    if (recent_hwnd != nullptr && now_ms <= recent_deadline) {
        if (hwnd == recent_hwnd) {
            return true;
        }
        const HWND hwnd_root = ::GetAncestor(hwnd, GA_ROOTOWNER);
        const HWND recent_root = ::GetAncestor(recent_hwnd, GA_ROOTOWNER);
        if ((hwnd_root != nullptr && (hwnd_root == recent_hwnd || hwnd_root == recent_root)) ||
            (recent_root != nullptr && recent_root == hwnd)) {
            return true;
        }
    }

    if (snap.token != 0 && now_ms <= snap.deadline_ms &&
        (snap.expected_pid != 0 || !snap.expected_exe_path.empty())) {
        DWORD wnd_pid = 0;
        ::GetWindowThreadProcessId(hwnd, &wnd_pid);
        if (wnd_pid != 0) {
            return DoesWindowMatchExpectedLaunchPid(
                hwnd,
                wnd_pid,
                snap.expected_pid,
                snap.expected_exe_path,
                /*allow_empty_pid_wildcard=*/false);
        }
    }
    return false;
}

void ShellHooks::SetUserLaunchCompletedCallback(UserLaunchCompletedCallback cb) {
    std::scoped_lock lock(g_user_launch_cb_mutex);
    g_user_launch_completed_cb = std::move(cb);
}

void ShellHooks::ActivateOrToggleWindow(HWND hwnd) noexcept {
    ActivateOrToggleWindow(hwnd, false);
}

void ShellHooks::ActivateOrToggleWindow(
    HWND hwnd,
    bool skip_restore_animation) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }

    const HWND foreground = ::GetForegroundWindow();
    if (const HWND ghost = TryGetGhostWindowForHungWindow(hwnd);
        ghost != nullptr && ::IsWindowVisible(ghost)) {
        if (!::IsIconic(ghost) && foreground == ghost) {
            (void)uiaccess::PostMessageWithFallback(ghost, WM_SYSCOMMAND, SC_MINIMIZE, 0);
            return;
        }
        ActivateWindowWithModalFallback(hwnd, skip_restore_animation);
        return;
    }

    const HWND candidate_popup = ::GetLastActivePopup(hwnd);
    const HWND active_popup =
        IsValidModalPopupTarget(hwnd, candidate_popup) ? candidate_popup : nullptr;
    const bool is_already_foreground =
        (foreground == hwnd) || (active_popup != nullptr && foreground == active_popup);

    const HWND active_target =
        (active_popup != nullptr && foreground == active_popup) ? active_popup : hwnd;
    if (!::IsIconic(hwnd) && is_already_foreground &&
        !IsWindowOccludedByNormalSibling(active_target)) {
        // Minimize when clicking an already active, unoccluded foreground window
        (void)uiaccess::PostMessageWithFallback(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
        return;
    }

    ActivateWindowWithModalFallback(hwnd, skip_restore_animation);
}

void CALLBACK ShellHooks::WinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG id_object,
    LONG id_child,
    DWORD /*id_event_thread*/,
    DWORD /*time_ms*/) noexcept {
    // Immediate fast bailout: reject cursor/caret/child/accessibility objects before any lock or call
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == nullptr) {
        return;
    }
    if (event != EVENT_OBJECT_DESTROY) {
        if ((::GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) != 0 ||
            ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return;
        }
        // Fast-reject high-frequency location/title updates from third-party
        // non-interactive floating overlays (e.g. desktop lyrics, OSDs, tooltips)
        // before taking g_active_instances_mutex, clamping, or arming coalesced timers.
        if (event == EVENT_OBJECT_LOCATIONCHANGE || event == EVENT_OBJECT_NAMECHANGE) {
            const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if (IsIgnoredFloatingOverlayWindow(hwnd, ex_style)) {
                return;
            }
        }
        // Reject spurious EVENT_SYSTEM_FOREGROUND emitted by non-activating or
        // invisible transition overlays (e.g. Firefox MozillaTransitionWindowClass
        // during fullscreen transitions) that never actually hold foreground focus.
        if (event == EVENT_SYSTEM_FOREGROUND) {
            const HWND actual_fg = ::GetForegroundWindow();
            if (actual_fg != nullptr && hwnd != actual_fg) {
                const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                if (IsIgnoredFloatingOverlayWindow(hwnd, ex_style) ||
                    (ex_style & WS_EX_NOACTIVATE) != 0 ||
                    !::IsWindowVisible(hwnd)) {
                    return;
                }
            }
        }
        // Fast-reject own-process shell chrome / flyout / tool windows while allowing
        // real in-process app windows (e.g., FileExplorerWindow with WS_EX_APPWINDOW)
        // and EVENT_SYSTEM_FOREGROUND deactivation notifications through cleanly.
        DWORD wnd_pid = 0;
        ::GetWindowThreadProcessId(hwnd, &wnd_pid);
        if (wnd_pid == ::GetCurrentProcessId() && event != EVENT_SYSTEM_FOREGROUND) {
            const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((ex_style & WS_EX_APPWINDOW) == 0 &&
                ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0)) {
                return;
            }
            wchar_t cls[128]{};
            const int cls_len = ::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
            if (cls_len > 0 &&
                IsShellOwnedClass(std::wstring_view(cls, static_cast<size_t>(cls_len)))) {
                return;
            }
        }
    } else if (::IsWindow(hwnd)) {
        if ((::GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) != 0 ||
            ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return;
        }
    }

    std::vector<ShellHooks*> snapshot;
    {
        std::scoped_lock lock(g_active_instances_mutex);
        snapshot = g_active_instances;
    }

    for (ShellHooks* instance : snapshot) {
        if (instance) {
            instance->DispatchWinEvent(event, hwnd);
        }
    }
}

void ShellHooks::DispatchWinEvent(DWORD event, HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    if (event != EVENT_OBJECT_DESTROY) {
        if ((::GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) != 0 ||
            ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return;
        }
    }

    ShellWindowEvent ev{};
    ev.hwnd = hwnd;

    switch (event) {
        case EVENT_SYSTEM_FOREGROUND: {
            if (g_pending_launch_deadline_atomic.load(std::memory_order_acquire) != 0 &&
                ::GetForegroundWindow() == hwnd &&
                hwnd != ::GetShellWindow()) {
                DWORD fg_pid = 0;
                ::GetWindowThreadProcessId(hwnd, &fg_pid);
                if (fg_pid != 0 && fg_pid != ::GetCurrentProcessId()) {
                    ClearPendingUserLaunchIfTokenMatches(0, /*force_clear=*/true);
                }
            }
            ev.type = ShellWindowEventType::WindowActivated;
            EmitEvent(ev);
            break;
        }

        case EVENT_SYSTEM_MOVESIZESTART:
            active_move_size_hwnd_ = hwnd;
            ev.type = ShellWindowEventType::WindowMoveSizeStart;
            EmitEvent(ev);
            break;

        case EVENT_SYSTEM_MOVESIZEEND:
            if (active_move_size_hwnd_ == hwnd) {
                active_move_size_hwnd_ = nullptr;
            }
            if (std::find(pending_location_hwnds_.begin(), pending_location_hwnds_.end(), hwnd) ==
                pending_location_hwnds_.end()) {
                pending_location_hwnds_.push_back(hwnd);
            }
            ev.type = ShellWindowEventType::WindowMoveSizeEnd;
            EmitEvent(ev);
            if (location_timer_armed_ && host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
                ::KillTimer(host_hwnd_, kTimerIdCoalescedLocation);
                location_timer_armed_ = false;
            }
            FlushCoalescedLocationEvents();
            break;

        case EVENT_SYSTEM_MINIMIZESTART:
            ev.type = ShellWindowEventType::WindowMinimizeStart;
            EmitEvent(ev);
            break;

        case EVENT_SYSTEM_MINIMIZEEND:
            ev.type = ShellWindowEventType::WindowMinimizeEnd;
            EmitEvent(ev);
            break;

        case EVENT_OBJECT_SHOW:
            ClampMisplacedOpenWithDialog(hwnd);
            TryRelocatePendingUserLaunchWindow(
                hwnd,
                host_hwnd_,
                kTimerIdLaunchRelocateSettle,
                kLaunchRelocateSettleIntervalMs,
                relocate_settle_timer_armed_);
            TryPromotePendingUserLaunchWindow(hwnd);
            ev.type = ShellWindowEventType::WindowShown;
            EmitEvent(ev);
            break;

        case EVENT_OBJECT_HIDE:
            ev.type = ShellWindowEventType::WindowHidden;
            EmitEvent(ev);
            break;

        case EVENT_OBJECT_DESTROY:
            if (active_move_size_hwnd_ == hwnd) {
                active_move_size_hwnd_ = nullptr;
            }
            std::erase(pending_location_hwnds_, hwnd);
            std::erase(pending_title_hwnds_, hwnd);
            ev.type = ShellWindowEventType::WindowDestroyed;
            EmitEvent(ev);
            break;

        case EVENT_OBJECT_CLOAKED:
            ClampMisplacedOpenWithDialog(hwnd);
            ev.type = ShellWindowEventType::WindowCloaked;
            EmitEvent(ev);
            break;

        case EVENT_OBJECT_UNCLOAKED:
            ClampMisplacedOpenWithDialog(hwnd);
            TryRelocatePendingUserLaunchWindow(
                hwnd,
                host_hwnd_,
                kTimerIdLaunchRelocateSettle,
                kLaunchRelocateSettleIntervalMs,
                relocate_settle_timer_armed_);
            TryPromotePendingUserLaunchWindow(hwnd);
            ev.type = ShellWindowEventType::WindowUncloaked;
            EmitEvent(ev);
            break;

        case EVENT_OBJECT_NAMECHANGE:
            if (std::find(pending_title_hwnds_.begin(), pending_title_hwnds_.end(), hwnd) ==
                pending_title_hwnds_.end()) {
                pending_title_hwnds_.push_back(hwnd);
            }
            if (!title_timer_armed_ && host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
                if (::SetTimer(host_hwnd_, kTimerIdCoalescedTitle, kCoalesceIntervalMs, nullptr) != 0) {
                    title_timer_armed_ = true;
                } else {
                    FlushCoalescedTitleEvents();
                }
            }
            break;

        case EVENT_OBJECT_LOCATIONCHANGE:
            if (std::find(pending_location_hwnds_.begin(), pending_location_hwnds_.end(), hwnd) ==
                pending_location_hwnds_.end()) {
                pending_location_hwnds_.push_back(hwnd);
            }
            // While user is actively dragging/resizing this window, defer until MOVESIZEEND!
            if (active_move_size_hwnd_ == hwnd) {
                break;
            }
            ClampMisplacedOpenWithDialog(hwnd);
            if (!location_timer_armed_ && host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
                if (::SetTimer(host_hwnd_, kTimerIdCoalescedLocation, kCoalesceIntervalMs, nullptr) != 0) {
                    location_timer_armed_ = true;
                } else {
                    FlushCoalescedLocationEvents();
                }
            }
            break;

        default:
            break;
    }
}

void ShellHooks::FlushCoalescedLocationEvents() noexcept {
    if (pending_location_hwnds_.empty()) {
        return;
    }
    std::vector<HWND> batch;
    batch.swap(pending_location_hwnds_);
    for (HWND hwnd : batch) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ShellWindowEvent ev{};
            ev.type = ShellWindowEventType::WindowLocationChanged;
            ev.hwnd = hwnd;
            EmitEvent(ev);
        }
    }
}

void ShellHooks::FlushCoalescedTitleEvents() noexcept {
    if (pending_title_hwnds_.empty()) {
        return;
    }
    std::vector<HWND> batch;
    batch.swap(pending_title_hwnds_);
    for (HWND hwnd : batch) {
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ShellWindowEvent ev{};
            ev.type = ShellWindowEventType::WindowTitleChanged;
            ev.hwnd = hwnd;
            EmitEvent(ev);
        }
    }
}

ShellHooks::ObserverId ShellHooks::AddEventObserver(EventCallback callback) {
    if (!callback) {
        return 0;
    }
    const ObserverId id = next_observer_id_++;
    observers_.push_back(EventObserverEntry{id, std::move(callback)});
    return id;
}

void ShellHooks::RemoveEventObserver(ObserverId id) noexcept {
    if (id == 0) {
        return;
    }
    std::erase_if(observers_, [id](const EventObserverEntry& entry) noexcept {
        return entry.id == id;
    });
}

void ShellHooks::EmitEvent(const ShellWindowEvent& ev) noexcept {
    static LogRateLimiter slow_hook_limiter(3, 15000);
    constexpr double kSlowShellHookThresholdMs = 100.0;
    const bool measure = Logger::Instance().IsEnabled(LogLevel::Warn);
    const int64_t start_qpc = measure ? Logger::NowQpcTicks() : 0;
    const size_t observer_count = observers_.size();

    if (callback_) {
        try {
            callback_(ev);
        } catch (...) {
        }
    }
    if (!observers_.empty()) {
        // Snapshot so observers may safely unsubscribe during dispatch.
        const auto snapshot = observers_;
        for (const auto& entry : snapshot) {
            if (!entry.callback) {
                continue;
            }
            try {
                entry.callback(ev);
            } catch (...) {
            }
        }
    }

    if (measure && !Logger::IsSlowOpSuppressed()) {
        const double elapsed_ms = Logger::QpcElapsedMs(start_qpc, Logger::NowQpcTicks());
        if (elapsed_ms >= kSlowShellHookThresholdMs) {
            uint32_t suppressed = 0;
            if (slow_hook_limiter.Allow(suppressed)) {
                LS_LOG_WARN(
                    "Perf",
                    "Slow ShellHooks dispatch: type={} hwnd=0x{:X} observers={} elapsed={:.1f}ms (suppressed={})",
                    static_cast<unsigned int>(ev.type),
                    reinterpret_cast<uintptr_t>(ev.hwnd),
                    observer_count,
                    elapsed_ms,
                    suppressed);
            }
        }
    }
}

} // namespace liteshell::os
