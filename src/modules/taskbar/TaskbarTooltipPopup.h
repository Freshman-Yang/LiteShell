#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"

namespace liteshell::modules::taskbar {

struct TaskbarHoverTooltipTarget {
    std::wstring text;
    RectI anchor_screen_rect{};
    HMONITOR monitor = nullptr;

    [[nodiscard]] bool IsValid() const noexcept {
        return !text.empty() && !anchor_screen_rect.IsEmpty();
    }
};

// ============================================================================
// TaskbarTooltipPopup: Shared Top-Level Non-Activating Frosted-Glass Tooltip
// Positioned 8 DIP above hovered taskbar / overflow elements with 8 DIP
// rounded corners and smooth EaseOutCubic fade-in so tooltips never clip
// inside TaskbarWindow's 48 DIP swapchain.
// ============================================================================

class TaskbarTooltipPopup : public os::Win32Window {
public:
    inline static constexpr float kCornerRadiusDip = 8.0f;
    inline static constexpr float kGapAboveAnchorDip = 8.0f;
    inline static constexpr float kPadXDip = 10.0f;
    inline static constexpr float kPadYDip = 6.0f;
    inline static constexpr float kMaxWidthDip = 340.0f;
    inline static constexpr uint32_t kShowDelayMs = 300;
    inline static constexpr uint32_t kHotSwitchDelayMs = 150;
    inline static constexpr float kFadeInDurationMs = 130.0f;

    TaskbarTooltipPopup();
    ~TaskbarTooltipPopup() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    // Updates or arms the above-taskbar tooltip for the hovered element.
    // Pass empty target ({}) to dismiss immediately.
    void UpdateHoverTarget(const TaskbarHoverTooltipTarget& target);

    // Immediately refreshes displayed text if already showing at the same anchor (e.g. volume wheel).
    void RefreshTextIfVisible(std::wstring new_text);

    void DismissImmediately() noexcept;
    void SuppressAtCurrentCursor() noexcept;
    [[nodiscard]] bool IsPopupVisible() const noexcept { return is_visible_ && IsVisible(); }

    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    bool EnsureWindowAndSurface();
    void ShowResolvedTooltipNow();
    void MeasureAndPositionPopup();
    void PaintTooltipFrame();
    void TickFadeAnimation();

    ShellHostContext ctx_{};
    core::SwapChainSurface surface_;

    TaskbarHoverTooltipTarget current_target_{};
    RectI suppressed_anchor_rect_{};
    bool suppress_next_hover_at_cursor_ = false;
    PointI suppress_cursor_pt_{-32000, -32000};
    bool is_pending_ = false;
    bool is_visible_ = false;
    bool is_applying_geometry_ = false;
    bool backdrop_active_ = false;
    float opacity_ = 0.0f;
    int32_t last_painted_alpha_byte_ = -1;
    uint64_t fade_start_tick_ms_ = 0;

    EventBus::ScopedSubscription dismiss_all_sub_;
    EventBus::ScopedSubscription flyout_vis_sub_;
};

} // namespace liteshell::modules::taskbar
