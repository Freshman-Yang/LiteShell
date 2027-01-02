#pragma once

#include "os/pch.h"
#include "os/services/AudioEndpointService.h"
#include "os/services/BluetoothService.h"
#include "os/services/CastService.h"
#include "os/services/DisplayBrightnessService.h"
#include "os/services/KeepAwakeService.h"
#include "os/services/NightLightService.h"
#include "os/services/RadioNetworkService.h"
#include "os/system/PowerAndSession.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/SliderControl.h"
#include "AccessibilitySubView.h"
#include "AudioOutputSubView.h"
#include "BluetoothSubView.h"
#include "CastSubView.h"
#include "HotspotSubView.h"
#include "KeepAwakeSubView.h"
#include "NightLightSubView.h"
#include "ProjectionSubView.h"
#include "WifiSubView.h"

namespace liteshell::modules {

// ============================================================================
// 3.4.3 Quick Settings Flyout Window (Dual-Style Modern Control Center)
// - Supports live switching between two cohesive layouts (configured in [flyouts]):
//   * "bento" (Modern Bento Soft Modules, 384 DIP wide):
//     1. Top Connectivity Cards: WLAN + Bluetooth (R=14 soft cards + 40x40 circle toggles)
//     2. 4-Column Soft Modular Tiles: 78x52 (R=12) pure-icon cards + external labels below
//     3. Standalone Elevated Capsule Sliders: 38 DIP full-pill Brightness & Volume capsules (no wrapper box)
//     4. Minimalist Floating Footer: Auto-width Pill Battery %, Circular Mic Mute, Dark/Light Theme, Settings (no divider)
//   * "win11" (Native Win11 Fluent Grid, 360 DIP wide):
//     1. 3-Column Fluent Split-Capsule Grid: 48 DIP dual-zone pills + external centered labels
//     2. Hairline Divider + Aligned Thin-Track Sliders (equal-length tracks + drag value bubble)
//     3. Recessed 48 DIP Win11 Footer Tray: Battery %, Audio Mixer, Mic Mute, Theme, Settings
// - Both styles share 8 inline sub-views, hardware unsupported item auto-hiding, and tile drag-reorder.
// ============================================================================

enum class QuickSettingsSubView : uint8_t {
    Main        = 0,
    Wifi        = 1,
    Bluetooth   = 2,
    AudioOutput = 3,
    Projection  = 4,
    Hotspot     = 5,
    Cast        = 6,
    NightLight  = 7,
    KeepAwake   = 8,
    Accessibility = 9,
};

class QuickSettingsWindow : public Win32Window {
public:
    using VisibilityChangedCallback = std::function<void(bool visible, HMONITOR monitor)>;

    inline static constexpr float kBentoFlyoutWidthDip = 384.0f;
    inline static constexpr float kWin11FlyoutWidthDip = 360.0f;
    inline static constexpr float kFlyoutWidthDip = kBentoFlyoutWidthDip;
    inline static constexpr float kMainCardHeightDip = 418.0f;
    inline static constexpr float kScreenEdgeMarginDip = 12.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f; // Matches DWM DWMWCP_ROUND hardware clip 1:1

    QuickSettingsWindow();
    ~QuickSettingsWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    // Ensures widget tree & sub-views are constructed
    void EnsureWidgetTreeBuilt();

    void ShowFlyout(
        HMONITOR target_monitor,
        bool from_keyboard = false,
        QuickSettingsSubView initial_view = QuickSettingsSubView::Main);
    void HideFlyout(bool notify_bus = true, bool hide_without_activate = false);
    void ToggleFlyout(
        HMONITOR target_monitor,
        const RECT& anchor_btn_rect,
        bool from_keyboard,
        QuickSettingsSubView target_view = QuickSettingsSubView::Main);

    [[nodiscard]] bool IsFlyoutVisible() const noexcept { return is_flyout_visible_; }
    [[nodiscard]] HMONITOR GetActiveMonitor() const noexcept { return active_monitor_; }
    [[nodiscard]] uint64_t GetLastDeactivateTickMs() const noexcept { return last_deactivate_tick_ms_; }
    [[nodiscard]] PointI GetLastDeactivateCursorPt() const noexcept { return last_deactivate_cursor_pt_; }

    [[nodiscard]] bool IsUserDraggingVolumeSlider() const noexcept;
    [[nodiscard]] bool IsUserDraggingBrightnessSlider() const noexcept;

