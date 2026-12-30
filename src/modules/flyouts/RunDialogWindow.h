#pragma once

#include "os/pch.h"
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
#include "shell_view/DesktopNamespaceModel.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"

namespace liteshell::modules {

// ============================================================================
// Lightweight Modern D2D Run Dialog Window (Win+R)
// - Anchored to bottom-left of active monitor work area (420 x 138 DIP collapsed)
// - Upward-expanding RunMRU history list (up to 6 visible rows, 30 DIP/row)
// - Bidirectional HKCU\...\Explorer\RunMRU sync + single-entry deletion
// - Non-intrusive inline prediction (MRU -> shell: -> async filesystem prefix)
// - Explorer-free folder/namespace routing via RequestNavigateAndSelectEvent
// ============================================================================

class RunDialogWindow : public Win32Window {
public:
    using VisibilityChangedCallback = std::function<void(bool visible, HMONITOR monitor)>;

    inline static constexpr float kFlyoutWidthDip = 400.0f;
    inline static constexpr float kCollapsedHeightDip = 126.0f;
    inline static constexpr float kHistoryItemHeightDip = 30.0f;
    inline static constexpr size_t kMaxVisibleHistoryItems = 6;
    inline static constexpr float kLeftEdgeMarginDip = 24.0f;
    inline static constexpr float kBottomTaskbarGapDip = 20.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f;

    RunDialogWindow();
    ~RunDialogWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowFlyout(HMONITOR target_monitor, bool from_keyboard = false);
    void HideFlyout(
        bool notify_bus = true,
        bool preserve_foreground_for_launch = false,
        bool hide_without_activate = false,
        bool restore_previous_focus = false);
    void ToggleFlyout(HMONITOR target_monitor, const RECT& anchor_btn_rect, bool from_keyboard);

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
    class RunCardWidget;
    friend class RunCardWidget;

    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    bool EnsureWindowAndSurface(const RectI& initial_bounds_px, uint32_t initial_dpi);
    void ReleaseIdleWindowAndWidgets() noexcept;
    void BuildWidgetTree();
    void UpdateLocalizedStrings();
    void UpdateControlsState();
    void SyncAdminModifierState() noexcept;
    void ArmModifierPollTimer() noexcept;
    void DisarmModifierPollTimer() noexcept;

    void SetHistoryExpanded(bool expanded);
    void ApplyWindowGeometryForCurrentState();
    [[nodiscard]] HMONITOR ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept;
    [[nodiscard]] float GetCurrentFlyoutHeightDip() const noexcept;
    [[nodiscard]] RectI ComputeFlyoutBoundsForHeightDip(
        HMONITOR target_monitor,
        float desired_height_dip,
        uint32_t& out_dpi) const noexcept;
    [[nodiscard]] RectI ComputeDraggedFlyoutBoundsForHeightDip(
        float desired_height_dip,
        uint32_t& out_dpi) const noexcept;

    // Registry RunMRU read/write/delete & arrow cycling
    void LoadMruFromRegistry();
    void RecordMruEntry(std::wstring_view raw_trimmed_command);
    void DeleteMruEntry(size_t index);
    void NavigateMruByArrow(int32_t delta);
    void SelectHistoryItem(size_t index);

    // Lightweight inline autocomplete prediction
    void UpdateAutocompletePrediction(const std::wstring& text);
    bool AcceptPredictionSuffixIfPresent();

    // Command routing & async execution
    void ExecuteCurrentInput(bool run_as_admin);
    void NavigateInLiteShell(std::wstring_view raw_cmd, std::wstring folder_or_virtual_path);
    void OnLaunchCompleted(
        const Result<os::LaunchOutcome>& res,
        const std::wstring& raw_cmd,
        const std::wstring& display_target);
    void OnBrowseClicked();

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
    bool history_expanded_ = false;
    bool admin_mod_active_ = false;
    bool modifier_timer_armed_ = false;
    bool browse_modal_open_ = false;
    bool suppress_text_changed_ = false;

    float corner_radius_dip_ = kCornerRadiusDip;
    uint32_t toast_timeout_ms_ = 3000;
    uint64_t last_open_tick_ms_ = 0;
    uint64_t lifecycle_seq_ = 0;
    uint64_t pending_teardown_seq_ = 0;
    HMONITOR active_monitor_ = nullptr;
    HWND previous_foreground_hwnd_ = nullptr;
    RectI target_bounds_px_{};

    std::vector<std::wstring> mru_items_;
    int32_t mru_nav_index_ = -1;
    uint64_t autocomplete_seq_ = 0;

    std::shared_ptr<RunCardWidget> root_widget_;
    std::shared_ptr<ui::ButtonControl> history_toggle_btn_;
    std::shared_ptr<ui::InlineEditBox> edit_box_;
    std::shared_ptr<ui::ButtonControl> browse_btn_;
    std::shared_ptr<ui::ButtonControl> ok_btn_;
    std::shared_ptr<ui::ButtonControl> cancel_btn_;

    VisibilityChangedCallback visibility_changed_cb_;
};

} // namespace liteshell::modules
