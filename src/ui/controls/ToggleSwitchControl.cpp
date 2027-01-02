#include "os/pch.h"
#include "ui/controls/ToggleSwitchControl.h"

namespace liteshell::ui {

namespace {

[[nodiscard]] ColorRgba ResolveToggleActiveFill(
    const ColorRgba& accent,
    bool hovered,
    bool pressed,
    float opacity) noexcept {
    ColorRgba c = accent;
    if (pressed) {
        c.r *= 0.88f;
        c.g *= 0.88f;
        c.b *= 0.88f;
        c.a = 0.90f * opacity;
    } else if (hovered) {
        c.r = c.r + (1.0f - c.r) * 0.10f;
        c.g = c.g + (1.0f - c.g) * 0.10f;
        c.b = c.b + (1.0f - c.b) * 0.10f;
        c.a = 0.94f * opacity;
    } else {
        c.a = opacity;
    }
    return c;
}

} // namespace

void DrawToggleSwitch(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& visual_rect_dip,
    const ToggleSwitchPaintOptions& opts) noexcept {
    if (dc == nullptr || brushes == nullptr || visual_rect_dip.IsEmpty() || opts.opacity <= 0.002f) {
        return;
    }

    const float eff_op = opts.opacity * (opts.is_enabled ? 1.0f : 0.42f);
    const float h = visual_rect_dip.Height();
    const float r = h * 0.5f;

    float scale = opts.scale_factor;
    if (scale <= 0.01f) {
        float dpi_x = 96.0f;
        float dpi_y = 96.0f;
        dc->GetDpi(&dpi_x, &dpi_y);
        scale = (dpi_x > 1.0f) ? (dpi_x / 96.0f) : 1.0f;
    }

    ColorRgba track_col{};
    if (opts.is_on) {
        track_col = ResolveToggleActiveFill(
            brushes->GetBrushColor(ThemeBrushRole::Accent),
            opts.is_enabled && opts.is_hovered,
            opts.is_enabled && opts.is_pressed,
            eff_op);
    } else if (opts.is_dark) {
        const float a = (opts.is_enabled && opts.is_pressed)
                            ? 0.25f
                            : ((opts.is_enabled && opts.is_hovered) ? 0.20f : 0.15f);
        track_col = ColorRgba{1.0f, 1.0f, 1.0f, a * eff_op};
    } else if (!opts.is_enabled) {
        track_col = ColorRgba{0.0f, 0.0f, 0.0f, 0.08f * opts.opacity};
    } else {
        const float a = opts.is_pressed ? 0.24f : (opts.is_hovered ? 0.18f : 0.135f);
        track_col = ColorRgba{0.0f, 0.0f, 0.0f, a * opts.opacity};
    }

    const D2D1_RECT_F track_rc = D2D1::RectF(
        visual_rect_dip.left,
        visual_rect_dip.top,
        visual_rect_dip.right,
        visual_rect_dip.bottom);
    if (opts.flat_rect) {
        if (auto* br = brushes->GetOrCreateSolidBrush(track_col)) {
            dc->FillRectangle(track_rc, br);
        }
    } else {
        brushes->FillRoundedRectZeroCurve(dc, scale, track_rc, r, track_col);
    }

    const RectF knob_rc = opts.is_on
                              ? RectF{visual_rect_dip.right - h, visual_rect_dip.top, visual_rect_dip.right, visual_rect_dip.bottom}
                              : RectF{visual_rect_dip.left, visual_rect_dip.top, visual_rect_dip.left + h, visual_rect_dip.bottom};
    const float knob_glyph_size = h * (opts.is_on ? 0.575f : 0.525f);

    ColorRgba knob_col{};
    if (opts.is_on) {
        knob_col = brushes->GetBrushColor(ThemeBrushRole::AccentText).WithAlpha(eff_op);
    } else if (!opts.is_enabled && !opts.is_dark) {
        knob_col = ColorRgba{0.0f, 0.0f, 0.0f, 0.28f * opts.opacity};
    } else {
        knob_col = ColorRgba{1.0f, 1.0f, 1.0f, (opts.is_dark ? 0.92f : 0.98f) * eff_op};
    }
    if (auto* knob_b = brushes->GetOrCreateSolidBrush(knob_col)) {
        brushes->DrawIconGlyph(dc, FluentIconGlyph::CircleFill, knob_rc, knob_b, knob_glyph_size);
    }
}

ToggleSwitchControl::ToggleSwitchControl(bool checked) {
    focusable_ = true;
    cursor_ = CursorType::Hand;
    SetChecked(checked);
}

RectF ToggleSwitchControl::GetVisualPillRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float pill_w = (std::min)(kToggleSwitchWidthDip, local.Width());
    const float pill_h = (std::min)(kToggleSwitchHeightDip, local.Height());
    return RectF::FromXYWH(
        (local.Width() - pill_w) * 0.5f,
        (local.Height() - pill_h) * 0.5f,
        pill_w,
        pill_h);
}

