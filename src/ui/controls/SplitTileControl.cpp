#include "os/pch.h"
#include "ui/controls/SplitTileControl.h"

namespace liteshell::ui {

SplitTileControl::SplitTileControl(
    std::wstring label_text,
    FluentIconGlyph icon_glyph,
    bool has_split_chevron)
    : label_text_(std::move(label_text)),
      icon_glyph_(icon_glyph),
      has_split_chevron_(has_split_chevron) {
    corner_radius_dip_ = kBodyCornerRadiusDip;
    focusable_ = true;
    cursor_ = CursorType::Arrow;
    layout_constraint_.preferred_width_dip = 96.0f;
    layout_constraint_.preferred_height_dip = kTotalPreferredHeightDip;
    layout_constraint_.min_height_dip = kTotalPreferredHeightDip;
}

void SplitTileControl::SetLabelText(std::wstring label_text) {
    if (label_text_ != label_text) {
        label_text_ = std::move(label_text);
        Invalidate();
    }
}

void SplitTileControl::SetIconGlyph(FluentIconGlyph glyph) noexcept {
    if (icon_glyph_ != glyph) {
        icon_glyph_ = glyph;
        Invalidate();
    }
}

void SplitTileControl::SetSplitChevronEnabled(bool enabled) noexcept {
    if (has_split_chevron_ != enabled) {
        has_split_chevron_ = enabled;
        Invalidate();
    }
}

void SplitTileControl::SetToggled(bool toggled, bool animate) {
    const bool was_checked = IsChecked();
    SetChecked(toggled);
    const float target = toggled ? 1.0f : 0.0f;

    if (was_checked == toggled) {
        if (toggle_anim_handle_ != kInvalidAnimationHandle && animate) {
            return;
        }
        if (toggle_anim_handle_ == kInvalidAnimationHandle &&
            std::abs(toggle_blend_ - target) <= 0.001f) {
            return;
        }
    }

    if (auto* host = GetHost()) {
        if (toggle_anim_handle_ != kInvalidAnimationHandle) {
            host->GetAnimations().Cancel(toggle_anim_handle_);
            toggle_anim_handle_ = kInvalidAnimationHandle;
        }
        if (animate) {
            toggle_anim_handle_ = host->GetAnimations().StartPacedFloat(
                toggle_blend_,
                target,
                140.0f,
                EasingType::EaseOutCubic,
                1.0f / 255.0f,
                [this](float val) {
                    toggle_blend_ = val;
                    Invalidate();
                },
                [this](bool) {
                    toggle_anim_handle_ = kInvalidAnimationHandle;
                },
                0.0f,
                reinterpret_cast<uint64_t>(this));
            return;
        }
    }

    toggle_blend_ = target;
    Invalidate();
}

RectF SplitTileControl::GetBodyRectLocal() const noexcept {
    const RectF local_rc = GetLocalBounds();
    return RectF::FromXYWH(0.0f, 0.0f, local_rc.Width(), (std::min)(kBodyHeightDip, local_rc.Height()));
}

RectF SplitTileControl::GetLeftToggleZoneRectLocal() const noexcept {
    const RectF body = GetBodyRectLocal();
    if (!has_split_chevron_) {
        return body;
    }
    const float chevron_w = (std::min)(kChevronZoneWidthDip, body.Width() * 0.40f);
    const float left_w = (std::max)(24.0f, body.Width() - chevron_w);
    return RectF::FromXYWH(body.left, body.top, left_w, body.Height());
}

RectF SplitTileControl::GetRightChevronZoneRectLocal() const noexcept {
    if (!has_split_chevron_) {
        return {};
    }
    const RectF body = GetBodyRectLocal();
    const float chevron_w = (std::min)(kChevronZoneWidthDip, body.Width() * 0.40f);
    const float left_w = (std::max)(24.0f, body.Width() - chevron_w);
    return RectF::FromXYWH(body.left + left_w, body.top, body.Width() - left_w, body.Height());
}

RectF SplitTileControl::GetBottomLabelRectLocal() const noexcept {
    const RectF local_rc = GetLocalBounds();
    const float top_y = kBodyHeightDip + kLabelTopGapDip;
    if (local_rc.Height() <= top_y) {
        return {};
    }
    return RectF{0.0f, top_y, local_rc.Width(), local_rc.Height()};
}

SplitTileControl::ActiveSubZone SplitTileControl::HitTestSubZone(PointF local_pos_dip) const noexcept {
    const RectF body = GetBodyRectLocal();
    if (!body.Contains(local_pos_dip)) {
        return ActiveSubZone::None;
    }
    if (has_split_chevron_ && GetRightChevronZoneRectLocal().Contains(local_pos_dip)) {
        return ActiveSubZone::RightChevron;
    }
    return ActiveSubZone::LeftToggle;
}

SizeF SplitTileControl::Measure(const SizeF& available_size_dip) {
    (void)available_size_dip;
    const float w = (layout_constraint_.preferred_width_dip > 0.0f)
                        ? layout_constraint_.preferred_width_dip
                        : 96.0f;
    const float h = (layout_constraint_.preferred_height_dip > 0.0f)
                        ? layout_constraint_.preferred_height_dip
                        : kTotalPreferredHeightDip;
    desired_size_dip_ = layout_constraint_.ClampSize(SizeF{w, h});
    return desired_size_dip_;
}

void SplitTileControl::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF body_rc = GetBodyRectLocal();
    if (body_rc.IsEmpty()) {
        return;
    }

