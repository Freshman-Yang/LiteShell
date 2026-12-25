#pragma once

#include "os/pch.h"
#include "os/input/InputHookThread.h"
#include "os/services/AudioEndpointService.h"
#include "os/services/BluetoothService.h"
#include "os/services/CastService.h"
#include "os/services/DisplayBrightnessService.h"
#include "os/services/KeepAwakeService.h"
#include "os/services/LunarCalendarService.h"
#include "os/services/NightLightService.h"
#include "os/services/NotificationListenerService.h"
#include "os/services/PrivacyAccessService.h"
#include "os/services/RadioNetworkService.h"
#include "os/system/StartupPipeline.h"
#include "os/window/ShellHooks.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/TextureResourcePool.h"
#include "shell_view/AppCatalogBridge.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/PinnedItemsManager.h"
#include "host/HotkeyRouter.h"
#include "host/WindowSnapManager.h"

namespace liteshell::host {

// ============================================================================
// L5 Core Host Application: ShellHostContext Assembly, 7-Module Lifecycle
// Orchestration, 2000ms Watchdog Heartbeat & Named Pipe IPC Server
// ============================================================================

class ShellHostApp {
public:
    ShellHostApp();
    ~ShellHostApp() noexcept;

    ShellHostApp(const ShellHostApp&) = delete;
    ShellHostApp& operator=(const ShellHostApp&) = delete;

    // Initializes all shared Core/OS/ShellView infrastructure, creates and starts
    // all 7 L4 modules/plugins, starts the 2000ms heartbeat timer and IPC pipe server.
    bool Initialize(std::wstring_view initial_command_line = {});

    // Runs the main UI thread Win32 message pump until exit is requested.
    // Returns the HostExitCode value (0 = CleanExit, 100 = RestartRequested, 101 = FallbackToExplorer).
    uint32_t RunMessageLoop();

    // Shuts down all modules in reverse order and releases all shared resources.
    void Shutdown() noexcept;

    // Requests the host message loop to terminate with the specified HostExitCode.
    void RequestExit(HostExitCode exit_code) noexcept;

    using ExitDeadManSwitchCallback =
        void (*)(HostExitCode exit_code, bool urgent_hotkey) noexcept;
    static void SetExitDeadManSwitchCallback(ExitDeadManSwitchCallback callback) noexcept;

    [[nodiscard]] static bool ShouldPreserveImeOnCleanExit() noexcept;
    static void SetPreserveImeOnCleanExit(bool preserve) noexcept;
    static void SignalWatchdogCleanExitAck() noexcept;

    // Parses explorer.exe-compatible CLI arguments (e.g. "/select,<path>", "<folder_path>")
    // and dispatches RequestNavigateAndSelectEvent on the main UI thread.
    void HandleExternalCommandLine(std::wstring_view raw_command_line);

    // Client helper invoked by secondary Host.exe instances to forward their command line
    // to the primary instance over session-scoped IPC pipe.
    [[nodiscard]] static bool ForwardCommandLineToPrimaryInstance(
        std::wstring_view raw_command_line,
        uint32_t timeout_ms = 1500) noexcept;

