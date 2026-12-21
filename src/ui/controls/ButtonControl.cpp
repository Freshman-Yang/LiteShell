#include "os/pch.h"
#include "ui/controls/ButtonControl.h"
#include "ui/LayoutEngine.h"

namespace liteshell::ui {

ButtonControl::ButtonControl(std::wstring text, ButtonVisualStyle style)
    : text_(std::move(text)),
      visual_style_(style),
      content_layout_(text_.empty() ? ButtonContentLayout::IconOnly : ButtonContentLayout::TextOnly) {
    corner_radius_dip_ = 6.0f;
    focusable_ = true;
    cursor_ = CursorType::Arrow;
    layout_constraint_.padding = ThicknessF{12.0f, 6.0f};
    layout_constraint_.min_height_dip = 32.0f;
}

void ButtonControl::SetText(std::wstring text) {
    if (text_ == text) {
        return;
    }
    text_ = std::move(text);
    if (!text_.empty() && content_layout_ == ButtonContentLayout::IconOnly) {
        content_layout_ = (has_icon_glyph_ || icon_bitmap_ != nullptr)
                              ? ButtonContentLayout::IconAndTextHorizontal
                              : ButtonContentLayout::TextOnly;
    }
    Invalidate();
}

void ButtonControl::SetSubText(std::wstring sub_text) {
    if (sub_text_ != sub_text) {
        sub_text_ = std::move(sub_text);
        Invalidate();
    }
}

void ButtonControl::SetIconGlyph(FluentIconGlyph glyph, float icon_size_dip) {
    icon_glyph_ = glyph;
    has_icon_glyph_ = true;
    icon_size_dip_ = (std::max)(8.0f, icon_size_dip);
    if (content_layout_ == ButtonContentLayout::TextOnly) {
        content_layout_ = text_.empty()
                              ? ButtonContentLayout::IconOnly
                              : ButtonContentLayout::IconAndTextHorizontal;
    }
    Invalidate();
}

void ButtonControl::SetIconBitmap(ID2D1Bitmap1* bitmap, float icon_size_dip) {
    icon_bitmap_ = bitmap;
    icon_size_dip_ = (std::max)(8.0f, icon_size_dip);
    if (bitmap != nullptr && content_layout_ == ButtonContentLayout::TextOnly) {
        content_layout_ = text_.empty()
                              ? ButtonContentLayout::IconOnly
                              : ButtonContentLayout::IconAndTextHorizontal;
    }
    Invalidate();
}

void ButtonControl::SetVisualStyle(ButtonVisualStyle style) {
    if (visual_style_ != style) {
        visual_style_ = style;
        Invalidate();
    }
}

void ButtonControl::SetContentLayout(ButtonContentLayout layout) {
    if (content_layout_ != layout) {
        content_layout_ = layout;
        Invalidate();
    }
}

void ButtonControl::SetBottomIndicatorWidth(float width_dip, bool use_accent_color) {
    bottom_indicator_width_dip_ = (std::max)(0.0f, width_dip);
    bottom_indicator_accent_ = use_accent_color;
    Invalidate();
}

SizeF ButtonControl::Measure(const SizeF& available_size_dip) {
    (void)available_size_dip;

    const float pad_h = layout_constraint_.padding.Horizontal();
    const float pad_v = layout_constraint_.padding.Vertical();
    const bool has_icon =
        battery_icon_snapshot_.has_value() || has_icon_glyph_ || (icon_bitmap_ != nullptr);
    const float eff_icon_w =
        (battery_icon_snapshot_.has_value() && custom_icon_width_dip_ > 0.0f)
            ? custom_icon_width_dip_
            : icon_size_dip_;
    const bool has_text = !text_.empty();

    float content_w = 0.0f;
    float content_h = 0.0f;

    const float approx_text_w = static_cast<float>(text_.size()) * 8.5f;
    const float approx_text_h = 20.0f;

    switch (content_layout_) {
        case ButtonContentLayout::IconOnly:
            content_w = eff_icon_w;
            content_h = icon_size_dip_;
            break;
        case ButtonContentLayout::TextOnly:
            content_w = approx_text_w;
            content_h = approx_text_h;
            break;
        case ButtonContentLayout::IconAndTextVertical:
            content_w = (std::max)(eff_icon_w, approx_text_w);
            content_h = icon_size_dip_ + (has_text ? (icon_text_gap_dip_ + approx_text_h) : 0.0f);
            break;
        case ButtonContentLayout::IconAndTextHorizontal:
        default:
            content_w = (has_icon ? eff_icon_w : 0.0f) +
                        ((has_icon && has_text) ? icon_text_gap_dip_ : 0.0f) +
                        (has_text ? approx_text_w : 0.0f);
            content_h = (std::max)(icon_size_dip_, approx_text_h);
            break;
    }

    const float w = (layout_constraint_.preferred_width_dip >= 0.0f)
                        ? layout_constraint_.preferred_width_dip
                        : (content_w + pad_h);
    const float h = (layout_constraint_.preferred_height_dip >= 0.0f)
                        ? layout_constraint_.preferred_height_dip
                        : (content_h + pad_v);

    desired_size_dip_ = layout_constraint_.ClampSize(SizeF{w, h});
    return desired_size_dip_;
}

void ButtonControl::OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) {
    if (HasWidgetState(new_flags, WidgetStateFlags::Disabled)) {
        left_pressed_ = false;
        right_pressed_ = false;
    }
    const bool was_hovered = HasWidgetState(old_flags, WidgetStateFlags::Hovered);
    const bool now_hovered = HasWidgetState(new_flags, WidgetStateFlags::Hovered);

    if (was_hovered != now_hovered) {
        const float target = now_hovered ? 1.0f : 0.0f;
        if (auto* host = GetHost()) {
            if (hover_anim_handle_ != kInvalidAnimationHandle) {
                host->GetAnimations().Cancel(hover_anim_handle_);
                hover_anim_handle_ = kInvalidAnimationHandle;
            }
            const bool host_visible =
                (host->GetHwnd() == nullptr || ::IsWindowVisible(host->GetHwnd()) != FALSE);
            if (IsEffectivelyVisible() && host_visible) {
                hover_anim_handle_ = host->GetAnimations().StartPacedFloat(
                    hover_progress_,
                    target,
                    110.0f,
                    EasingType::EaseOutCubic,
                    1.0f / 255.0f,
                    [this](float val) {
                        hover_progress_ = val;
                        Invalidate();
                    },
                    [this](bool) {
                        hover_anim_handle_ = kInvalidAnimationHandle;
                    },
                    0.0f,
                    reinterpret_cast<uint64_t>(this));
                return;
            }
        }
        hover_progress_ = target;
    }
}