    const bool is_enabled = IsEffectivelyEnabled();
    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
    const bool is_glass_mode = (ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary).a < 0.95f);
    const D2D1_ROUNDED_RECT body_rrect = D2D1::RoundedRect(
        D2D1::RectF(body_rc.left, body_rc.top, body_rc.right, body_rc.bottom),
        kCornerRadiusDip,
        kCornerRadiusDip);

    // 1. Upper 48 DIP Button Pill (Off: frosted pill in "blur" or crisp elevated card in "win11"; On: solid Accent)
    ColorRgba off_bg = is_dark_theme
        ? ColorRgba{1.0f, 1.0f, 1.0f, is_glass_mode ? 0.07f : 0.085f}
        : ColorRgba{1.0f, 1.0f, 1.0f, is_glass_mode ? 0.72f : 0.90f};
    if (!is_enabled && !chevron_always_interactive_) {
        off_bg.a *= 0.55f;
    }

    const ColorRgba on_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
    const float active_blend = is_enabled ? toggle_blend_ : 0.0f;
    ColorRgba base_bg = LerpColor(off_bg, on_bg, active_blend);
    base_bg.a *= ctx.accumulated_opacity;

    const ActiveSubZone effective_hovered = IsHovered() ? hovered_zone_ : ActiveSubZone::None;
    const ActiveSubZone active_zone = (pressed_zone_ != ActiveSubZone::None) ? pressed_zone_ : effective_hovered;
    const bool zone_enabled =
        is_enabled || (active_zone == ActiveSubZone::RightChevron && chevron_always_interactive_);
    const bool is_zone_actively_pressed =
        (pressed_zone_ != ActiveSubZone::None && effective_hovered == pressed_zone_);

    ColorRgba zone_bg = base_bg;
    if (zone_enabled && active_zone != ActiveSubZone::None) {
        const ColorRgba off_zone = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, is_zone_actively_pressed ? (is_glass_mode ? 0.04f : 0.055f) : (is_glass_mode ? 0.11f : 0.125f)}
            : ColorRgba{1.0f, 1.0f, 1.0f, is_zone_actively_pressed ? (is_glass_mode ? 0.58f : 0.78f) : (is_glass_mode ? 0.86f : 0.96f)};
        const ColorRgba on_zone = is_zone_actively_pressed
            ? LerpColor(on_bg, ColorRgba{0.0f, 0.0f, 0.0f, 1.0f}, 0.12f)
            : LerpColor(on_bg, ColorRgba{1.0f, 1.0f, 1.0f, 1.0f}, 0.10f);
        zone_bg = LerpColor(off_zone, on_zone, active_blend);
        zone_bg.a *= ctx.accumulated_opacity;
    }

    if (!zone_enabled || active_zone == ActiveSubZone::None) {
        if (auto* bg_brush = ctx.brushes->GetOrCreateSolidBrush(base_bg)) {
            ctx.dc->FillRoundedRectangle(body_rrect, bg_brush);
        }
    } else if (!has_split_chevron_) {
        if (auto* bg_brush = ctx.brushes->GetOrCreateSolidBrush(zone_bg)) {
            ctx.dc->FillRoundedRectangle(body_rrect, bg_brush);
        }
    } else {
        const RectF left_rc = GetLeftToggleZoneRectLocal();
        const RectF right_rc = GetRightChevronZoneRectLocal();
        const ColorRgba left_col = (active_zone == ActiveSubZone::LeftToggle) ? zone_bg : base_bg;
        const ColorRgba right_col = (active_zone == ActiveSubZone::RightChevron) ? zone_bg : base_bg;

        if (!left_rc.IsEmpty()) {
            core::PushPixelSnappedClip(ctx.dc, left_rc, ctx.scale_factor);
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(left_col)) {
                ctx.dc->FillRoundedRectangle(body_rrect, br);
            }
            ctx.dc->PopAxisAlignedClip();
        }
        if (!right_rc.IsEmpty()) {
            core::PushPixelSnappedClip(ctx.dc, right_rc, ctx.scale_factor);
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(right_col)) {
                ctx.dc->FillRoundedRectangle(body_rrect, br);
            }
            ctx.dc->PopAxisAlignedClip();
        }
    }

    // Crisp 1px subtle border (0.09f white in dark mode, 0.07f black in light mode; subtle sheen when active)
    const ColorRgba off_border = is_dark_theme
        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.09f}
        : ColorRgba{0.0f, 0.0f, 0.0f, 0.07f};
    const ColorRgba on_border{1.0f, 1.0f, 1.0f, 0.16f};
    ColorRgba border_col = IsFocused()
        ? ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus)
        : LerpColor(off_border, on_border, active_blend);
    border_col.a *= ctx.accumulated_opacity;
    if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
        ctx.dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(body_rc.left + 0.5f, body_rc.top + 0.5f, body_rc.right - 0.5f, body_rc.bottom - 0.5f),
                kCornerRadiusDip - 0.5f,
                kCornerRadiusDip - 0.5f),
            border_brush,
            IsFocused() ? 1.5f : 1.0f);
    }

    // Foreground color for icons & hairline separator inside the upper button body
    const ColorRgba off_fg = ctx.brushes->GetBrushColor(
        is_enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled);
    const ColorRgba on_fg = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText);
    ColorRgba body_fg = LerpColor(off_fg, on_fg, active_blend);
    body_fg.a *= ctx.accumulated_opacity;
    ID2D1SolidColorBrush* fg_brush = ctx.brushes->GetOrCreateSolidBrush(body_fg);

    if (has_split_chevron_) {
        const RectF left_rc = GetLeftToggleZoneRectLocal();
        const RectF right_rc = GetRightChevronZoneRectLocal();

        // Clean vertical hairline separator from pill.top + 8.0f to pill.bottom - 8.0f
        const ColorRgba off_sep = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.10f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.08f};
        const ColorRgba on_sep = on_fg.WithAlpha(0.24f);
        ColorRgba div_col = LerpColor(off_sep, on_sep, active_blend);
        div_col.a *= ctx.accumulated_opacity;
        if (auto* div_brush = ctx.brushes->GetOrCreateSolidBrush(div_col)) {
            const float sep_x = LayoutEngine::SnapDipToPixel(right_rc.left, ctx.dpi);
            ctx.dc->DrawLine(
                D2D1::Point2F(sep_x, body_rc.top + 8.0f),
                D2D1::Point2F(sep_x, body_rc.bottom - 8.0f),
                div_brush,
                1.0f);
        }

        if (fg_brush != nullptr) {
            // Balance icon position slightly toward center so split tiles harmonize with single-zone tiles
            const RectF balanced_icon_rc = RectF::FromXYWH(
                left_rc.left + 2.0f,
                left_rc.top,
                (std::max)(16.0f, left_rc.Width() - 2.0f),
                left_rc.Height());
            ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph_, balanced_icon_rc, fg_brush, kIconGlyphSizeDip);

            ColorRgba chev_fg = (!is_enabled && chevron_always_interactive_)
                ? ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).WithAlpha(ctx.accumulated_opacity)
                : body_fg;
            if (auto* chev_brush = ctx.brushes->GetOrCreateSolidBrush(chev_fg)) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    FluentIconGlyph::ChevronRight,
                    right_rc,
                    chev_brush,
                    kChevronGlyphSizeDip);
            }
        }
    } else if (fg_brush != nullptr) {
        ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph_, body_rc, fg_brush, kIconGlyphSizeDip);
    }

    // 2. Lower 12 DIP Centered Single-Line Label
    const RectF label_rc = GetBottomLabelRectLocal();
    if (!label_rc.IsEmpty() && !label_text_.empty()) {
        auto* fmt = ctx.brushes->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            kLabelFontSizeDip,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_WORD_WRAPPING_NO_WRAP);
        auto layout = ctx.brushes->CreateTextLayout(
            label_text_, fmt, label_rc.Width(), label_rc.Height(), true);
        if (layout) {
            ColorRgba label_col = ctx.brushes->GetBrushColor(
                is_enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled);
            label_col.a *= ctx.accumulated_opacity;
            if (auto* label_brush = ctx.brushes->GetOrCreateSolidBrush(label_col)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(label_rc.left, label_rc.top),
                    layout.Get(),
                    label_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }
}

