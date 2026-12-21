#include "os/pch.h"
#include "ui/controls/SliderControl.h"

namespace liteshell::ui {

SliderControl::SliderControl(float min_value, float max_value, float initial_value)
    : min_value_(min_value),
      max_value_((std::max)(min_value + 0.001f, max_value)),
      value_(std::clamp(initial_value, min_value_, max_value_)) {
    focusable_ = true;
    cursor_ = CursorType::Arrow;
    layout_constraint_.preferred_height_dip = 36.0f;
    layout_constraint_.min_height_dip = 32.0f;
}

void SliderControl::SetRange(float min_value, float max_value) {
    min_value_ = min_value;
    max_value_ = (std::max)(min_value_ + 0.001f, max_value);
    value_ = std::clamp(value_, min_value_, max_value_);
    Invalidate();
}

void SliderControl::SetValue(float value, bool notify_callback, bool from_user) {
    const float clamped = std::clamp(value, min_value_, max_value_);
    if (std::abs(value_ - clamped) > 0.0005f) {
        auto self_guard = weak_from_this().lock();
        value_ = clamped;
        Invalidate();
        if (notify_callback && on_value_changed_) {
            auto cb = on_value_changed_;
            cb(this, value_, from_user);
        }
    }
}

void SliderControl::SetPeakMeterLevel(float level_0_to_1) {
    const float clamped = std::isfinite(level_0_to_1)
                              ? std::clamp(level_0_to_1, 0.0f, 1.0f)
                              : 0.0f;
    const bool zero_transition = (peak_meter_level_ == 0.0f) != (clamped == 0.0f);
    const bool visibility_transition = (peak_meter_level_ > 0.005f) != (clamped > 0.005f);
    if (!zero_transition && !visibility_transition &&
        std::abs(clamped - peak_meter_level_) < 0.004f) {
        return;
    }
    peak_meter_level_ = clamped;
    if (!IsEffectivelyVisible()) {
        return;
    }
    RectF dirty = GetTrackBoundsLocal();
    if (visual_style_ == SliderVisualStyle::Standard) {
        dirty.top -= 2.0f;
        dirty.bottom += 2.0f;
    }
    InvalidateLocalRect(dirty);
}

void SliderControl::Invalidate() {
    if (!IsEffectivelyVisible()) {
        return;
    }
    const RectF local_rc = GetLocalBounds();
    if (visual_style_ == SliderVisualStyle::Standard && show_value_bubble_ && is_dragging_) {
        // Include floating value bubble overhang above/below and horizontally past track edges
        InvalidateLocalRect(RectF{
            -24.0f,
            -34.0f,
            local_rc.Width() + 24.0f,
            local_rc.Height() + 34.0f,
        });
        return;
    }
    if (visual_style_ == SliderVisualStyle::Standard) {
        // Cover thumb hover/drag halo overhang around track edges
        InvalidateLocalRect(local_rc.Inflate(4.0f, 4.0f));
        return;
    }
    InvalidateLocalRect(local_rc);
}

bool SliderControl::IsTrailingButtonInteractive() const noexcept {
    if (!has_trailing_icon_) {
        return false;
    }
    if (visual_style_ == SliderVisualStyle::Capsule &&
        show_inline_value_text_ &&
        inline_value_only_on_interact_ &&
        inline_value_opacity_ > 0.5f) {
        return false;
    }
    return true;
}

std::wstring SliderControl::GetTooltipTextAt(PointF local_pos_dip) const {
    if (!is_dragging_) {
        if (IsTrailingButtonInteractive() && !trailing_tooltip_.empty() &&
            GetTrailingButtonRectLocal().Contains(local_pos_dip)) {
            return trailing_tooltip_;
        }
        if (has_leading_icon_ && leading_icon_clickable_ && !leading_tooltip_.empty() &&
            GetLeadingButtonRectLocal().Contains(local_pos_dip)) {
            return leading_tooltip_;
        }
    }
    return Widget::GetTooltipTextAt(local_pos_dip);
}

float SliderControl::GetNormalizedValue() const noexcept {
    const float span = max_value_ - min_value_;
    if (span <= 0.0f) {
        return 0.0f;
    }
    return std::clamp((value_ - min_value_) / span, 0.0f, 1.0f);
}

void SliderControl::SetLeadingIcon(FluentIconGlyph glyph, bool clickable) {
    has_leading_icon_ = true;
    leading_glyph_ = glyph;
    leading_icon_clickable_ = clickable;
    Invalidate();
}

void SliderControl::SetTrailingIcon(FluentIconGlyph glyph) {
    has_trailing_icon_ = true;
    trailing_glyph_ = glyph;
    Invalidate();
}

RectF SliderControl::GetLeadingButtonRectLocal() const noexcept {
    if (!has_leading_icon_) {
        return {};
    }
    const RectF local_rc = GetLocalBounds();
    if (visual_style_ == SliderVisualStyle::Capsule) {
        const float h = (std::max)(22.0f, local_rc.Height());
        return RectF::FromXYWH(0.0f, 0.0f, h, h);
    }
    const float btn_size = (local_rc.Height() > 1.0f)
        ? (std::min)(kSideButtonSizeDip, (std::max)(22.0f, local_rc.Height()))
        : kSideButtonSizeDip;
    const float y = (local_rc.Height() - btn_size) * 0.5f;
    return RectF::FromXYWH(0.0f, y, btn_size, btn_size);
}

RectF SliderControl::GetTrailingButtonRectLocal() const noexcept {
    if (!has_trailing_icon_) {
        return {};
    }
    const RectF local_rc = GetLocalBounds();
    if (visual_style_ == SliderVisualStyle::Capsule) {
        const float h = (std::max)(22.0f, local_rc.Height());
        return RectF::FromXYWH((std::max)(0.0f, local_rc.Width() - h), 0.0f, h, h);
    }
    const float btn_size = (local_rc.Height() > 1.0f)
        ? (std::min)(kSideButtonSizeDip, (std::max)(22.0f, local_rc.Height()))
        : kSideButtonSizeDip;
    const float y = (local_rc.Height() - btn_size) * 0.5f;
    return RectF::FromXYWH(
        (std::max)(0.0f, local_rc.Width() - btn_size),
        y,
        btn_size,
        btn_size);
}

RectF SliderControl::GetTrackBoundsLocal() const noexcept {
    const RectF local_rc = GetLocalBounds();
    if (visual_style_ == SliderVisualStyle::Capsule) {
        const float h = (std::max)(22.0f, local_rc.Height());
        const float w = (std::max)(h, local_rc.Width());
        return RectF::FromXYWH(0.0f, 0.0f, w, h);
    }
    const float btn_size = (local_rc.Height() > 1.0f)
        ? (std::min)(kSideButtonSizeDip, (std::max)(22.0f, local_rc.Height()))
        : kSideButtonSizeDip;
    const float icon_gap = (btn_size < kSideButtonSizeDip) ? 6.0f : 8.0f;
    const float left_inset = (has_leading_icon_ ? (btn_size + icon_gap) : 0.0f) + kThumbOuterRadiusDip;
    const float right_inset = (has_trailing_icon_ ? (btn_size + icon_gap) : 0.0f) + kThumbOuterRadiusDip;
    const float track_w = (std::max)(4.0f, local_rc.Width() - left_inset - right_inset);
    const float center_y = local_rc.Height() * 0.5f;
    return RectF::FromXYWH(
        left_inset,
        center_y - kTrackHeightDip * 0.5f,
        track_w,
        kTrackHeightDip);
}

PointF SliderControl::GetThumbCenterLocal() const noexcept {
    const RectF track_rc = GetTrackBoundsLocal();
    const float norm = GetNormalizedValue();
    return PointF{
        track_rc.left + track_rc.Width() * norm,
        track_rc.Center().y,
    };
}

SizeF SliderControl::Measure(const SizeF& available_size_dip) {
    const float w = (layout_constraint_.preferred_width_dip > 0.0f)
                        ? layout_constraint_.preferred_width_dip
                        : (std::max)(160.0f, available_size_dip.width);
    const float h = (layout_constraint_.preferred_height_dip > 0.0f)
                        ? layout_constraint_.preferred_height_dip
                        : 36.0f;
    desired_size_dip_ = layout_constraint_.ClampSize(SizeF{w, h});
    return desired_size_dip_;
}

void SliderControl::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty()) {
        const float margin = (visual_style_ == SliderVisualStyle::Standard) ? 4.0f : 1.0f;
        if (!GetWindowBounds().Inflate(margin, margin).Intersects(ctx.clip_rect_dip)) {
            return;
        }
    }

    const bool is_enabled = IsEffectivelyEnabled();
    const bool is_track_enabled = is_enabled && track_enabled_;
    const ColorRgba text_pri_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (text_pri_raw.r > 0.5f);

    // Modern Minimalist Capsule style: Fill-only GPU fast path (zero stroke tessellation)
    if (visual_style_ == SliderVisualStyle::Capsule) {
        const RectF track_rc = GetTrackBoundsLocal();
        const float radius = track_rc.Height() * 0.5f;
        const float norm = GetNormalizedValue();
        const bool active_fill = is_track_enabled && !muted_appearance_ && (norm > 0.001f);
        const float op = ctx.accumulated_opacity;

        // 1. Base capsule background (standalone frosted-glass card vs in-card recessed track)
        const bool hover_or_drag = is_track_enabled && (is_thumb_hovered_ || is_dragging_);
        const float disabled_dim = is_track_enabled ? 1.0f : 0.55f;
        ColorRgba base_col{};
        if (capsule_elevated_surface_) {
            if (is_dark_theme) {
                base_col = ColorRgba{1.0f, 1.0f, 1.0f, (hover_or_drag ? 0.122f : 0.080f) * disabled_dim * op};
            } else {
                base_col = ColorRgba{1.0f, 1.0f, 1.0f, (hover_or_drag ? 0.84f : 0.72f) * disabled_dim * op};
            }
        } else {
            const float base_alpha = is_dark_theme
                                         ? (hover_or_drag ? 0.14f : 0.10f)
                                         : (hover_or_drag ? 0.10f : 0.075f);
            base_col = is_dark_theme
                           ? ColorRgba{1.0f, 1.0f, 1.0f, base_alpha * disabled_dim * op}
                           : ColorRgba{0.0f, 0.0f, 0.0f, base_alpha * disabled_dim * op};
        }
        if (auto* base_brush = ctx.brushes->GetOrCreateSolidBrush(base_col)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(track_rc.left, track_rc.top, track_rc.right, track_rc.bottom),
                    radius,
                    radius),
                base_brush);
        }

        // 2. Filled capsule (solid Accent when active; subtle neutral memory bar when muted so level stays visible)
        const bool muted_memory_fill = is_track_enabled && muted_appearance_ && (norm > 0.001f);
        float fill_w = 0.0f;
        if (active_fill || muted_memory_fill) {
            const float min_pill_w = (std::min)(track_rc.Width(), track_rc.Height());
            fill_w = min_pill_w + norm * (std::max)(0.0f, track_rc.Width() - min_pill_w);
            ColorRgba fill_col{};
            if (active_fill) {
                fill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                fill_col.a *= (is_dragging_ ? 0.96f : 0.90f) * op;
            } else {
                fill_col = is_dark_theme
                               ? ColorRgba{1.0f, 1.0f, 1.0f, 0.15f * op}
                               : ColorRgba{0.0f, 0.0f, 0.0f, 0.11f * op};
            }
            if (auto* fill_brush = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
                const D2D1_ROUNDED_RECT fill_rrect = D2D1::RoundedRect(
                    D2D1::RectF(track_rc.left, track_rc.top, track_rc.left + fill_w, track_rc.bottom),
                    radius,
                    radius);
                ctx.dc->FillRoundedRectangle(fill_rrect, fill_brush);

                // 2b. Embedded real-time audio peak meter shimmer inside the active capsule
                // (direct FillRoundedRectangle when wide enough; pixel-snapped ALIASED scissor clip otherwise)
                if (active_fill && peak_meter_level_ > 0.005f) {
                    const float peak_w = std::clamp(fill_w * peak_meter_level_, 0.0f, fill_w);
                    if (peak_w > 0.5f) {
                        const ColorRgba peak_col{1.0f, 1.0f, 1.0f, 0.22f * op};
                        if (auto* peak_brush = ctx.brushes->GetOrCreateSolidBrush(peak_col)) {
                            if (peak_w >= radius * 2.0f) {
                                ctx.dc->FillRoundedRectangle(
                                    D2D1::RoundedRect(
                                        D2D1::RectF(track_rc.left, track_rc.top, track_rc.left + peak_w, track_rc.bottom),
                                        radius,
                                        radius),
                                    peak_brush);
                            } else {
                                const float scale = (ctx.scale_factor > 0.1f) ? ctx.scale_factor : 1.0f;
                                D2D1_MATRIX_3X2_F xf{};
                                ctx.dc->GetTransform(&xf);
                                const float cl = (std::floor((xf.dx + track_rc.left) * scale) / scale) - xf.dx;
                                const float ct = (std::floor((xf.dy + track_rc.top) * scale) / scale) - xf.dy;
                                const float cr = (std::round((xf.dx + track_rc.left + peak_w) * scale) / scale) - xf.dx;
                                const float cb = (std::ceil((xf.dy + track_rc.bottom) * scale) / scale) - xf.dy;
                                if (cr > cl) {
                                    ctx.dc->PushAxisAlignedClip(
                                        D2D1::RectF(cl, ct, cr, cb),
                                        D2D1_ANTIALIAS_MODE_ALIASED);
                                    ctx.dc->FillRoundedRectangle(fill_rrect, peak_brush);
                                    ctx.dc->PopAxisAlignedClip();
                                }
                            }
                        }
                    }
                }
            }
        }

        const ColorRgba accent_txt_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText);
        const float cap_inset = (track_rc.Height() >= 34.0f) ? 5.0f : 3.0f;
        const float glyph_sz = (track_rc.Height() >= 34.0f) ? 15.5f : 14.0f;

        // 3. Embedded leading icon (inside left circular cap of capsule)
        if (has_leading_icon_) {
            const RectF lead_rc = GetLeadingButtonRectLocal();
            if (leading_icon_clickable_ && is_track_enabled && (is_leading_hovered_ || is_leading_pressed_)) {
                ColorRgba ov{};
                if (active_fill) {
                    ov = accent_txt_raw.WithAlpha((is_leading_pressed_ ? 0.24f : 0.15f) * op);
                } else {
                    ov = is_dark_theme
                             ? ColorRgba{1.0f, 1.0f, 1.0f, (is_leading_pressed_ ? 0.20f : 0.13f) * op}
                             : ColorRgba{0.0f, 0.0f, 0.0f, (is_leading_pressed_ ? 0.14f : 0.09f) * op};
                }
                if (auto* ov_b = ctx.brushes->GetOrCreateSolidBrush(ov)) {
                    const float r_in = (std::max)(6.0f, radius - cap_inset);
                    ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CircleFill, lead_rc, ov_b, r_in * 2.0f);
                }
            }
            const ColorRgba icon_col = active_fill
                                           ? accent_txt_raw.WithAlpha(op)
                                           : ctx.brushes->GetBrushColor(is_track_enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled)
                                                 .WithAlpha(op);
            if (auto* icon_b = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, leading_glyph_, lead_rc, icon_b, glyph_sz);
            }
        }

        // 4. Right-aligned inline value text (dual-pass clip across active fill boundary for crisp contrast at 85%-96%)
        const float val_vis_opacity = inline_value_only_on_interact_ ? inline_value_opacity_ : 1.0f;
        if (show_inline_value_text_ && val_vis_opacity > 0.01f) {
            const std::wstring val_str = value_formatter_
                                             ? value_formatter_(value_)
                                             : (std::to_wstring(static_cast<int32_t>(std::lround(value_))) + L"%");
            const float txt_op = val_vis_opacity * op;
            const ColorRgba on_fill_col = accent_txt_raw.WithAlpha(0.95f * txt_op);
            const ColorRgba off_fill_col = ctx.brushes
                                               ->GetBrushColor(is_track_enabled ? ThemeBrushRole::TextSecondary : ThemeBrushRole::TextDisabled)
                                               .WithAlpha(txt_op);
            auto* fmt = ctx.brushes->GetOrCreateTextFormat(
                L"",
                11.5f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_TRAILING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            const float right_pad = (track_rc.Height() >= 34.0f) ? 12.0f : 9.0f;
            const RectF txt_rc = RectF::FromXYWH(track_rc.right - 36.0f - right_pad, track_rc.top, 36.0f, track_rc.Height());
            if (auto layout = ctx.brushes->CreateTextLayout(val_str, fmt, txt_rc.Width(), txt_rc.Height(), false)) {
                const float split_x = track_rc.left + fill_w - 1.0f;
                if (!active_fill || split_x <= txt_rc.left) {
                    if (auto* txt_b = ctx.brushes->GetOrCreateSolidBrush(off_fill_col)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(txt_rc.left, txt_rc.top), layout.Get(), txt_b);
                    }
                } else if (split_x >= txt_rc.right) {
                    if (auto* txt_b = ctx.brushes->GetOrCreateSolidBrush(on_fill_col)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(txt_rc.left, txt_rc.top), layout.Get(), txt_b);
                    }
                } else {
                    const float scale = (ctx.scale_factor > 0.1f) ? ctx.scale_factor : 1.0f;
                    D2D1_MATRIX_3X2_F txf{};
                    ctx.dc->GetTransform(&txf);
                    const float tl = (std::floor((txf.dx + txt_rc.left) * scale) / scale) - txf.dx;
                    const float tt = (std::floor((txf.dy + txt_rc.top) * scale) / scale) - txf.dy;
                    const float tr = (std::ceil((txf.dx + txt_rc.right) * scale) / scale) - txf.dx;
                    const float tb = (std::ceil((txf.dy + txt_rc.bottom) * scale) / scale) - txf.dy;
                    const float sx = std::clamp(
                        (std::round((txf.dx + split_x) * scale) / scale) - txf.dx, tl, tr);
                    if (sx > tl) {
                        if (auto* on_b = ctx.brushes->GetOrCreateSolidBrush(on_fill_col)) {
                            ctx.dc->PushAxisAlignedClip(
                                D2D1::RectF(tl, tt, sx, tb),
                                D2D1_ANTIALIAS_MODE_ALIASED);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(txt_rc.left, txt_rc.top), layout.Get(), on_b);
                            ctx.dc->PopAxisAlignedClip();
                        }
                    }
                    if (tr > sx) {
                        if (auto* off_b = ctx.brushes->GetOrCreateSolidBrush(off_fill_col)) {
                            ctx.dc->PushAxisAlignedClip(
                                D2D1::RectF(sx, tt, tr, tb),
                                D2D1_ANTIALIAS_MODE_ALIASED);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(txt_rc.left, txt_rc.top), layout.Get(), off_b);
                            ctx.dc->PopAxisAlignedClip();
                        }
                    }
                }
            }
        }

        // 5. Embedded trailing circular button inside right cap (cross-fades cleanly when transient '%' readout is active)
        const float trail_vis = (show_inline_value_text_ && inline_value_only_on_interact_)
                                    ? std::clamp(1.0f - val_vis_opacity, 0.0f, 1.0f)
                                    : 1.0f;
        if (has_trailing_icon_ && trail_vis > 0.01f) {
            const RectF trail_rc = GetTrailingButtonRectLocal();
            const PointF tr_ctr = trail_rc.Center();
            const float tr_r = (std::max)(6.0f, radius - cap_inset);
            const bool trail_on_fill = active_fill && (fill_w >= tr_ctr.x);
            const float eff_op = trail_vis * op;

            ColorRgba tr_bg{};
            if (trail_on_fill) {
                const float a = (is_enabled && is_trailing_pressed_)
                                    ? 0.28f
                                    : ((is_enabled && is_trailing_hovered_) ? 0.20f : 0.12f);
                tr_bg = accent_txt_raw.WithAlpha(a * eff_op);
            } else if (is_dark_theme) {
                const float a = (is_enabled && is_trailing_pressed_)
                                    ? 0.22f
                                    : ((is_enabled && is_trailing_hovered_) ? 0.15f : 0.075f);
                tr_bg = ColorRgba{1.0f, 1.0f, 1.0f, a * eff_op};
            } else {
                const float a = (is_enabled && is_trailing_pressed_)
                                    ? 0.16f
                                    : ((is_enabled && is_trailing_hovered_) ? 0.105f : 0.055f);
                tr_bg = ColorRgba{0.0f, 0.0f, 0.0f, a * eff_op};
            }
            if (auto* tr_b = ctx.brushes->GetOrCreateSolidBrush(tr_bg)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CircleFill, trail_rc, tr_b, tr_r * 2.0f);
            }

            ColorRgba tr_fg{};
            if (trail_on_fill) {
                tr_fg = accent_txt_raw.WithAlpha(0.96f * eff_op);
            } else if (!is_enabled) {
                tr_fg = ctx.brushes->GetBrushColor(ThemeBrushRole::TextDisabled).WithAlpha(eff_op);
            } else {
                tr_fg = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary)
                            .WithAlpha((is_trailing_hovered_ ? 0.98f : 0.84f) * eff_op);
            }
            if (auto* tr_fg_b = ctx.brushes->GetOrCreateSolidBrush(tr_fg)) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    trailing_glyph_,
                    trail_rc,
                    tr_fg_b,
                    (track_rc.Height() >= 34.0f) ? 14.5f : 13.5f);
            }
        }

        // 6. Keyboard focus ring (only when focused via keyboard navigation)
        if (IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
            ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * op);
            if (auto* fb = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                const float focus_r = (std::max)(0.0f, radius - 0.75f);
                ctx.dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            track_rc.left + 0.75f,
                            track_rc.top + 0.75f,
                            track_rc.right - 0.75f,
                            track_rc.bottom - 0.75f),
                        focus_r,
                        focus_r),
                    fb,
                    1.5f);
            }
        }
        return;
    }

    const ColorRgba lead_fg_color = ctx.brushes->GetBrushColor(
        is_track_enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled)
                                        .WithAlpha(ctx.accumulated_opacity);
    const ColorRgba trail_fg_color = ctx.brushes->GetBrushColor(
        is_enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled)
                                         .WithAlpha(ctx.accumulated_opacity);

    auto draw_side_button = [&](const RectF& rc,
                                FluentIconGlyph glyph,
                                bool hovered,
                                bool pressed,
                                bool clickable,
                                bool btn_enabled,
                                const ColorRgba& icon_fg) {
        if (rc.IsEmpty()) {
            return;
        }
        if (clickable && btn_enabled && (hovered || pressed)) {
            const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
                D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f);
            ColorRgba ov = pressed
                               ? ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay)
                               : ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            ov.a *= ctx.accumulated_opacity;
            if (auto* b = ctx.brushes->GetOrCreateSolidBrush(ov)) {
                ctx.dc->FillRoundedRectangle(rrect, b);
            }
        }
        if (auto* fg_brush = ctx.brushes->GetOrCreateSolidBrush(icon_fg)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, glyph, rc, fg_brush, 16.0f);
        }
    };

    if (has_leading_icon_) {
        draw_side_button(
            GetLeadingButtonRectLocal(),
            leading_glyph_,
            is_leading_hovered_,
            is_leading_pressed_,
            leading_icon_clickable_,
            is_track_enabled,
            lead_fg_color);
    }
    if (has_trailing_icon_) {
        draw_side_button(
            GetTrailingButtonRectLocal(),
            trailing_glyph_,
            is_trailing_hovered_,
            is_trailing_pressed_,
            true,
            is_enabled,
            trail_fg_color);
    }

    // Track (Crisp pixel-snapped capsule: Active Accent on left, subtle translucent track on right)
    const RectF track_rc = GetTrackBoundsLocal();
    const PointF thumb_center = GetThumbCenterLocal();

    const float track_h = (std::max)(2.0f, LayoutEngine::SnapDipToPixel(kTrackHeightDip, ctx.dpi));
    const float track_top = LayoutEngine::SnapDipToPixel(track_rc.Center().y - track_h * 0.5f, ctx.dpi);
    const float track_bottom = track_top + track_h;
    const float track_radius = track_h * 0.5f;

    if (thumb_center.x < track_rc.right - 0.5f) {
        const float inactive_left = (thumb_center.x > track_rc.left + 0.5f) ? thumb_center.x : track_rc.left;
        const D2D1_ROUNDED_RECT inactive_rrect = D2D1::RoundedRect(
            D2D1::RectF(inactive_left, track_top, track_rc.right, track_bottom),
            track_radius,
            track_radius);
        const bool active_hover = is_track_enabled && (is_thumb_hovered_ || is_dragging_);
        float inactive_alpha = is_dark_theme
                                   ? (active_hover ? 0.20f : 0.15f)
                                   : (active_hover ? 0.17f : 0.13f);
        if (!is_track_enabled) {
            inactive_alpha *= 0.5f;
        }
        const ColorRgba inactive_col = is_dark_theme
                                           ? ColorRgba{1.0f, 1.0f, 1.0f, inactive_alpha * ctx.accumulated_opacity}
                                           : ColorRgba{0.0f, 0.0f, 0.0f, inactive_alpha * ctx.accumulated_opacity};
        if (auto* inactive_brush = ctx.brushes->GetOrCreateSolidBrush(inactive_col)) {
            ctx.dc->FillRoundedRectangle(inactive_rrect, inactive_brush);
        }
    }

    if (thumb_center.x > track_rc.left + 0.5f) {
        const D2D1_ROUNDED_RECT active_rrect = D2D1::RoundedRect(
            D2D1::RectF(track_rc.left, track_top, thumb_center.x, track_bottom),
            track_radius,
            track_radius);
        const bool show_accent = is_track_enabled && !muted_appearance_;
        ColorRgba active_col = ctx.brushes->GetBrushColor(
            show_accent ? ThemeBrushRole::Accent : ThemeBrushRole::TextDisabled)
                                   .WithAlpha(ctx.accumulated_opacity);
        if (auto* active_brush = ctx.brushes->GetOrCreateSolidBrush(active_col)) {
            ctx.dc->FillRoundedRectangle(active_rrect, active_brush);
        }

        // Embedded real-time audio peak meter pulse inside the active 4 DIP track (FillRectangle: zero extra curve tessellation)
        if (show_accent && peak_meter_level_ > 0.005f) {
            const float active_w = thumb_center.x - track_rc.left;
            const float peak_w = std::clamp(active_w * peak_meter_level_, 0.0f, active_w);
            if (peak_w > 0.5f) {
                const ColorRgba peak_col{
                    1.0f,
                    1.0f,
                    1.0f,
                    (is_dark_theme ? 0.55f : 0.45f) * ctx.accumulated_opacity};
                if (auto* peak_brush = ctx.brushes->GetOrCreateSolidBrush(peak_col)) {
                    ctx.dc->FillRectangle(
                        D2D1::RectF(track_rc.left, track_top, track_rc.left + peak_w, track_bottom),
                        peak_brush);
                }
            }
        }
    }

    // Thumb (Modern Minimalist Single-Layer Crisp Pearl)
    const float thumb_r = !is_track_enabled
                              ? 5.5f
                              : (is_dragging_
                                     ? kThumbRadiusDragDip
                                     : (is_thumb_hovered_ ? kThumbRadiusHoverDip : kThumbRadiusRestDip));

    if (is_track_enabled && is_dragging_) {
        const ColorRgba halo_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                                       .WithAlpha(0.18f * ctx.accumulated_opacity);
        if (auto* halo_brush = ctx.brushes->GetOrCreateSolidBrush(halo_col)) {
            ctx.dc->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(thumb_center.x, thumb_center.y), thumb_r + 3.5f, thumb_r + 3.5f),
                halo_brush);
        }
    }

    if (is_track_enabled) {
        const ColorRgba shadow_col{
            0.0f,
            0.0f,
            0.0f,
            (is_dark_theme ? 0.28f : 0.10f) * ctx.accumulated_opacity};
        if (auto* shadow_brush = ctx.brushes->GetOrCreateSolidBrush(shadow_col)) {
            ctx.dc->FillEllipse(
                D2D1::Ellipse(
                    D2D1::Point2F(thumb_center.x, thumb_center.y + 1.0f),
                    thumb_r + 0.5f,
                    thumb_r + 0.5f),
                shadow_brush);
        }
    }

    // CircleFill (0xEA3B) glyph-atlas thumb (zero FillEllipse/DrawEllipse tessellation so
    // Volume Mixer with 5+ simultaneous sliders stays well below Adreno's ~20-curve dynamic VB cliff)
    const RectF thumb_box = RectF::FromXYWH(
        thumb_center.x - (thumb_r + 4.0f),
        thumb_center.y - (thumb_r + 4.0f),
        (thumb_r + 4.0f) * 2.0f,
        (thumb_r + 4.0f) * 2.0f);
    if (is_track_enabled) {
        const float ring_expand = IsFocused() ? 1.5f : 1.0f;
        ColorRgba border_col = IsFocused()
                                   ? ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                                         .WithAlpha(0.85f * ctx.accumulated_opacity)
                                   : ColorRgba{
                                         0.0f,
                                         0.0f,
                                         0.0f,
                                         (is_dark_theme ? 0.22f : 0.16f) * ctx.accumulated_opacity};
        if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc, FluentIconGlyph::CircleFill, thumb_box, border_brush, (thumb_r + ring_expand) * 2.0f);
        }
    }

    ColorRgba thumb_col = !is_track_enabled
                              ? (is_dark_theme
                                     ? ColorRgba{0.45f, 0.46f, 0.49f, ctx.accumulated_opacity}
                                     : ColorRgba{0.76f, 0.77f, 0.80f, ctx.accumulated_opacity})
                              : (is_dark_theme
                                     ? ColorRgba{0.97f, 0.98f, 0.99f, ctx.accumulated_opacity}
                                     : ColorRgba{1.0f, 1.0f, 1.0f, ctx.accumulated_opacity});
    if (auto* thumb_brush = ctx.brushes->GetOrCreateSolidBrush(thumb_col)) {
        ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CircleFill, thumb_box, thumb_brush, thumb_r * 2.0f);
    }
}

