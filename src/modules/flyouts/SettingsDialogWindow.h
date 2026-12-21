#pragma once

#include "os/pch.h"
#include "os/services/AccessibilityAndInputService.h"
#include "os/services/AudioEndpointService.h"
#include "os/services/BluetoothService.h"
#include "os/services/DefenderSecurityService.h"
#include "os/services/PrivacyAccessService.h"
#include "os/services/GpuEncoderDiscovery.h"
#include "os/services/InputSettingsService.h"
#include "os/services/NetworkAdvancedService.h"
#include "os/services/OcrModelManager.h"
#include "os/services/RadioNetworkService.h"
#include "os/services/StorageAndGraphicsService.h"
#include "os/services/SystemExtrasService.h"
#include "os/services/SystemSettingsService.h"
#include "os/services/WindowsUpdateService.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "core/render/WallpaperThumbCache.h"
#include "ui/Widget.h"
#include "UpdateService.h"
#include "WifiQrCode.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

// ============================================================================
// Modern Fluent D2D LiteShell Settings & Uninstall Confirmation Window
// - Zero boot footprint: HWND, SwapChainSurface, and Widget tree are created
//   strictly on demand and completely destroyed on close (Destroy-on-Close).
// - Real-time linkage across Language, Theme/Material, Wallpaper, Desktop Icons,
//   Taskbar, Start Menu privacy, Launcher scan roots/depths, and Display Hz.
// ============================================================================

class SettingsDialogWindow : public os::Win32Window {
public:
    using VisibilityChangedCallback = std::function<void(bool visible, HMONITOR monitor)>;

    enum class DialogMode : uint8_t {
        FullSettings = 0,
        StandaloneUninstall = 1,
    };

    enum class NavTab : uint8_t {
        Personalization = 0,
        TaskbarAndPanels = 1,
        Display = 2,
        Devices = 3,
        Network = 4,
        TimeAndLanguage = 5,
        Security = 6,
        WindowsUpdate = 7,
        About = 8,
        Launcher = 9,
        LiteShell = 10,
        Count = 11,
    };

    enum class ScrollTarget : uint8_t {
        None = 0,
        Bottom,
        Updates,
        Notifications,
    };

    inline static constexpr float kSettingsWidthDip = 720.0f;
    inline static constexpr float kSettingsHeightDip = 508.0f;
    inline static constexpr float kMinSettingsWidthDip = 560.0f;
    inline static constexpr float kMinSettingsHeightDip = 380.0f;

    inline static constexpr float kUninstallWidthDip = 432.0f;
    inline static constexpr float kUninstallHeightDip = 256.0f;

    inline static constexpr float kWorkAreaMarginDip = 24.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f;

    SettingsDialogWindow();
    ~SettingsDialogWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowSettings(
        HMONITOR preferred_monitor = nullptr,
        std::optional<NavTab> target_tab = std::nullopt,
        ScrollTarget scroll_target = ScrollTarget::None,
        std::string anchor_key = {});
    void ShowUninstallConfirm(HMONITOR preferred_monitor = nullptr);
    void HideDialog(bool notify_bus = true);
    void ToggleSettings(
        HMONITOR preferred_monitor = nullptr,
        std::optional<NavTab> target_tab = std::nullopt);

    [[nodiscard]] bool IsFlyoutVisible() const noexcept { return is_visible_; }
    [[nodiscard]] bool IsBrowseModalOpen() const noexcept { return browse_modal_open_; }
    [[nodiscard]] HMONITOR GetActiveMonitor() const noexcept { return active_monitor_; }
    [[nodiscard]] NavTab GetActiveTab() const noexcept { return active_tab_; }

    void OnConfigReloaded(ConfigReloadDomain domain_mask);
    void RefreshThemeAndMaterial(bool reapply_material = true);
    void OnPowerSaverStateMaybeChanged();
    void OnDeviceLostRecovered();
    void OnDisplayTopologyChanged();
    void RepositionOnActiveMonitor();
    void TrimResources();

    void SetVisibilityChangedCallback(VisibilityChangedCallback callback) {
        visibility_changed_cb_ = std::move(callback);
    }

    void SetUpdateService(UpdateService* update_service) noexcept;
    void SetDoNotDisturbCallbacks(
        std::function<bool()> get_effective_cb,
        std::function<void(bool)> set_effective_cb,
        std::function<void(bool)> set_schedule_enabled_cb) {
        get_effective_dnd_cb_ = std::move(get_effective_cb);
        set_effective_dnd_cb_ = std::move(set_effective_cb);
        set_dnd_schedule_enabled_cb_ = std::move(set_schedule_enabled_cb);
    }
    void OnDoNotDisturbStateChanged();
    void OnUpdateStateChanged(const UpdateSnapshot& snapshot);
    void OnRadioNetworkStateChanged(const os::RadioNetworkSnapshot& snapshot);
    void OnBluetoothStateChanged(const os::BluetoothSnapshot& snapshot);
    void OnAudioStateChanged(const os::AudioEndpointSnapshot& snapshot);

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class SettingsRootWidget;
    friend class SettingsRootWidget;