void SplitTileControl::OnMouseMove(MouseEvent& event) {
    const ActiveSubZone next_zone =
        IsHovered() ? HitTestSubZone(event.local_pos_dip) : ActiveSubZone::None;
    if (hovered_zone_ != next_zone) {
        hovered_zone_ = next_zone;
        Invalidate();
    }
}

void SplitTileControl::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (hovered_zone_ != ActiveSubZone::None) {
        hovered_zone_ = ActiveSubZone::None;
        Invalidate();
    }
}

void SplitTileControl::OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) {
    (void)old_flags;
    if (!HasWidgetState(new_flags, WidgetStateFlags::Hovered) &&
        hovered_zone_ != ActiveSubZone::None) {
        hovered_zone_ = ActiveSubZone::None;
        Invalidate();
    }
}

void SplitTileControl::OnMouseDown(MouseEvent& event) {
    const bool is_enabled = IsEffectivelyEnabled();
    if (!is_enabled && !chevron_always_interactive_) {
        return;
    }
    if (event.button == MouseButton::Left) {
        const ActiveSubZone zone = HitTestSubZone(event.local_pos_dip);
        if (zone == ActiveSubZone::RightChevron && (is_enabled || chevron_always_interactive_)) {
            pressed_zone_ = zone;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        } else if (zone == ActiveSubZone::LeftToggle && is_enabled) {
            pressed_zone_ = zone;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
    } else if (event.button == MouseButton::Right) {
        if (GetBodyRectLocal().Contains(event.local_pos_dip) || ContainsLocalPoint(event.local_pos_dip)) {
            right_pressed_ = true;
            CaptureMouse();
            event.handled = true;
        }
    }
}

void SplitTileControl::OnMouseUp(MouseEvent& event) {
    auto self_guard = weak_from_this().lock();

    if (event.button == MouseButton::Right && right_pressed_) {
        right_pressed_ = false;
        ReleaseMouseCapture();
        if ((IsEffectivelyEnabled() || chevron_always_interactive_) &&
            ContainsLocalPoint(event.local_pos_dip) && on_right_click_) {
            auto cb = on_right_click_;
            cb(this);
            event.handled = true;
        }
        return;
    }

    if (event.button != MouseButton::Left || pressed_zone_ == ActiveSubZone::None) {
        return;
    }

    const ActiveSubZone released_zone = HitTestSubZone(event.local_pos_dip);
    const ActiveSubZone armed_zone = pressed_zone_;
    pressed_zone_ = ActiveSubZone::None;
    hovered_zone_ = (IsHovered() && IsEffectivelyVisible()) ? released_zone : ActiveSubZone::None;
    ReleaseMouseCapture();
    Invalidate();

    if (released_zone == armed_zone) {
        if (armed_zone == ActiveSubZone::LeftToggle && IsEffectivelyEnabled()) {
            SetToggled(!IsToggled(), true);
            if (on_toggle_clicked_) {
                auto cb = on_toggle_clicked_;
                cb(this);
            }
        } else if (armed_zone == ActiveSubZone::RightChevron &&
                   (IsEffectivelyEnabled() || chevron_always_interactive_)) {
            if (on_chevron_clicked_) {
                auto cb = on_chevron_clicked_;
                cb(this);
            }
        }
    }

    if ((!IsHovered() || !IsEffectivelyVisible()) && hovered_zone_ != ActiveSubZone::None) {
        hovered_zone_ = ActiveSubZone::None;
        Invalidate();
    }
    event.handled = true;
}

void SplitTileControl::OnMouseCaptureLost() {
    if (pressed_zone_ != ActiveSubZone::None || right_pressed_) {
        pressed_zone_ = ActiveSubZone::None;
        right_pressed_ = false;
        Invalidate();
    }
}

void SplitTileControl::OnKeyDown(KeyEvent& event) {
    const bool is_enabled = IsEffectivelyEnabled();
    if (!is_enabled && !(has_split_chevron_ && chevron_always_interactive_)) {
        return;
    }
    auto self_guard = weak_from_this().lock();
    if (event.virtual_key == VK_RETURN &&
        HasKeyModifier(event.modifiers, KeyModifiers::Shift) &&
        has_split_chevron_ &&
        (is_enabled || chevron_always_interactive_)) {
        if (on_chevron_clicked_) {
            auto cb = on_chevron_clicked_;
            cb(this);
        }
        event.handled = true;
    } else if (is_enabled && (event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN)) {
        SetToggled(!IsToggled(), true);
        if (on_toggle_clicked_) {
            auto cb = on_toggle_clicked_;
            cb(this);
        }
        event.handled = true;
    } else if (event.virtual_key == VK_APPS ||
               (event.virtual_key == VK_F10 && HasKeyModifier(event.modifiers, KeyModifiers::Shift))) {
        if (is_enabled && on_right_click_) {
            auto cb = on_right_click_;
            cb(this);
            event.handled = true;
        } else if (has_split_chevron_ && (is_enabled || chevron_always_interactive_) && on_chevron_clicked_) {
            auto cb = on_chevron_clicked_;
            cb(this);
            event.handled = true;
        }
    }
}

} // namespace liteshell::ui
