#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

inline constexpr float kToggleSwitchWidthDip = 40.0f;
inline constexpr float kToggleSwitchHeightDip = 20.0f;
inline constexpr float kToggleSwitchHitPadDip = 6.0f;

[[nodiscard]] constexpr RectF ExpandToggleSwitchHitRect(
    const RectF& visual_rect_dip,
    float hit_pad_dip = kToggleSwitchHitPadDip) noexcept {
    return RectF{
        visual_rect_dip.left - hit_pad_dip,
        visual_rect_dip.top - hit_pad_dip,
        visual_rect_dip.right + hit_pad_dip,
        visual_rect_dip.bottom + hit_pad_dip};
}

struct ToggleSwitchPaintOptions {
    bool is_on = false;
    bool is_enabled = true;
    bool is_dark = false;
    bool is_hovered = false;
    bool is_pressed = false;
    float opacity = 1.0f;
    float scale_factor = 0.0f; // <= 0 derives scale from dc->GetDpi()
    bool flat_rect = false;    // optional flat fill when dimmed behind a modal
};

// Unified zero-curve pill toggle switch painter shared by Settings, Quick Settings, and ToggleSwitchControl:
// Track uses 9-slice FillRoundedRectZeroCurve and knob uses Segoe Fluent Icons CircleFill (0xEA3B)
// so multi-switch panels emit 0 D2D curve primitives (immune to Qualcomm Adreno's ~20-curve VB cliff).
void DrawToggleSwitch(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& visual_rect_dip,
    const ToggleSwitchPaintOptions& opts) noexcept;

inline void DrawToggleSwitchFocusRing(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& visual_rect_dip,
    float opacity = 1.0f) noexcept {
    DrawKeyboardFocusRing(
        dc,
        brushes,
        visual_rect_dip.Inflate(3.0f, 3.0f),
        visual_rect_dip.Height() * 0.5f + 3.0f,
        opacity);
}

// ============================================================================
// Reusable Zero-Curve Pill ToggleSwitchControl Widget
// Bounds include +/-hit_pad_dip around the 40x20 DIP visual pill so hit testing
// and the inflated keyboard focus ring work natively without parent clipping.
// ============================================================================

class ToggleSwitchControl : public Widget {
public:
    using ToggleCallback = std::function<void(ToggleSwitchControl* sender, bool target_checked)>;

    explicit ToggleSwitchControl(bool checked = false);
    ~ToggleSwitchControl() override = default;

    // When true (default), user activation toggles IsChecked() before invoking OnToggled.
    // Set false for async-backed switches (e.g. Hotspot) whose state is driven by snapshots.
    void SetAutoToggle(bool auto_toggle) noexcept { auto_toggle_ = auto_toggle; }
    [[nodiscard]] bool IsAutoToggle() const noexcept { return auto_toggle_; }

    void SetHitPadDip(float hit_pad_dip) noexcept {
        hit_pad_dip_ = (std::max)(0.0f, hit_pad_dip);
        Invalidate();
    }
    [[nodiscard]] float GetHitPadDip() const noexcept { return hit_pad_dip_; }

    void SetOnToggled(ToggleCallback callback) { on_toggled_ = std::move(callback); }

    [[nodiscard]] RectF GetVisualPillRectLocal() const noexcept;
    [[nodiscard]] static RectF MakeBoundsForVisualRect(
        const RectF& visual_rect_dip,
        float hit_pad_dip = kToggleSwitchHitPadDip) noexcept {
        return ExpandToggleSwitchHitRect(visual_rect_dip, hit_pad_dip);
    }

    // Widget overrides
    [[nodiscard]] bool WantsDirectTouchPointer(PointF /*local_pos_dip*/) const noexcept override {
        return IsEffectivelyEnabled();
    }
    [[nodiscard]] CursorType GetCursorAt(PointF /*local_pos_dip*/) const noexcept override {
        return IsEffectivelyEnabled() ? CursorType::Hand : CursorType::Arrow;
    }
    SizeF Measure(const SizeF& available_size_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;
    void OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) override;

private:
    void ActivateFromUser(bool from_keyboard);

    bool auto_toggle_ = true;
    bool left_pressed_ = false;
    float hit_pad_dip_ = kToggleSwitchHitPadDip;
    ToggleCallback on_toggled_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::DrawToggleSwitch;
using ui::DrawToggleSwitchFocusRing;
using ui::ExpandToggleSwitchHitRect;
using ui::ToggleSwitchControl;
using ui::ToggleSwitchPaintOptions;
} // namespace liteshell