    // Real-time service state update entry points (invoked on Main UI Thread)
    void OnRadioNetworkStateChanged(const RadioNetworkSnapshot& snapshot);
    void OnBluetoothStateChanged(const BluetoothSnapshot& snapshot);
    void OnAudioStateChanged(const AudioEndpointSnapshot& snapshot);
    void OnAudioDevicesChanged(const std::vector<AudioDeviceInfo>& devices);
    void OnAudioAppSessionsChanged(const std::vector<AudioAppSessionInfo>& sessions);
    void OnAudioPeakMetersChanged(const AudioPeakMeterSnapshot& peaks);
    void OnBrightnessStateChanged(const DisplayBrightnessSnapshot& snapshot);
    void OnNightLightStateChanged(const NightLightSnapshot& snapshot);
    void OnKeepAwakeStateChanged(const KeepAwakeSnapshot& snapshot);
    void OnCastStateChanged(const CastSnapshot& snapshot);

    void RefreshPowerAndRotationStates();
    void OnConfigReloaded();
    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void OnExternalPowerSaverStateChanged();
    void RepositionOnActiveMonitor();
    void TrimResources();

    void SetVisibilityChangedCallback(VisibilityChangedCallback callback) {
        visibility_changed_cb_ = std::move(callback);
    }

    // Inline Sub-View navigation (Main <-> 8 Sub-Views)
    void SwitchToSubView(QuickSettingsSubView target_view, bool animate = true);
    [[nodiscard]] QuickSettingsSubView GetActiveSubView() const noexcept { return active_subview_; }
    void SwitchToAudioOutputSubView(bool show_subview, bool animate = true);

    [[nodiscard]] const BluetoothSubView* GetBluetoothSubView() const noexcept { return bluetooth_subview_.get(); }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    enum class SmallTileId : uint8_t {
        Wlan = 0,
        Bluetooth = 1,
        Hotspot = 2,
        Airplane = 3,
        NightLight = 4,
        KeepAwake = 5,
        Project = 6,
        Cast = 7,
        EnergySaver = 8,
        RotationLock = 9,
        Accessibility = 10,
    };

    struct MainLayoutMetrics {
        QuickSettingsLayoutStyle style = QuickSettingsLayoutStyle::Bento;
        float flyout_w = kBentoFlyoutWidthDip;
        float outer_pad = 16.0f;
        bool show_wlan = false;
        bool show_bt = false;
        bool show_brightness = false;
        std::vector<SmallTileId> visible_tiles;
        float conn_row_h = 0.0f;
        float tiles_top_in_board = 0.0f;
        float tiles_grid_h = 0.0f;
        float board_h = 0.0f;
        float divider_y = 0.0f;
        float sliders_card_top = 0.0f;
        float sliders_card_h = 0.0f;
        float sliders_top = 0.0f;
        float sliders_h = 0.0f;
        float footer_tray_top = 0.0f;
        float footer_top = 0.0f;
        float main_content_h = 0.0f;
    };

    class QuickSettingsRootWidget;
    class MainControlsContainerWidget;
    class BentoBoardWidget;
    friend class QuickSettingsRootWidget;
    friend class MainControlsContainerWidget;
    friend class BentoBoardWidget;

    bool EnsureWindowAndSurface();
    void BuildWidgetTree();
    void LoadSmallTileOrderFromConfig();
    void ApplyLayoutStyleToControls();
    [[nodiscard]] float GetEffectiveFlyoutWidthDip() const noexcept;
    void PersistSmallTileOrder();
    [[nodiscard]] MainLayoutMetrics ComputeMainLayoutMetrics() const;
    [[nodiscard]] float ComputeDesiredCardHeightDip(HMONITOR monitor_override = nullptr) const;
    void RepositionOnActiveMonitorImpl(bool render_if_visible, uint32_t dpi_override = 0);
    void SyncDynamicLayoutAndHeight(bool render_if_visible = true);
    void StartOutsideWatchTimer() noexcept;
    void StopOutsideWatchTimer() noexcept;
    void ArmOneShotCrossPageTimer(uint32_t delay_ms) noexcept;
    void SetTextInputActive(bool active) noexcept;
    void EnsureNoActivateStyleRestored() noexcept;
    void RestorePreviousForegroundIfOwned() noexcept;
    [[nodiscard]] bool IsModalInteractionLocked() const noexcept;
    [[nodiscard]] Widget* GetSubViewWidget(QuickSettingsSubView view) const noexcept;
    void NotifySubViewShown(QuickSettingsSubView view);
    void NotifySubViewHidden(QuickSettingsSubView view);
    void SyncAudioPeakMeteringState() noexcept;
    void UpdateTileLabelsAndStates(bool animate);
    void ToggleBatterySaverAsync();
    void ToggleRotationLock();
    void ToggleSystemDarkLightTheme();

    [[nodiscard]] RectI ComputeMainCardBoundsPx(
        HMONITOR target_monitor,
        uint32_t& out_dpi,
        uint32_t dpi_override = 0) const noexcept;
    [[nodiscard]] static FluentIconGlyph SelectVolumeGlyph(int32_t volume_percent, bool is_muted, bool has_endpoint) noexcept;

    ShellHostContext ctx_{};
    std::shared_ptr<std::atomic<bool>> alive_token_;
    SwapChainSurface surface_;
    WidgetHost widget_host_;

