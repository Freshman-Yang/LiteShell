#pragma once

#include "os/pch.h"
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

namespace liteshell::modules {

// ============================================================================
// 3.4.4 Bottom Non-Activating Click-Through Mini OSD Capsule Overlay Window
// - WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST (Height 40 DIP, Radius 20 DIP)
// - Positioned horizontally centered at the bottom of the active monitor
//   (24 DIP above the expanded taskbar top edge)
// - Mode A (Numeric): [Segoe Fluent Dynamic Icon] + [Smoothly Interpolated Bar] + [0~100]
//   (1500ms auto-hide timer reset on continuous key press)
// - Mode B (ToastSuccess / ToastWarning / ToastError): [Status Icon] + [Single-Line Message]
//   (auto-hide for screenshot feedback, TOML config syntax errors, USB busy process hints, etc.)
// ============================================================================

class MiniOsdOverlayWindow : public Win32Window {
public:
    inline static constexpr float kPillHeightDip = 40.0f;
    inline static constexpr float kPillCornerRadiusDip = 20.0f;
    inline static constexpr float kNumericPillWidthDip = 220.0f;
    inline static constexpr float kToastMinWidthDip = 120.0f;
    inline static constexpr float kToastMaxWidthDip = 540.0f;
    inline static constexpr float kBottomAboveTaskbarGapDip = 24.0f;

    MiniOsdOverlayWindow();
    ~MiniOsdOverlayWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowOsd(const ShowMiniOsdEvent& event);
    void HideImmediate() noexcept;

    [[nodiscard]] bool IsOsdVisible() const noexcept { return is_osd_visible_; }

    void SetDefaultTimeouts(uint32_t numeric_timeout_ms, uint32_t toast_timeout_ms) noexcept {
        default_numeric_timeout_ms_ = (std::max)(300u, numeric_timeout_ms);
        default_toast_timeout_ms_ = (std::max)(500u, toast_timeout_ms);
    }

    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void RepositionOnActiveMonitor(uint32_t dpi_override = 0);
    void TrimResources();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class OsdPillWidget;
    friend class OsdPillWidget;

    bool EnsureWindowAndSurface();
    void StartFadeOutAndDismiss();
    void ArmAutoHideTimer(uint32_t duration_ms) noexcept;
    void DisarmAutoHideTimer() noexcept;
    void ArmVSyncTimerIfNeeded() noexcept;
    void DisarmVSyncTimer() noexcept;

    [[nodiscard]] float ComputeDesiredPillWidthDip() const noexcept;
    [[nodiscard]] HMONITOR ResolveActiveMonitor() const noexcept;
    [[nodiscard]] RectI ComputePillBoundsPx(
        HMONITOR target_monitor,
        float pill_width_dip,
        uint32_t& out_dpi,
        uint32_t dpi_override = 0) const noexcept;
    [[nodiscard]] FluentIconGlyph ResolveCurrentGlyph() const noexcept;

    ShellHostContext ctx_{};
    SwapChainSurface surface_;
    WidgetHost widget_host_;
    std::shared_ptr<OsdPillWidget> pill_widget_;

    bool is_osd_visible_ = false;
    bool is_fading_out_ = false;
    bool is_applying_geometry_ = false;
    bool backdrop_active_ = false;
    float corner_radius_dip_ = 8.0f;
    bool auto_hide_timer_armed_ = false;
    bool vsync_timer_armed_ = false;
    HMONITOR active_monitor_ = nullptr;

    uint32_t default_numeric_timeout_ms_ = 1500;
    uint32_t default_toast_timeout_ms_ = 3000;

    MiniOsdKind current_kind_ = MiniOsdKind::Volume;
    int32_t target_value_percent_ = 50;
    float displayed_value_percent_ = 50.0f;
    std::wstring message_text_;
};

} // namespace liteshell::modules