    enum class OverlayModalKind : uint8_t {
        None = 0,
        UninstallConfirm,
        ExitLiteShellConfirm,
        RestoreDefaultsConfirm,
        ResolutionRevertConfirm,
        UpdateDeployConfirm,
        WuUninstallConfirm,
        WuRebootConfirm,
        WuShutdownConfirm,
        WuActiveHoursPicker,
        ColorPicker,
        RenamePcPrompt,
        ProxyEditPrompt,
        ProxyBypassPrompt,
        ProxyPacPrompt,
        ProductKeyPrompt,
        WifiPasswordQr,
        VpnDeleteConfirm,
        NetResetStackConfirm,
        NetResetFullConfirm,
        NetRebootConfirm,
    };

    enum class ColorPickerTarget : uint8_t {
        AccentColor = 0,
        SolidWallpaper = 1,
    };

    enum class TimeRangePickerTarget : uint8_t {
        WuActiveHours = 0,
        DndSchedule = 1,
    };

    enum class InlineToastKind : uint8_t {
        None = 0,
        Info,
        Warning,
    };

    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    struct DisplayResolutionOption {
        uint32_t width = 0;
        uint32_t height = 0;

        bool operator==(const DisplayResolutionOption&) const noexcept = default;
    };

    struct DisplayAdapterSnapshot {
        std::wstring device_name;   // e.g. L"\\\\.\\DISPLAY1"
        std::wstring friendly_name; // e.g. L"1: Surface Display"
        bool is_primary = false;
        uint32_t current_width = 0;
        uint32_t current_height = 0;
        uint32_t current_hz = 60;
        std::vector<uint32_t> supported_hz;
        std::vector<DisplayResolutionOption> supported_resolutions;
        os::DisplayAdvancedInfo adv{};
    };

    bool OpenInternal(
        DialogMode mode,
        HMONITOR preferred_monitor,
        std::optional<NavTab> target_tab = std::nullopt,
        ScrollTarget scroll_target = ScrollTarget::None,
        std::string anchor_key = {});
    bool EnsureWindowAndSurface(const RectI& initial_bounds_px, uint32_t initial_dpi);
    void RegisterPowerNotifications() noexcept;
    void UnregisterPowerNotifications() noexcept;
    void ReleaseIdleWindowAndWidgets() noexcept;
    void ScheduleIdleTeardown() noexcept;
    void SetActiveModal(OverlayModalKind kind) noexcept;

    [[nodiscard]] HMONITOR ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept;
    [[nodiscard]] RectI ComputeCenteredBounds(
        HMONITOR target_monitor,
        DialogMode mode,
        uint32_t& out_dpi) const noexcept;
    void ApplyWindowGeometryForCurrentState();
    [[nodiscard]] LRESULT PerformNcHitTest(POINT screen_pt) const noexcept;
    void SaveCurrentWindowGeometry() noexcept;

