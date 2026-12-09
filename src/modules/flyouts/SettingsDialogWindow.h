#pragma once

#include "os/pch.h"
#include "os/services/DefenderSecurityService.h"
#include "os/services/GpuEncoderDiscovery.h"
#include "os/services/InputSettingsService.h"
#include "os/services/OcrModelManager.h"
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
#include "ui/Widget.h"
#include "UpdateService.h"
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
        Launcher = 2,
        Display = 3,
        Security = 4,
        WindowsUpdate = 5,
        System = 6,
        Count = 7,
    };

    inline static constexpr float kSettingsWidthDip = 720.0f;
    inline static constexpr float kSettingsHeightDip = 508.0f;
    inline static constexpr float kMinSettingsWidthDip = 560.0f;
    inline static constexpr float kMinSettingsHeightDip = 380.0f;

    inline static constexpr float kUninstallWidthDip = 420.0f;
    inline static constexpr float kUninstallHeightDip = 228.0f;

    inline static constexpr float kWorkAreaMarginDip = 24.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f;

    SettingsDialogWindow();
    ~SettingsDialogWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowSettings(
        HMONITOR preferred_monitor = nullptr,
        std::optional<NavTab> target_tab = std::nullopt,
        bool scroll_to_bottom = false);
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
    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void OnDisplayTopologyChanged();
    void RepositionOnActiveMonitor();
    void TrimResources();

    void SetVisibilityChangedCallback(VisibilityChangedCallback callback) {
        visibility_changed_cb_ = std::move(callback);
    }

    void SetUpdateService(UpdateService* update_service) noexcept;
    void OnUpdateStateChanged(const UpdateSnapshot& snapshot);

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
        RestoreDefaultsConfirm,
        ResolutionRevertConfirm,
        UpdateDeployConfirm,
        WuUninstallConfirm,
        WuRebootConfirm,
        WuShutdownConfirm,
        WuActiveHoursPicker,
        ColorPicker,
    };

    enum class ColorPickerTarget : uint8_t {
        AccentColor = 0,
        SolidWallpaper = 1,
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
        bool scroll_to_bottom = false);
    bool EnsureWindowAndSurface(const RectI& initial_bounds_px, uint32_t initial_dpi);
    void ReleaseIdleWindowAndWidgets() noexcept;
    void ScheduleIdleTeardown() noexcept;

    [[nodiscard]] HMONITOR ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept;
    [[nodiscard]] RectI ComputeCenteredBounds(
        HMONITOR target_monitor,
        DialogMode mode,
        uint32_t& out_dpi) const noexcept;
    void ApplyWindowGeometryForCurrentState();

    // Display & hardware queries & live mode switching
    void RefreshDisplaySnapshots();
    void RefreshHardwareSnapshots();
    void RefreshPrintersAsync();
    void RefreshSystemAndPowerSnapshots();
    void RefreshInputSnapshot();
    const std::vector<os::InputLanguageCatalogGroup>& EnsureInputCatalogLoaded();
    void RefreshDefenderStatusAsync();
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
    void DismissSecurityHealthAlertAsync(os::SecurityHealthPillar pillar, uint32_t status_code);
    void LaunchWindowsFirewallCpl();

    // Windows Update tab async operations & modal confirmations
    void RefreshWindowsUpdateSnapshotAsync(bool online_scan = false);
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
    void ArmDisplayRevertConfirmation(std::wstring dev_name, const DEVMODEW& prev_dm);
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
    void BrowseWallpaperPath(bool is_portrait);
    void BrowseAndAddCustomScanFolder();
    void BrowseScreenCaptureSaveDir(bool is_record);
    void OpenConfigFolderInFileManager();
    void OpenLogsFolderInFileManager();
    void ClearLogsAndDumpsWithToast();
    void ExecuteConfirmedRestoreDefaults();
    void RequestHostRestart();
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
    bool is_opening_ = false;
    bool is_dragging_window_ = false;
    bool user_dragged_position_ = false;
    bool in_paint_ = false;
    bool backdrop_active_ = false;
    bool browse_modal_open_ = false;
    bool used_shell_file_dialog_ = false;
    OverlayModalKind active_modal_ = OverlayModalKind::None;
    ColorPickerTarget color_picker_target_ = ColorPickerTarget::AccentColor;
    bool keep_user_config_ = false;
    bool uninstall_launched_ = false;

    bool has_pending_resolution_revert_ = false;
    int32_t resolution_revert_seconds_ = 15;
    std::wstring revert_display_device_;
    DEVMODEW revert_display_devmode_{};

    POINT drag_start_cursor_screen_{0, 0};
    RectI drag_start_window_bounds_{};

    float corner_radius_dip_ = kCornerRadiusDip;
    uint64_t lifecycle_seq_ = 0;
    uint64_t pending_teardown_seq_ = 0;
    HMONITOR active_monitor_ = nullptr;
    RectI target_bounds_px_{};

    std::vector<DisplayAdapterSnapshot> displays_;
    size_t selected_display_index_ = 0;
    os::TouchpadSettingsSnapshot touchpad_snapshot_{};
    os::PrintersSnapshot printers_snapshot_{};
    bool hardware_loaded_ = false;
    bool printers_loading_ = false;
    uint64_t printers_query_seq_ = 0;
    os::PowerSettingsSnapshot power_snapshot_{};
    os::InputSettingsSnapshot input_snapshot_{};
    std::vector<os::InputLanguageCatalogGroup> input_catalog_;
    bool input_catalog_loaded_ = false;
    bool system_power_snapshots_loaded_ = false;

    // Microsoft Defender Security tab state (only queried on demand when Defender is present)
    os::DefenderStatusSnapshot defender_status_{};
    os::DefenderAdminSnapshot defender_admin_{};
    bool defender_status_loaded_ = false;
    bool defender_status_loading_ = false;
    bool defender_admin_loading_ = false;
    bool defender_op_busy_ = false;
    bool defender_scan_running_ = false;
    std::wstring defender_busy_label_;
    uint64_t defender_status_seq_ = 0;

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
};

} // namespace liteshell::modules
