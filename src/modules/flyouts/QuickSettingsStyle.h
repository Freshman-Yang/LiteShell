#pragma once

#include "os/pch.h"
#include "core/render/BrushAndFontCache.h"
#include "ui/Widget.h"

namespace liteshell::modules::qs_style {

// Unified Quick Settings geometry tokens (Fill-first)
inline constexpr float kBentoFlyoutWidthDip = 384.0f;
inline constexpr float kWin11FlyoutWidthDip = 360.0f;
inline constexpr float kFlyoutWidthDip = kBentoFlyoutWidthDip;
inline constexpr float kOuterPadDip = 18.0f;
inline constexpr float kInnerWidthDip = kFlyoutWidthDip - kOuterPadDip * 2.0f; // 348.0f
inline constexpr float kSubViewMinHeightDip = 408.0f;

inline constexpr float kHeaderHeightDip = 48.0f;
inline constexpr float kHeaderTitleXDip = 50.0f;
inline constexpr float kHeaderBackBtnSizeDip = 32.0f;
inline constexpr float kHeaderBackBtnXDip = 12.0f;
inline constexpr float kHeaderBackBtnYDip = 8.0f;
inline constexpr float kHeaderRefreshBtnSizeDip = 32.0f;
inline constexpr float kHeaderRefreshRightInsetDip = 12.0f;

inline constexpr float kButtonRadiusDip = 6.0f;
inline constexpr float kSwitchWidthDip = 40.0f;
inline constexpr float kSwitchHeightDip = 20.0f;

// Fill-first Bento card/tile surface (crisp porcelain in light mode, subtle graphite in dark mode)
[[nodiscard]] inline ColorRgba ResolveCardFill(
    bool is_dark,
    bool hovered,
    bool pressed,
    float opacity) noexcept {
    if (is_dark) {
        const float a = pressed ? 0.160f : (hovered ? 0.122f : 0.080f);
        return ColorRgba{1.0f, 1.0f, 1.0f, a * opacity};
    }
    const float a = pressed ? 0.92f : (hovered ? 0.84f : 0.72f);
    return ColorRgba{1.0f, 1.0f, 1.0f, a * opacity};
}

// Specular inner rim for frosted-glass flyout card (avoids legacy dark-gray box outline in light mode)
[[nodiscard]] inline ColorRgba ResolveGlassInnerRimColor(
    bool is_dark,
    bool backdrop_translucent,
    const ColorRgba& fallback_border,
    float opacity) noexcept {
    if (!backdrop_translucent) {
        return fallback_border.WithAlpha(fallback_border.a * opacity);
    }
    if (is_dark) {
        return ColorRgba{1.0f, 1.0f, 1.0f, 0.11f * opacity};
    }
    return ColorRgba{1.0f, 1.0f, 1.0f, 0.52f * opacity};
}

// Unified Wi-Fi style frameless list row background (transparent at rest, BgSurface on active, Hover/Pressed overlay)
inline void PaintFramelessRowBackground(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& row_rc,
    bool is_active_or_selected,
    bool is_hovered,
    bool is_pressed,
    float opacity,
    float radius = 6.0f,
    float active_surface_alpha = 0.65f) noexcept {
    if (dc == nullptr || brushes == nullptr || row_rc.IsEmpty()) {
        return;
    }
    if (!is_active_or_selected && !is_hovered && !is_pressed) {
        return;
    }
    const D2D1_ROUNDED_RECT row_rr = D2D1::RoundedRect(
        D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom),
        radius,
        radius);
    if (is_active_or_selected) {
        ColorRgba c = brushes->GetBrushColor(ThemeBrushRole::BgSurface);
        c.a *= (opacity * active_surface_alpha);
        if (auto* surf_br = brushes->GetOrCreateSolidBrush(c)) {
            dc->FillRoundedRectangle(row_rr, surf_br);
        }
    }
    if (is_pressed) {
        ColorRgba c = brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
        c.a *= opacity;
        if (auto* pr_br = brushes->GetOrCreateSolidBrush(c)) {
            dc->FillRoundedRectangle(row_rr, pr_br);
        }
    } else if (is_hovered) {
        ColorRgba c = brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
        c.a *= opacity;
        if (auto* hv_br = brushes->GetOrCreateSolidBrush(c)) {
            dc->FillRoundedRectangle(row_rr, hv_br);
        }
    }
}

// Left 3 DIP Accent indicator pill matching WifiSubView connected row
inline void PaintRowAccentIndicator(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& row_rc,
    float opacity) noexcept {
    if (dc == nullptr || brushes == nullptr || row_rc.IsEmpty()) {
        return;
    }
    ColorRgba c = brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
    c.a *= opacity;
    if (auto* accent_br = brushes->GetOrCreateSolidBrush(c)) {
        const float pill_h = std::clamp(row_rc.Height() - 20.0f, 14.0f, 18.0f);
        const float top = row_rc.Center().y - pill_h * 0.5f;
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(row_rc.left + 3.5f, top, row_rc.left + 6.5f, top + pill_h),
                1.5f,
                1.5f),
            accent_br);
    }
}