    [[nodiscard]] static uint32_t GetCurrentSessionId() noexcept;
    [[nodiscard]] static bool BuildSameUserSecurityDescriptor(
        PSECURITY_DESCRIPTOR* out_sd,
        bool include_medium_il_label = true) noexcept;

private:
    static inline constexpr UINT_PTR kHeartbeatTimerId = 0x4C5301u;
    static inline constexpr UINT_PTR kStartupPipelineTimerId = 0x4C5303u;
    static inline constexpr UINT_PTR kTouchPostureDebounceTimerId = 0x4C5304u;
    static inline constexpr UINT_PTR kDwmBackdropReapplyTimerId = 0x4C5305u;
    static inline constexpr UINT_PTR kGpuHardwareUpgradeTimerId = 0x4C5306u;
    static inline constexpr UINT_PTR kDelayedResourceTrimTimerId = 0x4C5307u;
    static inline constexpr UINT_PTR kDriveTopologyRescanTimerId = 0x4C5308u;
    static inline constexpr UINT kTouchPostureDebounceMs = 450u;
    static inline constexpr UINT kDwmBackdropReapplyDebounceMs = 250u;
    static inline constexpr UINT kGpuHardwareUpgradeInitialMs = 3000u;
    static inline constexpr UINT kGpuHardwareUpgradeRetryMs = 5000u;
    static inline constexpr UINT kDelayedResourceTrimDebounceMs = 2500u;
    static inline constexpr UINT kDriveTopologyRescanDelayMs = 200u;
    static inline constexpr uint32_t kGpuHardwareUpgradeMaxRetries = 12u;
    static inline constexpr UINT kMsgHostRequestExit = WM_APP + 0x50u;
    static inline constexpr UINT kMsgStartupPipelineFinished = WM_APP + 0x51u;
    static inline constexpr UINT kMsgCheckTabletPosture = WM_APP + 0x52u;

