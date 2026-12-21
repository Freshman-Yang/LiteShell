#pragma once

#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/window/ShellHooks.h"
#include "os/window/Win32Window.h"
#include "ui/Widget.h"

namespace liteshell::modules::taskbar {

enum class TrayInvocationOrigin : uint8_t {
    None = 0,
    InlineTaskbar,
    OverflowFlyout,
};

enum class TraySessionPhase : uint8_t {
    Idle = 0,
    Yielding,
    PostMenuLaunchWatch,
};

// ============================================================================
// TrayPopupSessionTracker: Unified Third-Party Tray Menu/Popup Lifecycle State
// - Shared across TaskbarWindow (inline pinned tray) and TrayOverflowFlyout
// - Classifies native #32768 menus, custom topmost/non-topmost tray popups,
//   normal app windows/dialogs, and silent toggles
// - Separates ZBID_UIACCESS -> ZBID_DESKTOP yielding from bounded post-menu
//   app-launch detection so Z-order restores immediately on menu close
// ============================================================================

class TrayPopupSessionTracker {
public:
    static constexpr uint64_t kInitialDemoteGraceMs = 800;
    static constexpr uint64_t kIdleActivityTimeoutMs = 5000;
    static constexpr uint64_t kRightClickPreMenuWindowMs = 600;
    static constexpr uint64_t kForegroundLatchWindowMs = 1500;
    static constexpr uint64_t kPostMenuLaunchWatchMs = 2500;
    static constexpr uint64_t kSupersededGraceMs = 1200;

    // Captures pre-invocation foreground & visible windows BEFORE dispatching mouse messages.
    void BeginInvocation(
        const os::TrayIconEntry& entry,
        ui::MouseButton button,
        bool is_double_click,
        TrayInvocationOrigin origin);

    void SetInProcessMenuOwner(HWND owner_hwnd) noexcept {
        in_process_menu_owner_hwnd_ = owner_hwnd;
    }

    // Marks the active tray menu as superseded by a new click inside LiteShell's tray UI.
    void MarkSupersededByNewTrayClick(uint64_t now_ms = ::GetTickCount64()) noexcept;

    // Ends Z-order yield while keeping the pre-invoke snapshot briefly for overflow flyout
    // app-launch detection after a non-cancelled menu closes.
    void TransitionToPostMenuLaunchWatch(uint64_t now_ms = ::GetTickCount64()) noexcept;

    void Reset() noexcept;

    [[nodiscard]] bool IsActive() const noexcept { return phase_ != TraySessionPhase::Idle; }
    [[nodiscard]] bool IsYielding() const noexcept { return phase_ == TraySessionPhase::Yielding; }
    [[nodiscard]] bool IsPostMenuLaunchWatch() const noexcept {
        return phase_ == TraySessionPhase::PostMenuLaunchWatch;
    }
    [[nodiscard]] bool IsPostMenuLaunchWatchExpired(
        uint64_t now_ms = ::GetTickCount64()) const noexcept {
        return phase_ == TraySessionPhase::PostMenuLaunchWatch &&
               post_menu_watch_start_ms_ != 0 &&
               now_ms >= post_menu_watch_start_ms_ &&
               (now_ms - post_menu_watch_start_ms_) > kPostMenuLaunchWatchMs;
    }
    [[nodiscard]] TrayInvocationOrigin GetOrigin() const noexcept { return origin_; }
    [[nodiscard]] HWND GetInvokedTrayHwnd() const noexcept { return invoked_tray_hwnd_; }
    [[nodiscard]] DWORD GetInvokedPid() const noexcept { return invoked_pid_; }
    [[nodiscard]] uint64_t GetInvokedTickMs() const noexcept { return invoked_tick_ms_; }
    [[nodiscard]] uint64_t GetLastActivityMs() const noexcept { return last_activity_ms_; }
    [[nodiscard]] bool HasSeenPopupOrMenu() const noexcept { return saw_popup_or_menu_; }
    [[nodiscard]] bool IsMenuCancelled() const noexcept { return menu_cancelled_; }