void ButtonControl::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local_rc = GetLocalBounds();
    if (local_rc.IsEmpty()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(1.0f, 1.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    const bool is_enabled = IsEffectivelyEnabled();
    const bool is_hovered = IsHovered() && is_enabled;
    if (hover_anim_handle_ != kInvalidAnimationHandle) {
        auto* host = GetHost();
        if (host == nullptr || !host->GetAnimations().IsRunning(hover_anim_handle_)) {
            hover_anim_handle_ = kInvalidAnimationHandle;
            hover_progress_ = is_hovered ? 1.0f : 0.0f;
        }
    } else {
        hover_progress_ = is_hovered ? 1.0f : 0.0f;
    }
    const bool is_pressed = IsPressed() && is_enabled;
    const bool is_checked = IsChecked() || IsSelected();
    const bool is_focused = IsFocused();

    const float radius = (visual_style_ == ButtonVisualStyle::Capsule)
                             ? (local_rc.Height() * 0.5f)
                             : corner_radius_dip_;

    const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
        D2D1::RectF(local_rc.left, local_rc.top, local_rc.right, local_rc.bottom),
        radius,
        radius);

    // 1. Background & Border
    ColorRgba bg_color{0.0f, 0.0f, 0.0f, 0.0f};
    ColorRgba border_color{0.0f, 0.0f, 0.0f, 0.0f};
    ThemeBrushRole fg_role = is_enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled;

    if (visual_style_ == ButtonVisualStyle::Accent || (is_toggle_ && is_checked)) {
        bg_color = is_pressed
                       ? ctx.brushes->GetBrushColor(ThemeBrushRole::AccentDark)
                       : LerpColor(
                             ctx.brushes->GetBrushColor(ThemeBrushRole::Accent),
                             ctx.brushes->GetBrushColor(ThemeBrushRole::AccentLight),
                             hover_progress_ * 0.45f);
        fg_role = ThemeBrushRole::AccentText;
    } else if (visual_style_ == ButtonVisualStyle::Danger && (hover_progress_ > 0.01f || is_pressed)) {
        bg_color = ctx.brushes->GetBrushColor(ThemeBrushRole::Danger)
                       .WithAlpha(is_pressed ? 0.85f : (0.92f * hover_progress_));
        if (hover_progress_ > 0.4f || is_pressed) {
            fg_role = ThemeBrushRole::White;
        }
    } else if (visual_style_ == ButtonVisualStyle::Standard || visual_style_ == ButtonVisualStyle::Capsule) {
        const ColorRgba base_surf = ctx.brushes->GetBrushColor(ThemeBrushRole::BgSurface);
        const ColorRgba hover_ov = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
        bg_color = LerpColor(base_surf, ColorRgba{hover_ov.r, hover_ov.g, hover_ov.b, 0.85f}, hover_progress_ * 0.35f);
        if (is_pressed) {
            bg_color = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
        }
        border_color = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
    } else {
        // Subtle style (transparent normal, rounded overlay on hover/press/checked)
        if (is_pressed) {
            bg_color = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
        } else if (is_checked) {
            bg_color = ctx.brushes->GetBrushColor(ThemeBrushRole::SelectionFill);
        } else if (hover_progress_ > 0.01f) {
            bg_color = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            bg_color.a *= hover_progress_;
        }
    }

    bg_color.a *= ctx.accumulated_opacity;
    border_color.a *= ctx.accumulated_opacity;

    if (bg_color.a > 0.005f) {
        if (auto* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_color)) {
            ctx.dc->FillRoundedRectangle(rrect, bg_brush);
        }
    }
    if (border_color.a > 0.005f) {
        if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_color)) {
            ctx.dc->DrawRoundedRectangle(rrect, border_brush, 1.0f);
        }
    }
    const bool show_keyboard_focus =
        is_focused && (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
    if (show_keyboard_focus) {
        ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
        focus_col.a *= (0.90f * ctx.accumulated_opacity);
        if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
            const float focus_r = (std::max)(0.0f, rrect.radiusX - 0.75f);
            const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                D2D1::RectF(
                    rrect.rect.left + 0.75f,
                    rrect.rect.top + 0.75f,
                    rrect.rect.right - 0.75f,
                    rrect.rect.bottom - 0.75f),
                focus_r,
                focus_r);
            ctx.dc->DrawRoundedRectangle(focus_rr, focus_brush, 1.5f);
        }
    }

    // 2. Icon & Text Content
    const RectF content_rc = GetContentLocalBounds();
    const bool has_icon =
        battery_icon_snapshot_.has_value() || has_icon_glyph_ || (icon_bitmap_ != nullptr);
    const float eff_icon_w =
        (battery_icon_snapshot_.has_value() && custom_icon_width_dip_ > 0.0f)
            ? custom_icon_width_dip_
            : icon_size_dip_;
    const bool has_text = !text_.empty();
    const float press_scale_offset = is_pressed ? 0.5f : 0.0f;

    ColorRgba fg_color = ctx.brushes->GetBrushColor(fg_role);
    fg_color.a *= ctx.accumulated_opacity;
    ID2D1SolidColorBrush* fg_brush = ctx.brushes->GetOrCreateSolidBrush(fg_color);
    ID2D1SolidColorBrush* icon_brush = fg_brush;
    if (is_enabled && icon_brush_role_.has_value() && fg_role == ThemeBrushRole::TextPrimary) {
        ColorRgba icon_col = ctx.brushes->GetBrushColor(*icon_brush_role_);
        icon_col.a *= ctx.accumulated_opacity;
        if (auto* custom_icon_br = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
            icon_brush = custom_icon_br;
        }
    }

    auto draw_icon_in_rect = [&](const RectF& rc) {
        const RectF shifted = rc.Offset(0.0f, press_scale_offset);
        if (battery_icon_snapshot_.has_value()) {
            ctx.brushes->DrawModernBatteryIcon(
                ctx.dc,
                shifted,
                *battery_icon_snapshot_,
                ctx.dpi,
                ctx.accumulated_opacity * (is_enabled ? 1.0f : 0.45f));
        } else if (icon_bitmap_ != nullptr) {
            const RectF snapped = LayoutEngine::SnapRectSizePreservingToPixels(shifted, ctx.dpi);
            const D2D1_SIZE_U bmp_px = icon_bitmap_->GetPixelSize();
            const uint32_t dest_w_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(snapped.Width(), ctx.dpi)));
            const uint32_t dest_h_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(snapped.Height(), ctx.dpi)));
            const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
            ctx.dc->DrawBitmap(
                icon_bitmap_,
                D2D1::RectF(snapped.left, snapped.top, snapped.right, snapped.bottom),
                ctx.accumulated_opacity,
                exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else if (has_icon_glyph_ && icon_brush != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph_, shifted, icon_brush, icon_size_dip_);
        }
    };

    if (content_layout_ == ButtonContentLayout::IconOnly || (!has_text && has_icon)) {
        const PointF center = local_rc.Center();
        const RectF icon_rc = RectF::FromXYWH(
            center.x - eff_icon_w * 0.5f,
            center.y - icon_size_dip_ * 0.5f,
            eff_icon_w,
            icon_size_dip_);
        draw_icon_in_rect(icon_rc);
    } else if (content_layout_ == ButtonContentLayout::TextOnly || (!has_icon && has_text)) {
        if (!content_rc.IsEmpty()) {
            auto* fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Text",
                (text_role_ == TextFormatRole::Caption) ? 12.0f : 14.0f,
                (text_role_ == TextFormatRole::BodyStrong) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_CENTER,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            auto layout = ctx.brushes->GetOrCreateTextLayout(
                text_, fmt, content_rc.Width(), content_rc.Height(), true);
            if (layout && fg_brush != nullptr) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(content_rc.left, content_rc.top + press_scale_offset),
                    layout.Get(),
                    fg_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    } else if (content_layout_ == ButtonContentLayout::IconAndTextVertical) {
        const float total_h = icon_size_dip_ + icon_text_gap_dip_ + 18.0f;
        const float start_y = content_rc.top + (content_rc.Height() - total_h) * 0.5f;
        const RectF icon_rc = RectF::FromXYWH(
            content_rc.Center().x - icon_size_dip_ * 0.5f,
            start_y,
            icon_size_dip_,
            icon_size_dip_);
        draw_icon_in_rect(icon_rc);

        const RectF text_rc{
            content_rc.left,
            icon_rc.bottom + icon_text_gap_dip_,
            content_rc.right,
            content_rc.bottom,
        };
        if (!text_rc.IsEmpty()) {
            auto* fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Text",
                12.0f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_CENTER,
                DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            auto layout = ctx.brushes->GetOrCreateTextLayout(
                text_, fmt, text_rc.Width(), text_rc.Height(), true);
            if (layout && fg_brush != nullptr) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_rc.left, text_rc.top + press_scale_offset),
                    layout.Get(),
                    fg_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    } else {
        // IconAndTextHorizontal
        const RectF icon_rc = RectF::FromXYWH(
            content_rc.left,
            content_rc.Center().y - icon_size_dip_ * 0.5f,
            eff_icon_w,
            icon_size_dip_);
        draw_icon_in_rect(icon_rc);

        const RectF text_rc{
            icon_rc.right + icon_text_gap_dip_,
            content_rc.top,
            content_rc.right,
            content_rc.bottom,
        };
        if (!text_rc.IsEmpty()) {
            auto layout = ctx.brushes->GetOrCreateTextLayout(
                text_, text_role_, text_rc.Width(), text_rc.Height(), true);
            if (layout && fg_brush != nullptr) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_rc.left, text_rc.top + press_scale_offset),
                    layout.Get(),
                    fg_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }

    // 3. Optional Bottom Indicator Pill (e.g., Taskbar running app state indicator)
    if (bottom_indicator_width_dip_ > 0.5f) {
        constexpr float kPillHeight = 3.0f;
        const float pill_w = (std::max)(0.0f, (std::min)(bottom_indicator_width_dip_, local_rc.Width() - 6.0f));
        if (pill_w > 0.5f) {
            const RectF pill_rc = RectF::FromXYWH(
                local_rc.Center().x - pill_w * 0.5f,
                local_rc.bottom - kPillHeight - 1.5f,
                pill_w,
                kPillHeight);
            const D2D1_ROUNDED_RECT pill_rrect = D2D1::RoundedRect(
                D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                kPillHeight * 0.5f,
                kPillHeight * 0.5f);
            const ThemeBrushRole pill_role = bottom_indicator_accent_
                                                 ? ThemeBrushRole::AccentLight
                                                 : ThemeBrushRole::TextSecondary;
            ColorRgba pill_col = ctx.brushes->GetBrushColor(pill_role).WithAlpha(ctx.accumulated_opacity);
            if (auto* pill_brush = ctx.brushes->GetOrCreateSolidBrush(pill_col)) {
                ctx.dc->FillRoundedRectangle(pill_rrect, pill_brush);
            }
        }
    }
}

