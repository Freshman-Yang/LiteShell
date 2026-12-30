#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.2.2 ShellHook + WinEventHook Dual Window Monitoring Engine
// ============================================================================

enum class ShellWindowEventType : uint8_t {
    WindowCreated = 0,
    WindowDestroyed,
    WindowActivated,
    WindowRedraw,
    WindowTitleChanged,
    WindowFlash,
    WindowShown,
    WindowHidden,
    WindowCloaked,
    WindowUncloaked,
    WindowLocationChanged,
    WindowMoveSizeStart,
    WindowMoveSizeEnd,
    WindowMinimizeStart,
    WindowMinimizeEnd,
    AppCommand,
    MonitorChanged,
};

struct ShellWindowEvent {
    ShellWindowEventType type = ShellWindowEventType::WindowCreated;
    HWND hwnd = nullptr;
    bool is_rude_activation = false;
    bool is_flashing = false;
    int32_t app_command = 0;
};

class ShellHooks {
public:
    using EventCallback = std::function<void(const ShellWindowEvent&)>;
    using GetMinRectCallback = std::function<bool(HWND target_hwnd, RECT& out_screen_rect)>;
    using ObserverId = uint64_t;

    ShellHooks() = default;
    ~ShellHooks() noexcept;

    ShellHooks(const ShellHooks&) = delete;
    ShellHooks& operator=(const ShellHooks&) = delete;
    ShellHooks(ShellHooks&&) = delete;
    ShellHooks& operator=(ShellHooks&&) = delete;

    // Initializes SetTaskmanWindow, RegisterShellHookWindow,
    // and asynchronous WinEventHook dual-engine listeners.
    [[nodiscard]] bool Initialize(
        HWND host_hwnd, EventCallback callback);
    void Shutdown(bool clear_observers = true) noexcept;

    void SetGetMinRectCallback(GetMinRectCallback cb) {
        get_min_rect_callback_ = std::move(cb);
    }

    // Registers an additional read-only observer on the main UI thread without creating
    // extra WinEventHooks. Safe to call before or after Initialize().
    [[nodiscard]] ObserverId AddEventObserver(EventCallback callback);
    void RemoveEventObserver(ObserverId id) noexcept;