    // Display & hardware queries & live mode switching
    [[nodiscard]] static std::vector<DisplayAdapterSnapshot> CollectDisplaySnapshots(bool is_english);
    void ApplyCollectedDisplaySnapshots(std::vector<DisplayAdapterSnapshot> collected);
    void RefreshDisplaySnapshots();
    void RefreshHardwareSnapshots();
    void RefreshPrintersAsync();
    void RefreshSystemAndPowerSnapshots();
    void RefreshStorageOverviewAsync();
    void RefreshLockScreenInfoAsync(bool force = false);
    void RefreshDisplayAndPowerAsync(bool force = false);
    void RefreshHardwareAsync(bool force = false);
    void RefreshTimeAndInputAsync(bool force = false);
    void RefreshProxyAsync(bool force = false);
    void RefreshDeviceAboutAsync(bool force = false);
    void PrewarmSettingsStatesAsync(NavTab priority_tab);
    void ClearCachedSnapshotsOnShutdown() noexcept;
    [[nodiscard]] static bool IsSnapshotFresh(
        std::chrono::steady_clock::time_point ts,
        std::chrono::seconds ttl) noexcept {
        return ts.time_since_epoch().count() != 0 &&
               (std::chrono::steady_clock::now() - ts) < ttl;
    }
    void ToggleHagsAsync(bool enabled);
    void SetConsoleLockOnWakeAsync(bool on_battery, bool require_signin);
    void ScanTempFilesAsync();
    void CleanSelectedTempFilesAsync();
    void RequestDisableVolumeEncryption(wchar_t drive_letter, std::wstring drive_label);
    void OpenStorageDriveInExplorer(const std::wstring& root_path);
    void RefreshInputSnapshot();
    const std::vector<os::InputLanguageCatalogGroup>& EnsureInputCatalogLoaded();
    [[nodiscard]] bool IsDefenderInteractive() const noexcept;
    void RefreshDefenderStatusAsync();
    void RefreshPrivacyConsentAsync();
    void SetPrivacySystemGlobalAsync(os::PrivacyCapability cap, bool allow);
    void SetPrivacyNonPackagedAsync(os::PrivacyCapability cap, bool allow);
    void SetPrivacyAppConsentAsync(
        os::PrivacyCapability cap,
        std::wstring package_family_name,
        bool allow);
    void RefreshRecordingGpusAsync();
    void LoadDefenderAdminSnapshotAsync();
    void RunDefenderScanAsync(int scan_type, std::wstring target_path = {});
    void RunDefenderSignatureUpdateAsync();
    void CancelDefenderScanAsync();
    void RestoreDefenderQuarantineItemAsync(os::DefenderQuarantineItem item, bool also_add_exclusion);
    void RestoreAllDefenderQuarantineAsync();
    void BrowseAndScanDefenderTarget(bool pick_folder);
    void BrowseAndAddDefenderExclusion(bool pick_folder);
    void RemoveDefenderExclusionAsync(os::DefenderExclusionKind kind, std::wstring value);
    void SetDefenderPreferenceAsync(std::wstring pref_key, int32_t value, std::wstring display_label);
    void SyncDefenderPrefsDraftFromSnapshot();
    [[nodiscard]] std::vector<os::DefenderPreferenceChange> CollectDefenderPrefsDraftChanges() const;
    [[nodiscard]] bool HasDefenderPrefsDraftChanges() const noexcept;
    void DiscardDefenderPrefsDraft();
    void ApplyDefenderPrefsBatchAsync(std::function<void()> on_applied = nullptr);
    void DismissSecurityHealthAlertAsync(os::SecurityHealthPillar pillar, uint32_t status_code);
    void LaunchWindowsFirewallCpl();

    // Windows Update tab async operations & modal confirmations
    void RefreshWindowsUpdatePolicyOnly(bool rebuild_now = true);
    void RefreshWindowsUpdateSnapshotAsync(bool online_scan = false, bool rebuild_now = true);
    void CancelWindowsUpdateScanOrInstall();
    void SetWindowsUpdatePauseAsync(int32_t days, bool extend_from_current, bool then_scan = false);
    void SetWindowsUpdateUxPrefAsync(std::wstring pref_key, int32_t v1, int32_t v2);
    void SyncWuPolicyDraftFromSnapshot();
    [[nodiscard]] bool HasWuPolicyDraftChanges() const noexcept;
    void UpdateWuPolicyDraft(const std::function<void(os::WindowsUpdatePolicyBatch&)>& mutator);
    void DiscardWuPolicyDraft();
    void ApplyWindowsUpdatePolicyBatchAsync(std::function<void()> on_applied = nullptr);
    void RequestCloseWithUnsavedCheck();
    void RequestSwitchNavTab(NavTab next_tab);
    void SwitchNavTabImmediate(NavTab next_tab);
    void InstallSelectedWindowsUpdatesAsync();
    void SetWindowsUpdateHiddenAsync(std::wstring update_id, bool hide);
    void ExecuteConfirmedWuUninstall();
    void ExecuteConfirmedWuPowerAction(bool is_restart);
    bool ApplySelectedDisplayRefreshRate(uint32_t new_hz);
    bool ApplySelectedDisplayResolution(uint32_t width, uint32_t height);
    bool ApplySelectedDisplayOrientation(uint32_t new_orientation);
    bool ApplySelectedDisplayTopology(os::DisplayTopologyMode mode);
    void ArmDisplayRevertConfirmation(std::wstring dev_name, const DEVMODEW& prev_dm);
    void ArmTopologyRevertConfirmation(os::DisplayTopologyMode prev_mode);
    void ConfirmPendingResolutionChange();
    void RevertPendingResolutionChange();

    // In-app Fluent D2D color picker commit handler
    void ApplyColorPickerResult(ColorPickerTarget target, ColorRgba chosen);

    // OS Personalize registry helpers (for Explorer-less Windows 11 environment)
    [[nodiscard]] static bool QuerySystemAppsDarkMode() noexcept;
    static bool SetSystemAppsAndShellDarkMode(bool dark_mode) noexcept;
    static bool SetSystemTransparencyEnabled(bool enabled) noexcept;
    static void SetSystemDesktopWallpaper(std::wstring_view wallpaper_path) noexcept;

