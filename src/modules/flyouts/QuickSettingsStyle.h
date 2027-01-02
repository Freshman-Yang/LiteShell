#pragma once

#include "os/pch.h"
#include "core/render/BrushAndFontCache.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/ToggleSwitchControl.h"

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
inline constexpr float kSwitchWidthDip = ui::kToggleSwitchWidthDip;
inline constexpr float kSwitchHeightDip = ui::kToggleSwitchHeightDip;
inline constexpr float kToggleHitPadDip = ui::kToggleSwitchHitPadDip;

[[nodiscard]] constexpr RectF ExpandToggleHitRect(const RectF& rc) noexcept {
    return ui::ExpandToggleSwitchHitRect(rc, kToggleHitPadDip);
}

[[nodiscard]] inline std::shared_ptr<ButtonControl> CreateSubViewIconButton(
    FluentIconGlyph glyph,
    float icon_size_dip,
    std::function<void()> on_click,
    std::wstring tooltip = {}) {
    auto btn = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    btn->SetContentLayout(ButtonContentLayout::IconOnly);
    btn->SetIconGlyph(glyph, icon_size_dip);
    btn->SetCornerRadius(kButtonRadiusDip);
    if (!tooltip.empty()) {
        btn->SetTooltipText(std::move(tooltip));
    }
    btn->SetOnClick([cb = std::move(on_click)](ButtonControl*, const MouseEvent&) {
        if (cb) {
            cb();
        }
    });
    return btn;
}

[[nodiscard]] inline std::shared_ptr<ButtonControl> CreateSubViewBackButton(
    std::function<void()> on_back) {
    return CreateSubViewIconButton(FluentIconGlyph::ArrowLeft, 15.0f, std::move(on_back));
}

[[nodiscard]] inline std::shared_ptr<ButtonControl> CreateSubViewRefreshButton(
    std::wstring tooltip,
    std::function<void()> on_refresh) {
    return CreateSubViewIconButton(
        FluentIconGlyph::Refresh, 14.0f, std::move(on_refresh), std::move(tooltip));
}

inline void PaintSubViewHeaderDivider(
    ID2D1DeviceContext* dc,
    ID2D1SolidColorBrush* divider_brush,
    float width_dip,
    uint32_t dpi,
    float header_height_dip = kHeaderHeightDip) noexcept {
    if (dc == nullptr || divider_brush == nullptr || width_dip <= 0.0f) {
        return;
    }
    const float hdr_y = LayoutEngine::SnapDipToPixel(header_height_dip, dpi);
    dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(width_dip, hdr_y), divider_brush, 1.0f);
}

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

// Unified zero-curve pill toggle switch (delegates to shared ui::DrawToggleSwitch in LiteUI)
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
    ui::ToggleSwitchPaintOptions opts{};
    opts.is_on = is_on;
    opts.is_enabled = is_enabled;
    opts.is_dark = is_dark;
    opts.is_hovered = hovered;
    opts.is_pressed = pressed;
    opts.opacity = opacity;
    ui::DrawToggleSwitch(dc, brushes, rc, opts);
}

inline void DrawToggleSwitchFocusRing(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& sw_rc,
    float opacity = 1.0f) noexcept {
    ui::DrawToggleSwitchFocusRing(dc, brushes, sw_rc, opacity);
}

inline void DrawKeyboardFocusRing(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& rc,
    float radius_dip,
    float opacity = 1.0f) noexcept {
    ui::DrawKeyboardFocusRing(dc, brushes, rc, radius_dip, opacity);
}

} // namespace liteshell::modules::qs_style