    [[nodiscard]] bool IsWithinInitialGrace(
        uint64_t now_ms = ::GetTickCount64()) const noexcept {
        return IsYielding() && invoked_tick_ms_ != 0 &&
               now_ms >= invoked_tick_ms_ &&
               (now_ms - invoked_tick_ms_) < kInitialDemoteGraceMs;
    }

    void MarkPopupOrMenuSeen(uint64_t now_ms = ::GetTickCount64()) noexcept;

    void TouchActivity(uint64_t now_ms = ::GetTickCount64()) noexcept {
        last_activity_ms_ = now_ms;
    }

    void MarkMenuCancelled() noexcept { menu_cancelled_ = true; }

    [[nodiscard]] bool IsSupersededAppPid(
        DWORD pid,
        uint64_t now_ms = ::GetTickCount64()) const noexcept;
    [[nodiscard]] bool WasVisibleUnminimizedBeforeInvoke(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsRelatedToInvokedTrayApp(DWORD pid) const;
    [[nodiscard]] bool IsActiveInvocationPopupWindow(
        HWND hwnd,
        RECT* out_rc = nullptr) const;
    [[nodiscard]] bool IsNativeMenuOrMenuModeActive() const noexcept;
    [[nodiscard]] bool IsTrayMenuOrPopupActive() const noexcept;
    [[nodiscard]] HWND GetActiveForegroundPopupHwnd() const noexcept;
    [[nodiscard]] bool IsPointInsideActiveTrayMenu(PointI screen_pt) const noexcept;

    [[nodiscard]] bool ShouldTreatAsOpenedAppWindow(
        HWND hwnd,
        bool from_activation,
        HWND ignore_hwnd = nullptr) const;

    [[nodiscard]] bool HasForegroundShiftedToUnrelatedWindow() const noexcept;

    // Drops target_hwnd out of ZBID_UIACCESS (HWND_NOTOPMOST) and, if a non-topmost active
    // tray popup overlaps target_hwnd from below, inserts target_hwnd directly behind it.
    void DemoteWindowBehindActivePopups(HWND target_hwnd) const noexcept;

    [[nodiscard]] static bool IsNativePopupMenuVisible() noexcept;
    [[nodiscard]] static bool IsCandidateTrayPopupWindow(
        HWND hwnd,
        HWND tray_hwnd,
        RECT* out_rc = nullptr) noexcept;
    [[nodiscard]] static bool IsOpenedAppOrDialogWindow(
        HWND hwnd,
        HWND ignore_hwnd = nullptr) noexcept;

private:
    TraySessionPhase phase_ = TraySessionPhase::Idle;
    TrayInvocationOrigin origin_ = TrayInvocationOrigin::None;
    bool invoked_is_right_click_ = false;
    bool invoked_is_double_click_ = false;
    bool saw_popup_or_menu_ = false;
    bool menu_cancelled_ = false;
    mutable bool saw_popup_take_foreground_ = false;

    HWND invoked_tray_hwnd_ = nullptr;
    uint32_t invoked_tray_uid_ = 0;
    DWORD invoked_pid_ = 0;
    DWORD invoked_parent_pid_ = 0;
    std::wstring invoked_exe_dir_;
    uint64_t invoked_tick_ms_ = 0;
    uint64_t last_activity_ms_ = 0;
    uint64_t post_menu_watch_start_ms_ = 0;
    HWND pre_invoke_fg_hwnd_ = nullptr;
    HWND fg_seen_while_menu_open_ = nullptr;
    mutable HWND latched_popup_hwnd_ = nullptr;
    mutable HWND in_process_menu_owner_hwnd_ = nullptr;

    // Survives Reset() briefly so Menu 1 -> Icon 2 switching ignores fallout activations
    // from Menu 1's process even if Menu 1 closed between OnMouseDown and OnMouseUp.
    DWORD superseded_pid_ = 0;
    uint64_t superseded_tick_ms_ = 0;
    HWND preserved_pre_invoke_fg_hwnd_ = nullptr;
    uint64_t preserved_pre_invoke_fg_tick_ms_ = 0;

    std::vector<HWND> pre_invoke_visible_hwnds_;
    mutable std::unordered_map<DWORD, bool> related_pid_cache_;
};

} // namespace liteshell::modules::taskbar