    // File / Folder pickers & actions
    void BrowseWallpaperPath(bool is_portrait, bool separate_from_portrait = false);
    void ApplyLandscapeWallpaperPath(const std::wstring& path, bool separate_from_portrait = false);
    void ApplyPortraitWallpaperPath(const std::wstring& path);
    void ClearPortraitWallpaperPath();
    void BrowseLockScreenWallpaper(bool is_portrait = false, bool separate_from_portrait = false);
    void ApplyLockScreenWallpaperPath(const std::wstring& path, bool is_portrait = false, bool separate_from_portrait = false);
    void ClearPortraitLockScreenPath();
    void ToggleLockScreenPolicyAsync(uint8_t policy_kind, bool enable);
    void RefreshLockScreenInfo();
    void RefreshMouseSettingsSnapshot();
    void RefreshAccessibilityAndInputExtras();
    [[nodiscard]] bool SyncLiveDeviceInputSnapshots();
    void RefreshDateTimeSnapshot();
    void RefreshProxySnapshot();
    void RefreshDeviceAboutSnapshot();
    void EnsureAboutWallpaperPreviewLoaded();
    void ReleaseAboutWallpaperPreview(bool keep_cpu_pixels = false) noexcept;
    void EnsurePersonalizationWallpapersLoaded(bool force_refresh_history = false);
    void EnsurePersonalizationLockScreenLoaded(bool force_refresh = false);
    void ReleasePersonalizationWallpaperPreviews(bool keep_cpu_pixels = false) noexcept;
    void RefreshSystemExtrasSnapshots();
    void EnsureRadioNetworkLoaded();
    void EnsureBluetoothLoaded();
    void SetRadioFullModeHold(bool hold) noexcept;
    void RefreshActiveTabOnEnter(NavTab tab, bool is_fresh_open);
    void RefreshShellExtensionsCatalogAsync();
    void UpdateTabRegWatch(bool active) noexcept;
    void HandleTabRegWatchDebounce();
    void HandleDeviceChangeDebounce();
    static void CALLBACK OnTabRegChanged(PVOID context, BOOLEAN timer_or_wait_fired) noexcept;
    void OpenQuickSettingsPage(events::QuickSettingsTargetPage page);
    void LaunchBluetoothFileTransfer();
    void RequestToggleNetworkAdapter(const std::wstring& alias, bool enable);
    void RequestWifiProfilePasswordModal(const std::wstring& profile_name);
    void CopyTextToClipboardWithToast(const std::wstring& text, const std::wstring& toast_label);
    void ClearWifiSecretModalState() noexcept;
    void SyncSystemTimeAsync();
    void RefreshWindowsActivationAsync();
    void OpenRenamePcModal();
    void CommitRenamePcFromModal(const std::wstring& new_name);
    void OpenProxyEditModal();
    void CommitProxyEditFromModal(const std::wstring& server_text);
    void OpenProxyBypassModal();
    void CommitProxyBypassFromModal(const std::wstring& bypass_text);
    void OpenProxyPacModal();
    void CommitProxyPacFromModal(const std::wstring& pac_text);
    void RefreshAdapterDetailsAsync(const std::wstring& adapter_guid, bool force = false);
    void RequestSetAdapterNetworkCategory(const std::wstring& adapter_guid, os::WifiNetworkCategory target);
    void RequestApplyAdapterIpConfig(
        const std::wstring& adapter_guid,
        uint32_t if_index,
        bool is_wifi,
        bool dhcp,
        const std::wstring& ipv4,
        const std::wstring& mask,
        const std::wstring& gateway);
    void RequestApplyAdapterDnsConfig(
        const std::wstring& adapter_guid,
        uint32_t if_index,
        bool is_wifi,
        bool dhcp,
        const std::wstring& dns1,
        const std::wstring& dns2);
    void RefreshVpnEntriesAsync();
    void RequestToggleVpnConnection(const std::wstring& entry_name, const std::wstring& pbk_path, bool connect);
    void RequestCreateVpnEntry(const os::VpnCreateRequest& req);
    void ExecuteConfirmedVpnDelete();
    void RequestOpenVpnProperties(const std::wstring& entry_name, const std::wstring& pbk_path);
    void RequestFlushDnsCache();
    void ExecuteConfirmedNetResetStack();
    void ExecuteConfirmedNetResetFull();
    void ExecuteConfirmedNetReboot();
    void OpenProductKeyModal();
    void CommitProductKeyFromModal(const std::wstring& key_text);
    void CopyDeviceSpecsToClipboard();
    void DestroyWindowIcons() noexcept;
    void BrowseAndAddCustomScanFolder();
    void BrowseScreenCaptureSaveDir(bool is_record);
    void BrowseAndAddDisplayColorProfile(std::wstring dev_name, bool is_hdr_profile);
    void OpenConfigFolderInFileManager();
    void OpenLogsFolderInFileManager();
    void ClearLogsAndDumpsWithToast();
    void ExportDiagnosticBundleWithToast();
    void ExecuteConfirmedRestoreDefaults();
    void RequestHostRestart();
    void ExecuteConfirmedExitLiteShell();
    void ExecuteConfirmedUninstall();
    void ExecuteConfirmedUpdateDeploy();
    void StartEnhancedOcrDownload();
    void OnOcrDownloadProgressMainThread(const os::OcrDownloadSnapshot& snap);
    void ShowToastWarning(std::wstring message);
    void ShowToastInfo(std::wstring message);
    void ShowInlineToast(InlineToastKind kind, std::wstring message, uint32_t duration_ms);
    void DismissInlineToast();