SizeF ToggleSwitchControl::Measure(const SizeF& available_size_dip) {
    (void)available_size_dip;
    desired_size_dip_ = SizeF{
        kToggleSwitchWidthDip + hit_pad_dip_ * 2.0f,
        kToggleSwitchHeightDip + hit_pad_dip_ * 2.0f};
    return desired_size_dip_;
}

void ToggleSwitchControl::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    const RectF pill_rc = GetVisualPillRectLocal();
    if (pill_rc.IsEmpty()) {
        return;
    }

    const bool is_dark = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
    ToggleSwitchPaintOptions opts{};
    opts.is_on = IsChecked();
    opts.is_enabled = IsEffectivelyEnabled();
    opts.is_dark = is_dark;
    opts.is_hovered = IsHovered();
    opts.is_pressed = left_pressed_;
    opts.opacity = ctx.accumulated_opacity;
    opts.scale_factor = ctx.scale_factor;
    DrawToggleSwitch(ctx.dc, ctx.brushes, pill_rc, opts);

    if (IsFocused() && opts.is_enabled && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
        DrawToggleSwitchFocusRing(ctx.dc, ctx.brushes, pill_rc, ctx.accumulated_opacity);
    }
}

void ToggleSwitchControl::ActivateFromUser(bool from_keyboard) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    auto self_guard = weak_from_this().lock();
    const bool target = !IsChecked();
    if (auto_toggle_) {
        SetChecked(target);
    }
    if (from_keyboard) {
        if (auto* host = GetHost()) {
            host->SetFocusFromKeyboard(true);
        }
    } else {
        RequestFocus(false);
    }
    if (on_toggled_) {
        auto cb = on_toggled_;
        cb(this, target);
    }
    Invalidate();
}

void ToggleSwitchControl::OnMouseDown(MouseEvent& event) {
    if (!IsEffectivelyEnabled() || event.button != MouseButton::Left) {
        return;
    }
    left_pressed_ = true;
    CaptureMouse();
    Invalidate();
    event.handled = true;
}

void ToggleSwitchControl::OnMouseUp(MouseEvent& event) {
    if (event.button != MouseButton::Left || !left_pressed_) {
        return;
    }
    left_pressed_ = false;
    ReleaseMouseCapture();
    if (IsEffectivelyEnabled() && ContainsLocalPoint(event.local_pos_dip)) {
        ActivateFromUser(false);
    } else {
        Invalidate();
    }
    event.handled = true;
}

void ToggleSwitchControl::OnMouseCaptureLost() {
    if (left_pressed_) {
        left_pressed_ = false;
        Invalidate();
    }
}

void ToggleSwitchControl::OnKeyDown(KeyEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    if (event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN) {
        if (!event.is_repeat) {
            ActivateFromUser(true);
        }
        event.handled = true;
    }
}

void ToggleSwitchControl::OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) {
    Widget::OnStateChanged(old_flags, new_flags);
    if (HasWidgetState(new_flags, WidgetStateFlags::Disabled) && left_pressed_) {
        left_pressed_ = false;
        Invalidate();
    }
}

} // namespace liteshell::ui