    // Processes incoming window messages on host_hwnd to intercept WM_SHELLHOOK.
    // Returns true if the message was a ShellHook message and was handled.
    bool ProcessWindowMessage(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;

    [[nodiscard]] UINT GetShellHookMessageId() const noexcept {
        return shell_hook_msg_id_;
    }
    [[nodiscard]] UINT GetTaskbarButtonCreatedMessageId() const noexcept {
        return taskbar_button_created_msg_id_;
    }
    [[nodiscard]] bool IsRunning() const noexcept { return initialized_; }

    // ------------------------------------------------------------------------
    // Undocumented Shell Sovereign Registration Helpers (Production Mode)
    // ------------------------------------------------------------------------
    static bool DismissForeignExplorerShell(uint32_t timeout_ms = 2500) noexcept;
    static bool RegisterAsDesktopShellWindow(HWND desktop_hwnd) noexcept;
    static bool RegisterAsTaskmanWindow(HWND taskbar_hwnd) noexcept;
    static void SignalShellDesktopSwitchEvent() noexcept;

    // ------------------------------------------------------------------------
    // System Broadcasts (TaskbarCreated & TaskbarButtonCreated)
    // ------------------------------------------------------------------------
    static bool BroadcastTaskbarCreated() noexcept;
    static bool NotifyTaskbarButtonCreated(HWND target_hwnd) noexcept;

    // ------------------------------------------------------------------------
    // Ghost / Cloaked Window Filtering & Taskbar Enumeration (3.2.2)
    // ------------------------------------------------------------------------
    [[nodiscard]] static bool IsWindowCloaked(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsTaskListDeleted(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsShellOwnedClass(std::wstring_view class_name) noexcept;
    [[nodiscard]] static bool IsEligibleTaskbarWindow(HWND hwnd) noexcept;
    [[nodiscard]] static std::vector<HWND> EnumerateTaskbarWindows();

    // ------------------------------------------------------------------------
    // Left-Click Toggle State Machine Helper (3.2.2: Restore/Activate vs Minimize)
    // Restores & activates minimized/background window (handing focus to modal
    // child via GetLastActivePopup if present), or minimizes if already foreground.
    // When skip_restore_animation is true (e.g. clicking a preview card during
    // Live Peek), DWM transitions and taskbar fly-out restore animation are skipped.
    // ------------------------------------------------------------------------
    static void ActivateOrToggleWindow(HWND hwnd) noexcept;
    static void ActivateOrToggleWindow(
        HWND hwnd,
        bool skip_restore_animation) noexcept;
    static void ActivateWindowWithModalFallback(HWND hwnd) noexcept;
    static void ActivateWindowWithModalFallback(
        HWND hwnd,
        bool skip_restore_animation) noexcept;

    // Checks whether a non-topmost visible window is physically occluded in Z-order
    // by another visible, non-cloaked, non-topmost sibling window (excluding owned popups).
    [[nodiscard]] static bool IsWindowOccludedByNormalSibling(HWND hwnd) noexcept;

    // Arms a short-lived, single-shot foreground handoff for a user-initiated app/document
    // launch (e.g. Desktop / File Manager / Start Menu / Launcher via Medium Launch Bridge).
    // If Win32k denies foreground to the launched window while LiteShell still owns foreground
    // (such as DesktopHostWnd at HWND_BOTTOM under ForegroundLockTimeout=INT_MAX), ShellHooks
    // hands foreground cleanly to the newly shown window without AttachThreadInput or focus theft.
    using UserLaunchCompletedCallback = std::function<void(
        uint64_t token,
        uint32_t child_pid,
        std::wstring resolved_exe_path,
        std::wstring aumid)>;

    enum class LaunchRelocateMatcher : uint8_t {
        None = 0,
        MmcConsole,
        ControlPanelCpl,
        TaskManager,
        Terminal,
    };

    static uint64_t NotifyUserLaunchStarted(
        uint32_t expected_pid = 0,
        uint32_t timeout_ms = 2500) noexcept;
    static void ArmLaunchMonitorRelocation(
        uint64_t token,
        HMONITOR target_monitor,
        LaunchRelocateMatcher matcher,
        uint32_t timeout_ms = 10000) noexcept;
    static void UpdateUserLaunchPid(
        uint64_t token,
        uint32_t child_pid,
        std::wstring_view resolved_exe_path = {},
        std::wstring_view aumid = {}) noexcept;
    static void CancelUserLaunch(uint64_t token) noexcept;
    [[nodiscard]] static bool MatchesPendingOrRecentUserLaunch(HWND hwnd) noexcept;
    static void SetUserLaunchCompletedCallback(UserLaunchCompletedCallback cb);

private:
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG id_object,
        LONG id_child,
        DWORD id_event_thread,
        DWORD time_ms) noexcept;

    void DispatchWinEvent(DWORD event, HWND hwnd) noexcept;
    void FlushCoalescedLocationEvents() noexcept;
    void FlushCoalescedTitleEvents() noexcept;
    void EmitEvent(const ShellWindowEvent& ev) noexcept;

    static inline constexpr UINT_PTR kTimerIdCoalescedLocation = 0x53484C43u;
    static inline constexpr UINT_PTR kTimerIdCoalescedTitle = 0x53485454u;
    static inline constexpr UINT_PTR kTimerIdLaunchRelocateSettle = 0x53484C52u;
    static inline constexpr UINT kCoalesceIntervalMs = 80u;
    static inline constexpr UINT kLaunchRelocateSettleIntervalMs = 90u;

    HWND host_hwnd_ = nullptr;
    UINT shell_hook_msg_id_ = 0;
    UINT taskbar_button_created_msg_id_ = 0;
    bool shell_hook_registered_ = false;
    bool initialized_ = false;
    bool location_timer_armed_ = false;
    bool title_timer_armed_ = false;
    bool relocate_settle_timer_armed_ = false;
    HWND active_move_size_hwnd_ = nullptr;
    std::vector<HWND> pending_location_hwnds_;
    std::vector<HWND> pending_title_hwnds_;
    std::vector<HWINEVENTHOOK> win_event_hooks_;
    struct EventObserverEntry {
        ObserverId id = 0;
        EventCallback callback;
    };

    EventCallback callback_;
    GetMinRectCallback get_min_rect_callback_;
    ObserverId next_observer_id_ = 1;
    std::vector<EventObserverEntry> observers_;
};

} // namespace liteshell::os

namespace liteshell {
using os::ShellHooks;
using os::ShellWindowEvent;
using os::ShellWindowEventType;
} // namespace liteshell