    ShellHostContext ctx_{};
    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    std::shared_ptr<AsyncLifetime> alive_token_;

    DialogMode mode_ = DialogMode::FullSettings;
    NavTab active_tab_ = NavTab::Personalization;

    bool is_visible_ = false;
    bool last_known_power_saver_active_ = false;
    bool is_opening_ = false;
    bool is_dragging_window_ = false;
    bool user_dragged_position_ = false;
    bool in_paint_ = false;
    bool backdrop_active_ = false;
    bool browse_modal_open_ = false;
    bool used_shell_file_dialog_ = false;
    bool used_winrt_apis_ = false;
    bool window_is_resizable_mode_ = false;
    bool is_window_maximized_ = false;
    bool saved_maximized_ = false;
    bool tracking_nc_mouse_leave_ = false;
    bool nc_max_btn_pressed_ = false;
    SizeF saved_normal_size_dip_{kSettingsWidthDip, kSettingsHeightDip};
    [[nodiscard]] bool GetEffectiveDoNotDisturb() const;
    void SetEffectiveDoNotDisturb(bool enabled);
    void SetDoNotDisturbScheduleEnabled(bool enabled);

    OverlayModalKind active_modal_ = OverlayModalKind::None;
    ColorPickerTarget color_picker_target_ = ColorPickerTarget::AccentColor;
    TimeRangePickerTarget time_range_picker_target_ = TimeRangePickerTarget::WuActiveHours;
    std::function<bool()> get_effective_dnd_cb_;
    std::function<void(bool)> set_effective_dnd_cb_;
    std::function<void(bool)> set_dnd_schedule_enabled_cb_;
    bool keep_user_config_ = false;
    bool uninstall_launched_ = false;

    bool has_pending_resolution_revert_ = false;
    bool revert_is_topology_ = false;
    int32_t resolution_revert_seconds_ = 15;
    std::wstring revert_display_device_;
    DEVMODEW revert_display_devmode_{};
    os::DisplayTopologyMode revert_display_topology_ = os::DisplayTopologyMode::Internal;

    POINT drag_start_cursor_screen_{0, 0};
    RectI drag_start_window_bounds_{};

    float corner_radius_dip_ = kCornerRadiusDip;
    uint64_t lifecycle_seq_ = 0;
    uint64_t pending_teardown_seq_ = 0;
    HMONITOR active_monitor_ = nullptr;
    RectI target_bounds_px_{};

    std::vector<DisplayAdapterSnapshot> displays_;
    size_t selected_display_index_ = 0;
    uint32_t display_target_count_ = 1u;
    os::DisplayTopologyMode display_topology_mode_ = os::DisplayTopologyMode::Internal;
    os::TouchpadSettingsSnapshot touchpad_snapshot_{};
    os::PrintersSnapshot printers_snapshot_{};
    bool hardware_loaded_ = false;
    bool printers_loading_ = false;
    uint64_t printers_query_seq_ = 0;
    os::PowerSettingsSnapshot power_snapshot_{};
    os::GraphicsSettingsSnapshot graphics_snapshot_{};
    bool graphics_loaded_ = false;
    bool hags_busy_ = false;
    bool console_lock_busy_ = false;
    os::StorageOverviewSnapshot storage_overview_{};
    bool storage_overview_loaded_ = false;
    bool storage_overview_loading_ = false;
    uint64_t storage_overview_seq_ = 0;
    wchar_t storage_decrypt_busy_letter_ = 0;
    os::StorageSenseSettings storage_sense_{};
    bool storage_sense_loaded_ = false;
    bool temp_cleanup_expanded_ = false;
    bool temp_cleanup_scanning_ = false;
    bool temp_cleanup_cleaning_ = false;
    uint64_t temp_cleanup_seq_ = 0;
    std::shared_ptr<std::atomic<bool>> storage_scan_cancel_token_;
    os::TempCleanupScanSnapshot temp_cleanup_scan_{};
    std::vector<os::CleanupCategoryId> temp_cleanup_selected_;
    os::InputSettingsSnapshot input_snapshot_{};
    std::vector<os::InputLanguageCatalogGroup> input_catalog_;
    bool input_catalog_loaded_ = false;
    bool system_power_snapshots_loaded_ = false;
    bool system_advanced_expanded_ = false;
    enum class WifiConnectMode : uint8_t {
        None = 0,
        Password,
        Enterprise,
        Hidden,
    };