// Fill-first subtle interactive hover pill (transparent at rest)
[[nodiscard]] inline ColorRgba ResolveSubtleHoverFill(
    bool is_dark,
    bool hovered,
    bool pressed,
    float opacity) noexcept {
    if (!hovered && !pressed) {
        return ColorRgba{0.0f, 0.0f, 0.0f, 0.0f};
    }
    if (is_dark) {
        return ColorRgba{1.0f, 1.0f, 1.0f, (pressed ? 0.14f : 0.085f) * opacity};
    }
    return ColorRgba{0.0f, 0.0f, 0.0f, (pressed ? 0.095f : 0.055f) * opacity};
}

// Active solid Accent fill for enabled tiles / primary icon pills
[[nodiscard]] inline ColorRgba ResolveActiveFill(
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

// Subtle circular button fill for OFF state (e.g., WLAN/BT left toggle circle, card badges)
[[nodiscard]] inline ColorRgba ResolveCircleOffFill(
    bool is_dark,
    bool hovered,
    bool pressed,
    float opacity) noexcept {
    if (is_dark) {
        const float a = pressed ? 0.21f : (hovered ? 0.16f : 0.10f);
        return ColorRgba{1.0f, 1.0f, 1.0f, a * opacity};
    }
    const float a = pressed ? 0.15f : (hovered ? 0.105f : 0.065f);
    return ColorRgba{0.0f, 0.0f, 0.0f, a * opacity};
}

// Unified Fill-only pill toggle switch (zero DrawRoundedRectangle stroke tessellation)
inline void DrawToggleSwitch(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& rc,
    bool is_on,
    bool is_enabled,
    bool is_dark,
    bool hovered,
    bool pressed,
    float opacity) noexcept {
    if (dc == nullptr || brushes == nullptr || rc.IsEmpty()) {
        return;
    }

    const float eff_op = opacity * (is_enabled ? 1.0f : 0.42f);
    const float r = rc.Height() * 0.5f;

    ColorRgba track_col{};
    if (is_on) {
        track_col = ResolveActiveFill(
            brushes->GetBrushColor(ThemeBrushRole::Accent),
            is_enabled && hovered,
            is_enabled && pressed,
            eff_op);
    } else if (is_dark) {
        const float a = (is_enabled && pressed) ? 0.26f : ((is_enabled && hovered) ? 0.22f : 0.16f);
        track_col = ColorRgba{1.0f, 1.0f, 1.0f, a * eff_op};
    } else {
        const float a = (is_enabled && pressed) ? 0.26f : ((is_enabled && hovered) ? 0.20f : 0.15f);
        track_col = ColorRgba{0.0f, 0.0f, 0.0f, a * eff_op};
    }

    if (auto* track_b = brushes->GetOrCreateSolidBrush(track_col)) {
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), r, r),
            track_b);
    }

    const float inset = (std::max)(2.5f, rc.Height() * 0.14f);
    const float knob_r = (std::max)(3.5f, (rc.Height() - inset * 2.0f) * 0.5f);
    const float knob_cx = is_on ? (rc.right - inset - knob_r) : (rc.left + inset + knob_r);
    const float knob_cy = rc.Center().y;

    const ColorRgba knob_col = is_on
        ? brushes->GetBrushColor(ThemeBrushRole::AccentText).WithAlpha(eff_op)
        : ColorRgba{1.0f, 1.0f, 1.0f, (is_dark ? 0.92f : 0.98f) * eff_op};
    if (auto* knob_b = brushes->GetOrCreateSolidBrush(knob_col)) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knob_cx, knob_cy), knob_r, knob_r), knob_b);
    }
}

inline void DrawKeyboardFocusRing(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& rc,
    float radius_dip,
    float opacity = 1.0f) noexcept {
    if (dc == nullptr || brushes == nullptr || rc.IsEmpty() || opacity <= 0.01f) {
        return;
    }
    const RectF r = rc.Inflate(-0.75f, -0.75f);
    if (r.IsEmpty()) {
        return;
    }
    const ColorRgba col = brushes->GetBrushColor(ThemeBrushRole::BorderFocus).WithAlpha(opacity);
    if (auto* focus_b = brushes->GetOrCreateSolidBrush(col)) {
        const float rad = (std::max)(1.0f, radius_dip);
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rad, rad),
            focus_b,
            1.5f);
    }
}

} // namespace liteshell::modules::qs_style
