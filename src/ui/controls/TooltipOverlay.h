#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

// ============================================================================
// 4.1.3 TooltipOverlay: Shared Lightweight Hover Tooltip Overlay
// ============================================================================

class TooltipOverlay {
public:
    inline static constexpr float kDefaultShowDelayMs = 450.0f;
    inline static constexpr float kFadeInDurationMs = 0.0f;
    inline static constexpr float kMaxWidthDip = 320.0f;
    inline static constexpr float kMaxTextHeightDip = 120.0f;
    inline static constexpr float kCornerRadiusDip = 8.0f;
    inline static constexpr float kCursorOffsetYDip = 20.0f;

    TooltipOverlay();
    ~TooltipOverlay() = default;

    TooltipOverlay(const TooltipOverlay&) = delete;
    TooltipOverlay& operator=(const TooltipOverlay&) = delete;

    void SetShowDelayMs(float delay_ms) noexcept { show_delay_ms_ = (std::max)(0.0f, delay_ms); }
    [[nodiscard]] float GetShowDelayMs() const noexcept { return show_delay_ms_; }

    // Called by WidgetHost on mouse move / hover target change.
    void UpdateHoverTarget(
        Widget* target_widget,
        std::wstring text,
        PointF cursor_window_pos_dip);

    // Immediately hides any visible or pending tooltip (e.g., on mouse button down, wheel, or leave).
    void Dismiss() noexcept;

    // Hides any visible/pending tooltip and suppresses re-arming on the same (widget, text)
    // until the cursor leaves this target (empty tooltip, different target, or mouse leave).
    void SuppressTarget(Widget* target_widget, std::wstring text) noexcept;
    void ClearSuppression() noexcept;

    [[nodiscard]] Widget* GetTargetWidget() const noexcept { return target_widget_; }
    [[nodiscard]] Widget* GetSuppressedWidget() const noexcept { return suppressed_widget_; }

    // Advances hover delay timer and fade-in opacity. Returns true if visual state changed.
    bool Tick(float delta_ms, const SizeF& host_window_size_dip, BrushAndFontCache* brushes);

    [[nodiscard]] bool IsVisible() const noexcept {
        return visible_ && opacity_ > 0.01f && !text_.empty();
    }

    [[nodiscard]] bool HasPendingTimer() const noexcept {
        return pending_ && !visible_ && !text_.empty();
    }

    // Returns true ONLY while waiting on show delay or actively fading in (opacity < 1.0).
    // Once fully visible and stationary (opacity == 1.0), returns false for zero idle wakeups.
    [[nodiscard]] bool IsAnimating() const noexcept {
        return !text_.empty() && (pending_ || (visible_ && opacity_ < 0.999f));
    }

    [[nodiscard]] const RectF& GetBoundsDip() const noexcept { return bounds_dip_; }

    // Renders the floating tooltip box on top of the root widget tree.
    void Paint(const PaintContext& ctx);

private:
    void ComputeTooltipBounds(const SizeF& host_window_size_dip, BrushAndFontCache* brushes);

    Widget* target_widget_ = nullptr;
    std::wstring text_;
    Widget* suppressed_widget_ = nullptr;
    std::wstring suppressed_text_;
    PointF anchor_pos_dip_{0.0f, 0.0f};
    RectF bounds_dip_{0.0f, 0.0f, 0.0f, 0.0f};

    float show_delay_ms_ = kDefaultShowDelayMs;
    float elapsed_hover_ms_ = 0.0f;
    float opacity_ = 0.0f;
    bool pending_ = false;
    bool visible_ = false;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::TooltipOverlay;
} // namespace liteshell