    bool wifi_networks_expanded_ = false;
    bool wifi_networks_show_all_ = false;
    WifiConnectMode wifi_connect_mode_ = WifiConnectMode::None;
    std::wstring wifi_connect_ssid_;
    uint32_t wifi_connect_auth_algo_ = 0;
    bool wifi_connect_auto_ = true;
    os::HiddenWifiSecurity wifi_hidden_security_ = os::HiddenWifiSecurity::Wpa2Personal;
    std::wstring wifi_connect_error_;
    bool wifi_known_expanded_ = false;
    bool hotspot_details_expanded_ = false;
    bool hotspot_editing_ = false;
    bool hotspot_show_password_ = false;
    os::HotspotBand hotspot_editing_band_ = os::HotspotBand::Auto;
    std::wstring hotspot_validation_error_;

    enum class NetEditMode : uint8_t {
        None = 0,
        Ip,
        Dns,
    };

    // Expanded adapter details (Ethernet, WLAN, VirtualTun, Other) + IP/DNS inline editor
    std::wstring expanded_adapter_guid_;
    os::AdapterNetDetails expanded_adapter_details_{};
    uint64_t adapter_details_seq_ = 0;
    std::wstring adapter_details_inflight_guid_;
    std::wstring adapter_details_queried_guid_;
    bool net_category_busy_ = false;
    NetEditMode net_edit_mode_ = NetEditMode::None;
    std::wstring net_edit_adapter_guid_;
    uint32_t net_edit_if_index_ = 0;
    bool net_edit_is_wifi_ = false;
    bool net_edit_dhcp_ = true;
    bool net_edit_busy_ = false;
    std::wstring net_edit_error_;

    // Built-in VPN (RAS, strictly on-demand, zero-cost when no .pbk exists)
    std::vector<os::VpnEntry> vpn_entries_;
    bool vpn_loaded_ = false;
    uint64_t vpn_query_seq_ = 0;
    bool vpn_adding_ = false;
    bool vpn_create_busy_ = false;
    bool vpn_props_busy_ = false;
    os::VpnTunnelType vpn_add_type_ = os::VpnTunnelType::Auto;
    std::wstring vpn_add_error_;
    std::wstring vpn_busy_name_;
    bool vpn_busy_connecting_ = false;
    std::wstring vpn_pending_delete_name_;
    std::wstring vpn_pending_delete_pbk_;

    // Network maintenance / reset busy state
    bool net_reset_busy_ = false;

    // Extended native system settings state (strictly on-demand, zero boot footprint)
    os::LockScreenWallpaperInfo lock_screen_info_{};
    bool lock_screen_loaded_ = false;
    bool lock_screen_busy_ = false;
    bool lock_screen_policy_busy_ = false;
    os::MouseSettingsSnapshot mouse_snapshot_{};
    bool mouse_snapshot_loaded_ = false;
    os::AccessibilitySettingsSnapshot accessibility_snapshot_{};
    os::KeyboardAndMouseExtraSnapshot kbd_mouse_extras_{};
    bool accessibility_loaded_ = false;
    os::DateTimeSnapshot datetime_snapshot_{};
    bool datetime_loaded_ = false;
    bool datetime_syncing_ = false;
    os::SystemProxySnapshot proxy_snapshot_{};
    bool proxy_loaded_ = false;
    os::DeviceAboutSnapshot device_about_{};
    bool device_about_loaded_ = false;
    bool device_renaming_ = false;
    struct WallpaperThumbEntry {
        std::wstring path;
        uint32_t px_w = 0;
        uint32_t px_h = 0;
        std::vector<uint8_t> pixels;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        ID2D1DeviceContext* bitmap_dc = nullptr;
        bool failed = false;
    };