void SliderControl::OnPaintOverlay(const PaintContext& ctx) {
    // Real-time floating value bubble while dragging (disabled in Capsule style where inline text is shown)
    if (visual_style_ == SliderVisualStyle::Capsule || !is_dragging_ || !show_value_bubble_ || !ctx.IsValid()) {
        return;
    }

    std::wstring val_str = value_formatter_
                               ? value_formatter_(value_)
                               : std::to_wstring(static_cast<int32_t>(std::lround(value_)));

    const RectF local_rc = GetLocalBounds();
    const PointF thumb_center = GetThumbCenterLocal();
    const float bubble_w = (std::max)(34.0f, static_cast<float>(val_str.size()) * 7.2f + 12.0f);
    constexpr float kBubbleH = 22.0f;
    float bubble_y = thumb_center.y - kThumbOuterRadiusDip - kBubbleH - 6.0f;
    if (GetWindowBounds().top + bubble_y < 2.0f) {
        bubble_y = thumb_center.y + kThumbOuterRadiusDip + 6.0f;
    }
    const float min_left = -8.0f;
    const float max_left = (std::max)(min_left, local_rc.Width() + 8.0f - bubble_w);
    const float bubble_left = std::clamp(thumb_center.x - bubble_w * 0.5f, min_left, max_left);
    const RectF bubble_rc = RectF::FromXYWH(bubble_left, bubble_y, bubble_w, kBubbleH);
    if (!ctx.clip_rect_dip.IsEmpty()) {
        const RectF win_bounds = GetWindowBounds();
        const RectF win_bubble = bubble_rc.Offset(win_bounds.left, win_bounds.top).Inflate(1.5f, 1.5f);
        if (!win_bubble.Intersects(ctx.clip_rect_dip)) {
            return;
        }
    }

    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
    const ColorRgba bg_col = is_dark_theme
                                 ? ColorRgba{0.17f, 0.18f, 0.21f, 0.96f * ctx.accumulated_opacity}
                                 : ColorRgba{0.99f, 0.99f, 1.0f, 0.96f * ctx.accumulated_opacity};
    const ColorRgba border_col = is_dark_theme
                                     ? ColorRgba{1.0f, 1.0f, 1.0f, 0.12f * ctx.accumulated_opacity}
                                     : ColorRgba{0.0f, 0.0f, 0.0f, 0.10f * ctx.accumulated_opacity};
    const ColorRgba text_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary)
                                   .WithAlpha(ctx.accumulated_opacity);

    if (auto* bg_b = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(bubble_rc.left, bubble_rc.top, bubble_rc.right, bubble_rc.bottom),
                6.0f,
                6.0f),
            bg_b);
    }
    if (auto* bd_b = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
        ctx.dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(
                    bubble_rc.left + 0.5f,
                    bubble_rc.top + 0.5f,
                    bubble_rc.right - 0.5f,
                    bubble_rc.bottom - 0.5f),
                5.5f,
                5.5f),
            bd_b,
            1.0f);
    }

    auto* fmt = ctx.brushes->GetOrCreateTextFormat(
        L"",
        11.5f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    auto layout = ctx.brushes->CreateTextLayout(val_str, fmt, bubble_rc.Width(), bubble_rc.Height(), false);
    if (layout) {
        if (auto* txt_b = ctx.brushes->GetOrCreateSolidBrush(text_col)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(bubble_rc.left, bubble_rc.top),
                layout.Get(),
                txt_b,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }
}

void SliderControl::CancelInlineValueFade() noexcept {
    if (inline_value_anim_ != kInvalidAnimationHandle) {
        if (WidgetHost* host = GetHost()) {
            host->GetAnimations().Cancel(inline_value_anim_, false);
        }
        inline_value_anim_ = kInvalidAnimationHandle;
    }
}

void SliderControl::ShowInlineValueTransient(bool hold_until_drag_end, float hold_ms) {
    if (!inline_value_only_on_interact_ || !show_inline_value_text_) {
        return;
    }
    CancelInlineValueFade();
    inline_value_opacity_ = 1.0f;
    Invalidate();
    if (hold_until_drag_end) {
        return;
    }
    if (WidgetHost* host = GetHost()) {
        std::weak_ptr<Widget> weak_self = weak_from_this();
        inline_value_anim_ = host->GetAnimations().StartPacedFloat(
            1.0f,
            0.0f,
            180.0f,
            EasingType::EaseOutQuad,
            1.0f / 255.0f,
            [weak_self](float v) {
                if (auto sp = weak_self.lock()) {
                    auto* self = static_cast<SliderControl*>(sp.get());
                    self->inline_value_opacity_ = v;
                    self->Invalidate();
                }
            },
            [weak_self](bool completed_naturally) {
                if (auto sp = weak_self.lock()) {
                    auto* self = static_cast<SliderControl*>(sp.get());
                    self->inline_value_anim_ = kInvalidAnimationHandle;
                    if (completed_naturally && self->inline_value_opacity_ > 0.001f) {
                        self->inline_value_opacity_ = 0.0f;
                        self->Invalidate();
                    }
                }
            },
            hold_ms);
    } else {
        inline_value_opacity_ = 0.0f;
    }
}

void SliderControl::UpdateValueFromTrackX(float local_x_dip, bool from_user) {
    const RectF track_rc = GetTrackBoundsLocal();
    if (visual_style_ == SliderVisualStyle::Capsule) {
        const float min_pill_w = (std::min)(track_rc.Width(), track_rc.Height());
        const float usable_w = (std::max)(1.0f, track_rc.Width() - min_pill_w);
        const float ratio = std::clamp((local_x_dip - (track_rc.left + min_pill_w * 0.5f)) / usable_w, 0.0f, 1.0f);
        const float next_val = min_value_ + ratio * (max_value_ - min_value_);
        SetValue(next_val, true, from_user);
        return;
    }
    const float w = (std::max)(1.0f, track_rc.Width());
    const float ratio = std::clamp((local_x_dip - track_rc.left) / w, 0.0f, 1.0f);
    const float next_val = min_value_ + ratio * (max_value_ - min_value_);
    SetValue(next_val, true, from_user);
}

void SliderControl::OnMouseMove(MouseEvent& event) {
    if (is_dragging_) {
        UpdateValueFromTrackX(event.local_pos_dip.x, true);
        event.handled = true;
        return;
    }

    const bool lead_hov = has_leading_icon_ && leading_icon_clickable_ &&
                          GetLeadingButtonRectLocal().Contains(event.local_pos_dip);
    const bool trail_hov = IsTrailingButtonInteractive() &&
                           GetTrailingButtonRectLocal().Contains(event.local_pos_dip);

    const RectF track_rc = GetTrackBoundsLocal();
    const float interactive_pad = kThumbOuterRadiusDip + 4.0f;
    const bool thumb_hov = !lead_hov && !trail_hov &&
                           GetLocalBounds().Contains(event.local_pos_dip) &&
                           event.local_pos_dip.x >= (track_rc.left - interactive_pad) &&
                           event.local_pos_dip.x <= (track_rc.right + interactive_pad);

    if (lead_hov != is_leading_hovered_ ||
        trail_hov != is_trailing_hovered_ ||
        thumb_hov != is_thumb_hovered_) {
        is_leading_hovered_ = lead_hov;
        is_trailing_hovered_ = trail_hov;
        is_thumb_hovered_ = thumb_hov;
        Invalidate();
    }
}

void SliderControl::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (is_leading_hovered_ || is_trailing_hovered_ || is_thumb_hovered_) {
        is_leading_hovered_ = false;
        is_trailing_hovered_ = false;
        is_thumb_hovered_ = false;
        Invalidate();
    }
}