    bool CreateHostControlWindow();
    void DestroyHostControlWindow() noexcept;
    std::optional<LRESULT> OnHostWindowMessage(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    void StartTabletPostureWatcher() noexcept;
    void StopTabletPostureWatcher() noexcept;
    void ScheduleTabletPostureCheck() noexcept;
    void EvaluateTabletPosture(bool force) noexcept;
    void ReconcileLogicalDriveTopology(
        DWORD hint_arrival_mask,
        DWORD hint_removal_mask,
        bool is_media_change,
        bool schedule_followup_rescan) noexcept;
    static void CALLBACK OnSlateModeRegChanged(
        PVOID context,
        BOOLEAN timer_or_wait_fired) noexcept;

    void SignalHeartbeat() noexcept;
    void SignalWatchdogLogLevelSync() noexcept;
    void ScheduleDwmBackdropReapply(UINT delay_ms = kDwmBackdropReapplyDebounceMs) noexcept;
    void ScheduleGpuHardwareUpgradeCheck(bool reset_retry_budget, UINT delay_ms = kGpuHardwareUpgradeInitialMs) noexcept;
    void OnGpuDeviceLostRecovered() noexcept;
    void BridgeWorkAreaTopologyCallback();
    void OnConfigReloaded(ConfigReloadDomain domain_mask);
    void OnFlyoutVisibilityChanged(const events::FlyoutVisibilityChangedEvent& ev);
    void EvaluateBatteryAutoPowerSaver(bool is_threshold_change = false) noexcept;
    void ApplyAutoPowerSaverAsync(bool enable) noexcept;
    void SyncLockScreenForCurrentOrientation(bool force_query_current = true) noexcept;
    [[nodiscard]] bool HasAnyOpenTransientPanelOrWindow() const noexcept;
    void ScheduleDelayedResourceTrim(UINT delay_ms = kDelayedResourceTrimDebounceMs) noexcept;
    void CancelDelayedResourceTrim() noexcept;
    void PerformDelayedResourceTrim() noexcept;
    void TrimAllModulesAndGpu() noexcept;

    void StartIpcPipeServer();
    void StopIpcPipeServer() noexcept;
    void IpcPipeServerThreadLoop();
    void StartDropBridgePipeServer();
    void StopDropBridgePipeServer() noexcept;
    void DropBridgePipeServerThreadLoop();
    static bool OnImmediateHookAction(uint32_t action_id, void* context) noexcept;

    std::atomic<uint32_t> exit_code_{ToExitCodeValue(HostExitCode::CleanExit)};
    bool initialized_{false};
    bool lifecycle_active_{false};

    // L2 Core Services
    core::EventBus event_bus_;
    core::ThreadPool thread_pool_;
    core::ConfigCenter config_center_;
    core::ThemeManager theme_manager_;
    core::RenderEngine render_engine_;
    core::BrushAndFontCache brush_font_cache_;
    core::TextureResourcePool texture_pool_;

    // L1 OS Services
    os::WorkAreaManager work_area_mgr_;
    os::ShellHooks shell_hooks_;
    os::InputHookThread input_hook_;
    os::LunarCalendarService lunar_service_;
    os::RadioNetworkService radio_service_;
    os::BluetoothService bluetooth_service_;
    os::AudioEndpointService audio_service_;
    os::DisplayBrightnessService brightness_service_;
    os::NightLightService night_light_service_;
    os::KeepAwakeService keep_awake_service_;
    os::CastService cast_service_;
    os::NotificationListenerService notification_service_;
    os::PrivacyAccessService privacy_service_;
    os::StartupPipeline startup_pipeline_;

    // L3.5 Shared ShellView Services
    shell_view::DesktopNamespaceModel desktop_model_;
    shell_view::IconExtractionPipeline icon_pipeline_;
    shell_view::PinnedItemsManager pinned_mgr_;
    shell_view::FileOperationEngine file_op_engine_;
    shell_view::NativeContextMenuHost context_menu_host_;
    shell_view::AppCatalogBridge app_catalog_;

    // L5 Host Global Window & Hotkey Schedulers
    WindowSnapManager window_snap_mgr_;
    HotkeyRouter hotkey_router_;

    // Assembled Context & 7 L4 Modules/Plugins
    ShellHostContext host_context_{};
    std::vector<std::unique_ptr<IShellModule>> modules_;
    uint32_t active_flyout_mask_{0};

    core::EventBus::ScopedSubscription config_reload_sub_;
    core::EventBus::ScopedSubscription flyout_vis_sub_;
    core::EventBus::ScopedSubscription host_exit_sub_;
    core::EventBus::ScopedSubscription device_recovered_sub_;
    core::EventBus::ScopedSubscription idle_trim_sub_;
    core::EventBus::ScopedSubscription power_saver_policy_sub_;
    core::EventBus::ScopedSubscription mic_mute_sub_;
    uint64_t work_area_topology_cb_id_{0};
    uint32_t gpu_hw_upgrade_retries_left_{0};

    // Hidden host control window, heartbeat event & WTS session notification
    os::Win32Window host_control_window_;
    HANDLE heartbeat_event_{nullptr};
    HANDLE log_level_sync_event_{nullptr};
    HANDLE shell_ready_event_{nullptr};
    bool wts_registered_{false};
    HPOWERNOTIFY battery_pct_notify_{nullptr};
    HPOWERNOTIFY acdc_power_notify_{nullptr};

    // Tablet posture / physical keyboard & volume hotplug monitoring
    HDEVNOTIFY kbd_dev_notify_{nullptr};
    HDEVNOTIFY vol_dev_notify_{nullptr};
    HDEVNOTIFY wpd_dev_notify_{nullptr};
    UINT drive_topology_bridge_msg_{0};
    DWORD last_logical_drives_mask_{0};
    HKEY slate_mode_reg_key_{nullptr};
    HANDLE slate_mode_reg_event_{nullptr};
    HANDLE slate_mode_wait_handle_{nullptr};
    std::atomic<uint64_t> posture_apply_gen_{0};
    bool has_evaluated_posture_{false};
    bool is_tablet_posture_{false};
    bool applied_touch_keyboard_auto_{false};
    std::string applied_touch_keyboard_mode_;

    // Orientation-aware lock screen wallpaper sync (only active when lockscreen_portrait is configured)
    std::atomic<uint64_t> lockscreen_sync_gen_{0};
    std::wstring last_synced_lockscreen_path_;

    // Named Pipe IPC server for secondary instance CLI forwarding
    std::atomic<bool> ipc_stop_requested_{false};
    HANDLE ipc_stop_event_{nullptr};
    std::thread ipc_thread_;

    // Duplex Named Pipe server for Medium-IL Watchdog OLE Drop Bridge
    std::thread drop_bridge_thread_;
};

} // namespace liteshell::host