    EventBus::ScopedSubscription wallpaper_thumb_sub_;
    EventBus::ScopedSubscription privacy_usage_sub_;
    EventBus::ScopedSubscription privacy_consent_sub_;
    std::wstring about_wp_key_;
    uint64_t about_wp_snap_gen_ = 0;
    ColorRgba about_wp_fallback_color_{ColorRgba::FromHex("#1E1E2E")};
    bool about_wp_is_solid_ = false;
    bool about_wp_loading_ = false;
    uint64_t about_wp_seq_ = 0;
    uint32_t about_wp_px_w_ = 0;
    uint32_t about_wp_px_h_ = 0;
    std::vector<uint8_t> about_wp_pixels_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> about_wp_bitmap_;
    ID2D1DeviceContext* about_wp_bitmap_dc_ = nullptr;

    // Personalization wallpaper & lock screen visual preview + native recent-5 galleries (strictly on-demand, zero boot footprint)
    WallpaperThumbEntry pers_wp_main_{};
    WallpaperThumbEntry pers_wp_portrait_{};
    std::vector<WallpaperThumbEntry> pers_wp_recent_;
    std::wstring pers_wp_state_key_;
    bool pers_wp_main_waiting_shared_ = false;
    bool pers_wp_loading_ = false;
    uint64_t pers_wp_seq_ = 0;

    WallpaperThumbEntry pers_lock_main_{};
    WallpaperThumbEntry pers_lock_secondary_{};
    std::vector<WallpaperThumbEntry> pers_lock_recent_;
    std::wstring pers_lock_state_key_;
    bool pers_lock_loading_ = false;
    uint64_t pers_lock_seq_ = 0;
    os::WindowsActivationSnapshot activation_snapshot_{};
    bool activation_loading_ = false;
    bool product_key_installing_ = false;
    uint64_t activation_query_seq_ = 0;
    os::RadioNetworkSnapshot radio_snapshot_{};
    bool radio_snapshot_loaded_ = false;
    bool holding_radio_full_mode_ = false;
    struct TabRegWatchSlot {
        HKEY key = nullptr;
        HANDLE event = nullptr;
        HANDLE wait_handle = nullptr;
        HWND target_hwnd = nullptr;
        BOOL watch_subtree = TRUE;
        DWORD notify_filter = 0;
    };
    static constexpr size_t kMaxTabRegWatchSlots = 8;
    std::array<TabRegWatchSlot, kMaxTabRegWatchSlots> tab_reg_watches_{};
    bool tab_reg_watch_active_ = false;
    NavTab tab_reg_watch_tab_ = NavTab::Personalization;
    bool color_filtering_watching_parent_ = false;
    bool last_known_mic_muted_ = false;
    bool has_last_known_mic_muted_ = false;
    uint64_t shell_ext_scan_seq_ = 0;
    bool shell_ext_scanning_ = false;
    std::wstring adapter_busy_alias_;
    bool wifi_secret_loading_ = false;
    uint64_t wifi_secret_seq_ = 0;
    std::wstring wifi_secret_busy_profile_;
    os::WifiProfileSecretResult wifi_secret_result_{};
    QrCodeMatrix wifi_qr_matrix_{};
    os::BluetoothSnapshot bluetooth_snapshot_{};
    bool bluetooth_snapshot_loaded_ = false;
    std::wstring bt_confirm_unpair_id_;
    std::wstring bt_expanded_device_id_;
    std::wstring prompt_modal_error_;
    HICON window_icon_big_ = nullptr;
    HICON window_icon_small_ = nullptr;
    HPOWERNOTIFY power_scheme_notify_ = nullptr;
    HPOWERNOTIFY power_personality_notify_ = nullptr;
    HPOWERNOTIFY power_saving_notify_ = nullptr;

    // Microsoft Defender Security tab state (only queried on demand when Defender is present)
    struct DefenderPrefsDraft {
        bool disable_realtime_monitoring = false;
        bool disable_behavior_monitoring = false;
        bool disable_ioav_protection = false;
        bool disable_archive_scanning = false;
        bool disable_removable_drive_scanning = false;
        uint8_t maps_reporting = 0;
        uint8_t submit_samples_consent = 1;
        uint8_t pua_protection = 0;
        uint8_t controlled_folder_access = 0;
        uint8_t network_protection = 0;
        uint8_t scan_avg_cpu_load_factor = 50;
    };
    void UpdateDefenderPrefsDraft(const std::function<void(DefenderPrefsDraft&)>& mutator);

    os::DefenderStatusSnapshot defender_status_{};
    DefenderPrefsDraft defender_prefs_draft_{};
    bool defender_prefs_draft_dirty_ = false;
    os::DefenderAdminSnapshot defender_admin_{};
    bool defender_status_loaded_ = false;
    bool defender_status_loading_ = false;
    bool defender_admin_loading_ = false;
    bool defender_op_busy_ = false;
    bool defender_scan_running_ = false;
    std::wstring defender_busy_label_;
    uint64_t defender_status_seq_ = 0;

