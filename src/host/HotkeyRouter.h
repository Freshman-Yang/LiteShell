#pragma once

#include "os/pch.h"
#include "os/input/InputHookThread.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/WorkAreaManager.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "host/WindowSnapManager.h"

namespace liteshell::host {

// ============================================================================
// 3.7.2 Global Hotkey Action Router & System Tools Bridge
// ============================================================================

enum class HotkeyActionId : uint32_t {
    None = 0,

    // Core Panels & Cohesive Plugins
    ToggleStartMenu = 1,
    ToggleLauncher = 2,
    ToggleClipboard = 3,
    OpenFileManager = 4,
    ToggleQuickSettings = 5,
    ToggleCalendar = 6,
    OpenWinXMenu = 7,

    // System Tools Bridge
    OpenRunDialog = 10,
    OpenSystemSettings = 11,
    ScreenSnip = 12,
    ScreenSnipAlt = 13,
    ScreenRecord = 14,
    TextExtractor = 15,
    OpenAboutSettings = 16,
    OpenAccessibility = 17,
    OpenProjectDisplay = 18,
    OpenCastSettings = 19,
    OpenGameBar = 24,

    // Desktop & Taskbar Batch Arrangement
    ShowDesktop = 20,
    MinimizeAll = 21,
    RestoreAll = 22,
    MinimizeOthers = 23,

    // Virtual Workspaces (Win+Tab / Win+Ctrl+Left/Right/D/F4)
    ToggleTaskView = 25,
    WorkspaceSwitchPrev = 26,
    WorkspaceSwitchNext = 27,
    WorkspaceCreate = 28,
    WorkspaceClose = 29,

    // Keyboard Window Snap & Cross-Monitor Migration
    SnapLeft = 30,
    SnapRight = 31,
    SnapUpOrMaximize = 32,
    SnapDownOrMinimize = 33,
    MoveMonitorLeft = 34,
    MoveMonitorRight = 35,

    // Emergency Rescue & Shell Fallback Hotkeys (Ctrl+Alt+Shift+R / Ctrl+Alt+Shift+E)
    EmergencyRestartHost = 40,
    EmergencyFallbackExplorer = 41,

    // Additional Native Win11 Shell Hotkeys
    OpenAudioOutput = 45,          // Win+Ctrl+V
    ToggleMicMute = 46,            // Win+Alt+K
    ToggleColorFilter = 47,        // Win+Ctrl+C
    OpenOnScreenKeyboard = 48,     // Win+Ctrl+O
    FullScreenScreenshot = 49,     // Win+PrtSc
    SnapTopHalf = 52,              // Win+Alt+Up
    SnapBottomHalf = 53,           // Win+Alt+Down
    StretchVertical = 54,          // Win+Shift+Up
    RestoreOrMinimizeVertical = 55,// Win+Shift+Down

    // Taskbar Slots 1~10 (0..9) x 4 Modifiers (None, Shift, Ctrl, Alt) => 100..139
    TaskbarSlotBase = 100,
    TaskbarSlotMax = 139,
};

class HotkeyRouter {
public:
    using HostExitCallback = std::function<void(HostExitCode)>;

    HotkeyRouter();
    ~HotkeyRouter() noexcept;

    HotkeyRouter(const HotkeyRouter&) = delete;
    HotkeyRouter& operator=(const HotkeyRouter&) = delete;

    bool Initialize(
        HWND host_message_hwnd,
        os::InputHookThread* input_hook,
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        os::WorkAreaManager* work_area_mgr,
        WindowSnapManager* snap_manager,
        HostExitCallback host_exit_cb = nullptr);

    void Shutdown() noexcept;

    // Reloads hotkeys.toml bindings and updates InputHookThread lookup table.
    void ReloadBindings(bool report_conflicts_osd = true);

    // Invoked on the main UI thread when InputHookThread posts kDefaultHotkeyWindowMessage.
    void DispatchHotkeyAction(uint32_t raw_action_id);

    // Dispatches FlyoutKind::RunDialog toggle request over EventBus.
    void InvokeRunFileDialog();

private:
    static void CALLBACK ForegroundWinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG id_object,
        LONG id_child,
        DWORD id_event_thread,
        DWORD time_ms) noexcept;

    void OnMonitorOcclusionChanged(const events::MonitorOcclusionChangedEvent& ev);
    void UpdateEffectiveSingleWinState() noexcept;

    [[nodiscard]] HMONITOR ResolveActiveMonitor() const noexcept;
    [[nodiscard]] events::OcclusionState GetActiveMonitorOcclusion() const noexcept;
    [[nodiscard]] bool IsForegroundFullscreenRemoteOrVm() const noexcept;
    [[nodiscard]] bool IsForegroundFullscreenExclusiveGame(HMONITOR active_mon) const noexcept;

    void OpenConfiguredFileManagerWindow(HMONITOR target_monitor = nullptr);

    HWND host_message_hwnd_{nullptr};
    os::InputHookThread* input_hook_{nullptr};
    core::ConfigCenter* config_center_{nullptr};
    core::EventBus* event_bus_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    os::WorkAreaManager* work_area_mgr_{nullptr};
    WindowSnapManager* snap_manager_{nullptr};
    HostExitCallback host_exit_cb_;

    core::EventBus::ScopedSubscription config_reload_sub_;
    core::EventBus::ScopedSubscription occlusion_sub_;

    core::HotkeyOptions options_{};
    std::vector<std::wstring> passthrough_whitelist_lower_;
    bool single_win_configured_{true};
    HWINEVENTHOOK foreground_hook_{nullptr};
    std::unordered_map<HMONITOR, events::OcclusionState> monitor_occlusions_;
    bool initialized_{false};
};

} // namespace liteshell::host