    bool is_flyout_visible_ = false;
    bool is_opening_ = false;
    bool is_repositioning_ = false;
    bool holding_radio_full_mode_ = false;
    bool backdrop_active_ = false;
    bool text_input_active_ = false;
    bool in_focus_mode_transition_ = false;
    bool pending_restore_foreground_ = false;
    QuickSettingsSubView active_subview_ = QuickSettingsSubView::Main;
    float corner_radius_dip_ = kCornerRadiusDip;
    HMONITOR active_monitor_ = nullptr;
    HWND previous_foreground_hwnd_ = nullptr;
    HWND observed_foreground_hwnd_ = nullptr;
    RectI target_main_bounds_px_{};

    RECT last_anchor_button_rect_{};
    uint64_t last_open_tick_ms_ = 0;
    uint64_t last_deactivate_tick_ms_ = 0;
    PointI last_deactivate_cursor_pt_{0, 0};
    HMONITOR last_deactivate_monitor_ = nullptr;
    bool outside_watch_timer_active_ = false;
    bool outside_watch_mouse_was_down_ = false;
    bool cross_page_timer_active_ = false;
    uint64_t last_user_volume_tick_ms_ = 0;
    uint64_t last_user_brightness_tick_ms_ = 0;

    // Cached hardware & service snapshots
    RadioNetworkSnapshot radio_snapshot_{};
    BluetoothSnapshot bluetooth_snapshot_{};
    AudioEndpointSnapshot audio_snapshot_{};
    DisplayBrightnessSnapshot brightness_snapshot_{};
    NightLightSnapshot night_light_snapshot_{};
    KeepAwakeSnapshot keep_awake_snapshot_{};
    CastSnapshot cast_snapshot_{};

    // Power, Rotation & Projection states
    os::BatteryStatusSnapshot battery_snapshot_{};
    bool has_battery_ = false;
    bool is_on_dc_battery_ = false;
    bool is_charging_ = false;
    bool battery_saver_active_ = false;
    int32_t battery_percent_ = 100;
    std::atomic<uint64_t> power_saver_display_switch_until_ms_{0};

    bool rotation_hw_supported_ = false;
    bool rotation_can_toggle_ = false;
    bool rotation_locked_ = false;
    bool accessibility_any_available_ = true;
    ProjectionTopologyMode current_projection_mode_ = ProjectionTopologyMode::Internal;
    std::vector<SmallTileId> small_tile_order_{
        SmallTileId::Wlan,
        SmallTileId::Bluetooth,
        SmallTileId::Hotspot,
        SmallTileId::Airplane,
        SmallTileId::NightLight,
        SmallTileId::KeepAwake,
        SmallTileId::Project,
        SmallTileId::Cast,
        SmallTileId::EnergySaver,
        SmallTileId::RotationLock,
        SmallTileId::Accessibility,
    };
    QuickSettingsLayoutStyle layout_style_ = QuickSettingsLayoutStyle::Win11;
    float last_window_width_dip_ = 0.0f;
    float last_window_height_dip_ = 0.0f;
    bool suppress_sync_paint_ = false;

    // UI Tree Components (Main Card Window)
    std::shared_ptr<QuickSettingsRootWidget> root_widget_;
    std::shared_ptr<MainControlsContainerWidget> main_controls_container_;
    std::shared_ptr<WifiSubView> wifi_subview_;
    std::shared_ptr<BluetoothSubView> bluetooth_subview_;
    std::shared_ptr<HotspotSubView> hotspot_subview_;
    std::shared_ptr<AudioOutputSubView> audio_subview_;
    std::shared_ptr<ProjectionSubView> projection_subview_;
    std::shared_ptr<CastSubView> cast_subview_;
    std::shared_ptr<NightLightSubView> night_light_subview_;
    std::shared_ptr<KeepAwakeSubView> keep_awake_subview_;
    std::shared_ptr<AccessibilitySubView> accessibility_subview_;

    // Dual-Style Tile Board (Bento Modular Cards / Win11 3-Column Split Capsules)
    std::shared_ptr<BentoBoardWidget> bento_board_;

    // Brightness & Master Volume Sliders (Capsule in Bento / Thin-Track Standard in Win11)
    std::shared_ptr<SliderControl> brightness_slider_;
    std::shared_ptr<SliderControl> volume_slider_;

    // Bottom Utility Footer Controls
    std::shared_ptr<ButtonControl> battery_footer_btn_;
    std::shared_ptr<ButtonControl> audio_output_btn_;
    std::shared_ptr<ButtonControl> mic_mute_btn_;
    std::shared_ptr<ButtonControl> theme_toggle_btn_;
    std::shared_ptr<ButtonControl> settings_btn_;

    VisibilityChangedCallback visibility_changed_cb_;
};

} // namespace liteshell::modules
