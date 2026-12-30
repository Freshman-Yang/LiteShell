#pragma once

#include "os/pch.h"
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
#include "shell_view/OpenWithManager.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"

namespace liteshell::modules {

// ============================================================================
// Modern Win11-Style D2D "Open With" ("打开方式") Dialog Window
// - Centered on active monitor work area (~420 x 500 DIP, 8 DIP rounded corners)
// - Dynamic localized header for typed extensions vs extensionless filenames
// - Scrollable candidate app list + final "Choose an app on your PC" row
// - Bottom action bar: Left "Always" ("总是"), Right "Just once" ("仅一次")
// ============================================================================

class OpenWithDialogWindow : public Win32Window {
public:
    using VisibilityChangedCallback = std::function<void(bool visible, HMONITOR monitor)>;

    inline static constexpr float kDialogWidthDip = 420.0f;
    inline static constexpr float kDialogHeightDip = 500.0f;
    inline static constexpr float kMinDialogWidthDip = 320.0f;
    inline static constexpr float kMinDialogHeightDip = 300.0f;
    inline static constexpr float kWorkAreaMarginDip = 24.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f;

    OpenWithDialogWindow();
    ~OpenWithDialogWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowForFile(const std::wstring& file_path, HMONITOR preferred_monitor = nullptr);
    void HideFlyout(
        bool notify_bus = true,
        bool preserve_foreground_for_launch = false,
        bool hide_without_activate = false);

    [[nodiscard]] bool IsFlyoutVisible() const noexcept { return is_flyout_visible_; }
    [[nodiscard]] bool IsBrowseModalOpen() const noexcept { return browse_modal_open_; }
    [[nodiscard]] HMONITOR GetActiveMonitor() const noexcept { return active_monitor_; }

    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void RepositionOnActiveMonitor();
    void TrimResources();

    void SetVisibilityChangedCallback(VisibilityChangedCallback callback) {
        visibility_changed_cb_ = std::move(callback);
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    class OpenWithCardWidget;
    friend class OpenWithCardWidget;

    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    bool EnsureWindowAndSurface(const RectI& initial_bounds_px, uint32_t initial_dpi);
    void ReleaseIdleWindowAndWidgets() noexcept;
    void BuildWidgetTree();
    [[nodiscard]] bool IsEnglishUi() const noexcept;
    [[nodiscard]] std::wstring BuildHeaderTitleText() const;
    void UpdateLocalizedStrings();
    void UpdateControlsState();
    void RebuildAppIconsForCurrentDpi();

    void ApplyWindowGeometryForCurrentState();
    [[nodiscard]] HMONITOR ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept;
    [[nodiscard]] RectI ComputeCenteredDialogBounds(
        HMONITOR target_monitor,
        uint32_t& out_dpi) const noexcept;
    [[nodiscard]] static uint32_t ComputeIconPixelSize(uint32_t dpi) noexcept;

    void ArmActivityWatchTimer() noexcept;
    void DisarmActivityWatchTimer() noexcept;

    void SelectRowIndex(int32_t index, bool ensure_visible);
    void NavigateSelectionByDelta(int32_t delta);
    void ExecuteSelectedApp(bool set_always);
    void OnBrowsePcClicked();
    void ApplyBrowsedExecutablePath(const std::wstring& chosen_path);

    ShellHostContext ctx_{};
    SwapChainSurface surface_;
    WidgetHost widget_host_;
    std::shared_ptr<AsyncLifetime> alive_token_;

    bool is_flyout_visible_ = false;
    bool is_opening_ = false;
    bool is_applying_geometry_ = false;
    bool is_dragging_window_ = false;
    bool user_dragged_position_ = false;
    bool in_paint_ = false;
    bool outside_mouse_was_down_ = false;
    bool backdrop_active_ = false;
    bool browse_modal_open_ = false;
    bool watch_timer_armed_ = false;

    float corner_radius_dip_ = kCornerRadiusDip;
    uint64_t last_open_tick_ms_ = 0;
    uint64_t lifecycle_seq_ = 0;
    uint64_t pending_teardown_seq_ = 0;
    HMONITOR active_monitor_ = nullptr;
    RectI target_bounds_px_{};

    std::wstring file_path_;
    std::wstring ext_lower_;
    std::wstring header_title_text_;
    std::vector<shell_view::OpenWithAppEntry> apps_;
    int32_t selected_index_ = -1;

    std::shared_ptr<OpenWithCardWidget> root_widget_;
    std::shared_ptr<ui::ButtonControl> always_btn_;
    std::shared_ptr<ui::ButtonControl> just_once_btn_;

    VisibilityChangedCallback visibility_changed_cb_;
};

} // namespace liteshell::modules