void SliderControl::OnMouseDown(MouseEvent& event) {
    if (!IsEffectivelyEnabled() || event.button != MouseButton::Left) {
        return;
    }

    if (IsTrailingButtonInteractive() && GetTrailingButtonRectLocal().Contains(event.local_pos_dip)) {
        is_trailing_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    if (!track_enabled_) {
        return;
    }

    if (has_leading_icon_ && leading_icon_clickable_ &&
        GetLeadingButtonRectLocal().Contains(event.local_pos_dip)) {
        is_leading_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    is_dragging_ = true;
    CaptureMouse();
    ShowInlineValueTransient(true);
    UpdateValueFromTrackX(event.local_pos_dip.x, true);
    Invalidate();
    event.handled = true;
}

void SliderControl::OnMouseUp(MouseEvent& event) {
    if (event.button != MouseButton::Left) {
        return;
    }

    auto self_guard = weak_from_this().lock();

    if (is_leading_pressed_) {
        is_leading_pressed_ = false;
        ReleaseMouseCapture();
        Invalidate();
        if (IsEffectivelyEnabled() && track_enabled_ &&
            GetLeadingButtonRectLocal().Contains(event.local_pos_dip) &&
            on_leading_clicked_) {
            auto cb = on_leading_clicked_;
            cb(this);
        }
        event.handled = true;
        return;
    }

    if (is_trailing_pressed_) {
        is_trailing_pressed_ = false;
        ReleaseMouseCapture();
        Invalidate();
        if (IsEffectivelyEnabled() &&
            GetTrailingButtonRectLocal().Contains(event.local_pos_dip) &&
            on_trailing_clicked_) {
            auto cb = on_trailing_clicked_;
            cb(this);
        }
        event.handled = true;
        return;
    }

    if (is_dragging_) {
        // Invalidate while is_dragging_ is still true so the disappearing value bubble rect is cleared
        Invalidate();
        is_dragging_ = false;
        ReleaseMouseCapture();
        ShowInlineValueTransient(false, 420.0f);
        event.handled = true;
    }
}

void SliderControl::OnMouseCaptureLost() {
    if (is_dragging_ || is_leading_pressed_ || is_trailing_pressed_) {
        const bool was_dragging = is_dragging_;
        // Invalidate before clearing is_dragging_ so any active value bubble overhang is erased
        Invalidate();
        is_dragging_ = false;
        is_leading_pressed_ = false;
        is_trailing_pressed_ = false;
        if (was_dragging) {
            ShowInlineValueTransient(false, 420.0f);
        }
    }
}

void SliderControl::OnMouseWheel(MouseEvent& event) {
    if (!IsEffectivelyEnabled() || !track_enabled_) {
        return;
    }
    SetValue(value_ + event.wheel_delta * wheel_step_, true, true);
    ShowInlineValueTransient(false, 800.0f);
    event.handled = true;
}

void SliderControl::OnKeyDown(KeyEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    auto mark_kb = [this]() {
        if (auto* host = GetHost()) {
            host->SetFocusFromKeyboard(true);
        }
    };
    if (event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN) {
        mark_kb();
        const bool shift_held = HasKeyModifier(event.modifiers, KeyModifiers::Shift);
        if (event.virtual_key == VK_RETURN && shift_held && has_trailing_icon_ && on_trailing_clicked_) {
            auto cb = on_trailing_clicked_;
            cb(this);
        } else if (has_leading_icon_ && leading_icon_clickable_ && track_enabled_ && on_leading_clicked_) {
            auto cb = on_leading_clicked_;
            cb(this);
        }
        event.handled = true;
        return;
    }
    if (!track_enabled_) {
        return;
    }
    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_DOWN) {
        mark_kb();
        SetValue(value_ - wheel_step_, true, true);
        ShowInlineValueTransient(false, 800.0f);
        event.handled = true;
    } else if (event.virtual_key == VK_RIGHT || event.virtual_key == VK_UP) {
        mark_kb();
        SetValue(value_ + wheel_step_, true, true);
        ShowInlineValueTransient(false, 800.0f);
        event.handled = true;
    } else if (event.virtual_key == VK_HOME) {
        mark_kb();
        SetValue(min_value_, true, true);
        ShowInlineValueTransient(false, 800.0f);
        event.handled = true;
    } else if (event.virtual_key == VK_END) {
        mark_kb();
        SetValue(max_value_, true, true);
        ShowInlineValueTransient(false, 800.0f);
        event.handled = true;
    }
}

} // namespace liteshell::ui