void ButtonControl::OnMouseDown(MouseEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    if (event.button == MouseButton::Left) {
        left_pressed_ = true;
        CaptureMouse();
        event.handled = true;
    } else if (event.button == MouseButton::Right) {
        right_pressed_ = true;
        CaptureMouse();
        event.handled = true;
    }
}

void ButtonControl::OnMouseUp(MouseEvent& event) {
    auto self_guard = weak_from_this().lock();
    if (event.button == MouseButton::Left) {
        const bool was_pressed = left_pressed_;
        left_pressed_ = false;
        if (!was_pressed) {
            return;
        }
        if (!right_pressed_) {
            ReleaseMouseCapture();
        }
        if (IsEffectivelyEnabled() && ContainsLocalPoint(event.local_pos_dip)) {
            if (is_toggle_) {
                SetChecked(!IsChecked());
            }
            if (on_click_) {
                auto cb = on_click_;
                cb(this, event);
            }
        }
        event.handled = true;
    } else if (event.button == MouseButton::Right) {
        const bool was_pressed = right_pressed_;
        right_pressed_ = false;
        if (!was_pressed) {
            return;
        }
        if (!left_pressed_) {
            ReleaseMouseCapture();
        }
        if (IsEffectivelyEnabled() && ContainsLocalPoint(event.local_pos_dip) && on_right_click_) {
            auto cb = on_right_click_;
            cb(this, event);
        }
        event.handled = true;
    }
}

void ButtonControl::OnMouseCaptureLost() {
    left_pressed_ = false;
    right_pressed_ = false;
}

void ButtonControl::TriggerClickFromKeyboard(KeyModifiers modifiers) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    auto self_guard = weak_from_this().lock();
    if (is_toggle_) {
        SetChecked(!IsChecked());
    }
    if (on_click_) {
        auto cb = on_click_;
        MouseEvent synthetic{};
        synthetic.button = MouseButton::Left;
        synthetic.modifiers = modifiers;
        cb(this, synthetic);
    }
}

void ButtonControl::OnKeyDown(KeyEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    if (event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN) {
        TriggerClickFromKeyboard(event.modifiers);
        event.handled = true;
    }
}

} // namespace liteshell::ui