    // Privacy permissions state (Location / Microphone / Camera — strictly on-demand)
    os::PrivacyConsentSnapshot privacy_consent_{};
    os::PrivacyUsageSnapshot privacy_usage_{};
    bool privacy_consent_loaded_ = false;
    bool privacy_consent_loading_ = false;
    bool privacy_op_busy_ = false;
    uint64_t privacy_consent_seq_ = 0;

    // Windows Update tab state (strictly on-demand, zero boot footprint)
    os::WindowsUpdatePolicySnapshot wu_policy_{};
    os::WindowsUpdatePolicyBatch wu_policy_draft_{};
    bool wu_policy_draft_dirty_ = false;
    os::WindowsUpdateCatalogSnapshot wu_catalog_{};
    std::vector<os::UninstallableKbItem> wu_uninstallable_;
    std::vector<std::wstring> wu_selected_ids_;
    bool wu_loaded_ = false;
    bool wu_loading_ = false;
    bool wu_scanning_online_ = false;
    bool wu_installing_ = false;
    bool wu_op_busy_ = false;
    bool wu_show_hidden_ = false;
    bool wu_show_history_ = false;
    bool wu_show_uninstall_ = false;
    std::wstring wu_busy_label_;
    os::WindowsUpdateInstallProgress wu_install_progress_{};
    std::shared_ptr<std::atomic<bool>> wu_cancel_token_;
    uint64_t wu_query_seq_ = 0;
    os::UninstallableKbItem wu_pending_uninstall_item_{};

    // In-panel bottom toast notification (avoids spawning desktop-level MiniOSD while Settings is open)
    InlineToastKind inline_toast_kind_ = InlineToastKind::None;
    std::wstring inline_toast_message_;

    std::shared_ptr<SettingsRootWidget> root_widget_;
    VisibilityChangedCallback visibility_changed_cb_;
    UpdateService* update_service_ = nullptr;
    UpdateSnapshot update_snapshot_{};
    os::OcrDownloadSnapshot ocr_download_snapshot_{};
    std::vector<os::GpuAdapterOption> recording_gpu_adapters_;
    bool recording_gpus_loaded_ = false;
    bool recording_gpus_loading_ = false;
    bool recording_sw_hevc_supported_ = false;
    uint64_t recording_gpus_seq_ = 0;

    // Prewarmed lightweight OS state cache metadata (preserved across close/reopen; cleared in Shutdown).
    // Heavy UI/GPU resources (HWND, SwapChain, D2D bitmaps, wallpaper pixels, widget rows) are still
    // torn down immediately on close so idle VRAM/PrivWS stays minimal while tab switches stay instant.
    bool displays_loaded_ = false;
    bool input_snapshot_loaded_ = false;
    bool printers_loaded_ = false;
    bool lock_screen_loading_ = false;
    bool window_icons_loading_ = false;
    bool display_power_loading_ = false;
    bool hardware_loading_ = false;
    bool time_input_loading_ = false;
    bool proxy_loading_ = false;
    bool device_about_loading_ = false;
    bool prewarm_in_flight_ = false;
    uint64_t lock_screen_query_seq_ = 0;
    uint64_t display_power_query_seq_ = 0;
    uint64_t hardware_query_seq_ = 0;
    uint64_t time_input_query_seq_ = 0;
    uint64_t proxy_query_seq_ = 0;
    uint64_t device_about_query_seq_ = 0;
    uint64_t prewarm_seq_ = 0;
    std::chrono::steady_clock::time_point displays_refreshed_at_{};
    std::chrono::steady_clock::time_point system_power_refreshed_at_{};
    std::chrono::steady_clock::time_point hardware_refreshed_at_{};
    std::chrono::steady_clock::time_point lock_screen_refreshed_at_{};
    std::chrono::steady_clock::time_point datetime_refreshed_at_{};
    std::chrono::steady_clock::time_point input_refreshed_at_{};
    std::chrono::steady_clock::time_point proxy_refreshed_at_{};
    std::chrono::steady_clock::time_point device_about_refreshed_at_{};
    std::chrono::steady_clock::time_point recording_gpus_refreshed_at_{};
    std::chrono::steady_clock::time_point storage_overview_refreshed_at_{};
    std::chrono::steady_clock::time_point printers_refreshed_at_{};
    std::chrono::steady_clock::time_point vpn_refreshed_at_{};
    std::chrono::steady_clock::time_point defender_refreshed_at_{};
    std::chrono::steady_clock::time_point privacy_refreshed_at_{};
    std::chrono::steady_clock::time_point wu_refreshed_at_{};
};

} // namespace liteshell::modules
