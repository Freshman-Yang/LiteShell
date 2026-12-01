#pragma once

#include <algorithm>

#include "ui/Widget.h"
#include "core/render/BrushAndFontCache.h"

namespace liteshell::ui {

enum class ItemCheckBoxState : uint8_t {
    Unchecked = 0,
    Checked = 1,
    Indeterminate = 2,
};

inline constexpr float kItemCheckBoxSizeDip = 16.0f;
inline constexpr float kItemCheckBoxCornerRadiusDip = 3.5f;

// Compact Details-view checkbox geometry (14 DIP visual box + 4 DIP gap to icon)
inline constexpr float kDetailsItemCheckBoxSizeDip = 14.0f;
inline constexpr float kDetailsCheckBoxLeftDip = 6.0f;
inline constexpr float kDetailsCheckBoxSlotWidthDip = 16.0f; // shifts icon from 8 -> 24 DIP (6 + 14 + 4 gap)
inline constexpr float kDetailsCheckBoxHitLeftDip = 2.0f;
inline constexpr float kDetailsCheckBoxHitRightDip = 22.0f;  // 2 DIP clearance before icon at 24 DIP

// Details header bar: "Name" sits between the icon and filename (Win11-style offset),
// and the header select-all checkbox shifts right alongside "Name".
inline constexpr float kDetailsHeaderCheckBoxLeftDip = 20.0f;     // [20, 34] + 6 DIP gap -> "Name" at 40 DIP
inline constexpr float kDetailsHeaderCheckBoxHitLeftDip = 16.0f;
inline constexpr float kDetailsHeaderCheckBoxHitRightDip = 37.0f; // 3 DIP clearance before "Name" at 40 DIP

inline void DrawItemCheckBox(
    const PaintContext& ctx,
    const RectF& box_rect_dip,
    ItemCheckBoxState state,
    bool is_hovered,
    float opacity = 1.0f) {
    if (ctx.dc == nullptr || ctx.brushes == nullptr || box_rect_dip.Width() < 8.0f || box_rect_dip.Height() < 8.0f) {
        return;
    }

    const ColorRgba txt_pri = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
    const bool is_dark = (txt_pri.r > 0.5f);
    const ColorRgba accent = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);

    const float corner_radius = (std::min)(kItemCheckBoxCornerRadiusDip, box_rect_dip.Width() * 0.22f);
    const D2D1_ROUNDED_RECT fill_rr = D2D1::RoundedRect(
        D2D1::RectF(box_rect_dip.left, box_rect_dip.top, box_rect_dip.right, box_rect_dip.bottom),
        corner_radius,
        corner_radius);

    if (state == ItemCheckBoxState::Checked || state == ItemCheckBoxState::Indeterminate) {
        const float fill_alpha = (is_hovered ? 0.88f : 1.0f) * opacity;
        if (auto* fill_b = ctx.brushes->GetOrCreateSolidBrush(accent.WithAlpha(fill_alpha))) {
            ctx.dc->FillRoundedRectangle(fill_rr, fill_b);
        }

        const float lum = 0.2126f * accent.r + 0.7152f * accent.g + 0.0722f * accent.b;
        const ColorRgba glyph_col = (lum > 0.62f)
            ? ColorRgba{0.08f, 0.08f, 0.08f, opacity}
            : ColorRgba{1.0f, 1.0f, 1.0f, opacity};
        if (auto* glyph_b = ctx.brushes->GetOrCreateSolidBrush(glyph_col)) {
            if (state == ItemCheckBoxState::Checked) {
                const float glyph_size = std::clamp(box_rect_dip.Width() * 0.65f, 8.5f, 11.0f);
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::CheckMark,
                    box_rect_dip,
                    glyph_b,
                    glyph_size);
            } else {
                const float bar_w = box_rect_dip.Width() * 0.5f;
                const float bar_h = 1.8f;
                const float bar_l = box_rect_dip.left + (box_rect_dip.Width() - bar_w) * 0.5f;
                const float bar_t = box_rect_dip.top + (box_rect_dip.Height() - bar_h) * 0.5f;
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(bar_l, bar_t, bar_l + bar_w, bar_t + bar_h),
                        0.9f,
                        0.9f),
                    glyph_b);
            }
        }
        return;
    }

    // Unchecked state: subtle translucent fill for crisp legibility over thumbnails/wallpapers + border
    const ColorRgba bg_col = is_dark
        ? ColorRgba{0.11f, 0.11f, 0.13f, (is_hovered ? 0.86f : 0.68f) * opacity}
        : ColorRgba{1.0f, 1.0f, 1.0f, (is_hovered ? 0.96f : 0.84f) * opacity};
    if (auto* bg_b = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
        ctx.dc->FillRoundedRectangle(fill_rr, bg_b);
    }

    const ColorRgba border_col = is_hovered
        ? accent.WithAlpha(0.90f * opacity)
        : txt_pri.WithAlpha((is_dark ? 0.48f : 0.42f) * opacity);
    if (auto* border_b = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
        const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
            D2D1::RectF(
                box_rect_dip.left + 0.5f,
                box_rect_dip.top + 0.5f,
                box_rect_dip.right - 0.5f,
                box_rect_dip.bottom - 0.5f),
            (std::max)(1.0f, corner_radius - 0.3f),
            (std::max)(1.0f, corner_radius - 0.3f));
        ctx.dc->DrawRoundedRectangle(border_rr, border_b, 1.0f);
    }
}

} // namespace liteshell::ui
