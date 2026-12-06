#include "os/pch.h"
#include "ui/controls/TooltipOverlay.h"

namespace liteshell::ui {

TooltipOverlay::TooltipOverlay() = default;

void TooltipOverlay::UpdateHoverTarget(
    Widget* target_widget,
    std::wstring text,
    PointF cursor_window_pos_dip) {
    if (target_widget == nullptr || text.empty()) {
        ClearSuppression();
        Dismiss();
        return;
    }

    if (suppressed_widget_ != nullptr) {
        if (target_widget == suppressed_widget_ && text == suppressed_text_) {
            return;
        }
        ClearSuppression();
    }

    if (target_widget == target_widget_ && text == text_) {
        if (!visible_) {
            anchor_pos_dip_ = cursor_window_pos_dip;
        }
        return;
    }

    target_widget_ = target_widget;
    text_ = std::move(text);
    anchor_pos_dip_ = cursor_window_pos_dip;
    elapsed_hover_ms_ = 0.0f;
    opacity_ = 0.0f;
    pending_ = true;
    visible_ = false;
}

void TooltipOverlay::Dismiss() noexcept {
    target_widget_ = nullptr;
    text_.clear();
    elapsed_hover_ms_ = 0.0f;
    opacity_ = 0.0f;
    pending_ = false;
    visible_ = false;
    bounds_dip_ = {};
}

void TooltipOverlay::SuppressTarget(Widget* target_widget, std::wstring text) noexcept {
    Dismiss();
    if (target_widget != nullptr && !text.empty()) {
        suppressed_widget_ = target_widget;
        suppressed_text_ = std::move(text);
    } else {
        ClearSuppression();
    }
}

void TooltipOverlay::ClearSuppression() noexcept {
    suppressed_widget_ = nullptr;
    suppressed_text_.clear();
}

void TooltipOverlay::ComputeTooltipBounds(
    const SizeF& host_window_size_dip,
    BrushAndFontCache* brushes) {
    constexpr float kPadX = 8.0f;
    constexpr float kPadY = 5.0f;

    const float host_avail_w = (host_window_size_dip.width > 0.0f)
                                   ? (std::max)(16.0f, host_window_size_dip.width - 8.0f - kPadX * 2.0f)
                                   : kMaxWidthDip;
    const float max_text_w = (std::min)(kMaxWidthDip, host_avail_w);

    const float host_avail_h = (host_window_size_dip.height > 0.0f)
                                   ? (std::max)(16.0f, host_window_size_dip.height - 8.0f - kPadY * 2.0f)
                                   : kMaxTextHeightDip;
    const float max_text_h = (std::min)(kMaxTextHeightDip, host_avail_h);

    float text_w = (std::min)(max_text_w, static_cast<float>(text_.size()) * 7.5f);
    float text_h = (std::min)(max_text_h, 16.0f);

    if (brushes != nullptr) {
        float caption_size = 12.0f;
        if (auto* cap_fmt = brushes->GetTextFormat(TextFormatRole::Caption)) {
            caption_size = cap_fmt->GetFontSize();
        }
        auto* wrap_fmt = brushes->GetOrCreateTextFormat(
            L"",
            caption_size,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        auto layout = brushes->CreateTextLayout(
            text_,
            wrap_fmt,
            max_text_w,
            max_text_h,
            true);
        if (layout) {
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                text_w = (std::min)(max_text_w, std::ceil(metrics.widthIncludingTrailingWhitespace));
                const float raw_h = std::ceil(metrics.height);
                if (raw_h <= max_text_h || metrics.lineCount <= 1) {
                    text_h = (std::min)(max_text_h, raw_h);
                } else {
                    std::vector<DWRITE_LINE_METRICS> lines(metrics.lineCount);
                    UINT32 actual_lines = 0;
                    if (SUCCEEDED(layout->GetLineMetrics(lines.data(), metrics.lineCount, &actual_lines)) &&
                        actual_lines > 0) {
                        float fitted_h = 0.0f;
                        for (UINT32 i = 0; i < actual_lines; ++i) {
                            if (i > 0 && fitted_h + lines[i].height > max_text_h + 0.5f) {
                                break;
                            }
                            fitted_h += lines[i].height;
                        }
                        text_h = (std::min)(max_text_h, std::ceil(fitted_h));
                    } else {
                        text_h = max_text_h;
                    }
                }
            }
        }
    }

    const float box_w = text_w + kPadX * 2.0f;
    const float box_h = text_h + kPadY * 2.0f;

    float x = anchor_pos_dip_.x;
    float y = anchor_pos_dip_.y + kCursorOffsetYDip;

    if (host_window_size_dip.width > 0.0f && host_window_size_dip.height > 0.0f) {
        if (x + box_w + 4.0f > host_window_size_dip.width) {
            x = host_window_size_dip.width - box_w - 4.0f;
        }
        if (x < 4.0f) {
            x = 4.0f;
        }
        if (y + box_h + 4.0f > host_window_size_dip.height) {
            y = (std::max)(4.0f, anchor_pos_dip_.y - box_h - 8.0f);
        }
        if (y + box_h + 4.0f > host_window_size_dip.height) {
            y = (std::max)(4.0f, host_window_size_dip.height - box_h - 4.0f);
        }
    }

    bounds_dip_ = RectF::FromXYWH(x, y, box_w, box_h);
}

bool TooltipOverlay::Tick(
    float delta_ms,
    const SizeF& host_window_size_dip,
    BrushAndFontCache* brushes) {
    if (!IsAnimating()) {
        return false;
    }

    delta_ms = (std::max)(0.0f, delta_ms);
    elapsed_hover_ms_ += delta_ms;

    bool state_changed = false;
    if (pending_ && elapsed_hover_ms_ >= show_delay_ms_) {
        pending_ = false;
        visible_ = true;
        ComputeTooltipBounds(host_window_size_dip, brushes);
        state_changed = true;
    }

    if (visible_) {
        const float fade_elapsed = (std::max)(0.0f, elapsed_hover_ms_ - show_delay_ms_);
        float new_opacity = (kFadeInDurationMs > 0.0f)
                                ? std::clamp(fade_elapsed / kFadeInDurationMs, 0.0f, 1.0f)
                                : 1.0f;
        if (new_opacity >= 0.999f) {
            new_opacity = 1.0f;
        }
        if (std::abs(new_opacity - opacity_) > 0.005f || (new_opacity == 1.0f && opacity_ < 1.0f)) {
            opacity_ = new_opacity;
            state_changed = true;
        }
    }

    return state_changed;
}

void TooltipOverlay::Paint(const PaintContext& ctx) {
    if (!IsVisible() || !ctx.IsValid() || bounds_dip_.IsEmpty()) {
        return;
    }

    constexpr float kPadX = 8.0f;
    constexpr float kPadY = 5.0f;

    const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
        D2D1::RectF(bounds_dip_.left, bounds_dip_.top, bounds_dip_.right, bounds_dip_.bottom),
        kCornerRadiusDip,
        kCornerRadiusDip);

    const ColorRgba bg_color = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated).WithAlpha(0.95f * opacity_);
    const ColorRgba border_color = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle).WithAlpha(0.85f * opacity_);
    const ColorRgba text_color = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).WithAlpha(opacity_);

    if (auto* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_color)) {
        ctx.dc->FillRoundedRectangle(rrect, bg_brush);
    }
    if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_color)) {
        const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
            D2D1::RectF(
                bounds_dip_.left + 0.5f,
                bounds_dip_.top + 0.5f,
                bounds_dip_.right - 0.5f,
                bounds_dip_.bottom - 0.5f),
            kCornerRadiusDip - 0.5f,
            kCornerRadiusDip - 0.5f);
        ctx.dc->DrawRoundedRectangle(border_rr, border_brush, 1.0f);
    }

    const RectF text_rect{
        bounds_dip_.left + kPadX,
        bounds_dip_.top + kPadY,
        (std::max)(bounds_dip_.left + kPadX + 1.0f, bounds_dip_.right - kPadX),
        (std::max)(bounds_dip_.top + kPadY + 1.0f, bounds_dip_.bottom - kPadY),
    };

    float caption_size = 12.0f;
    if (auto* cap_fmt = ctx.brushes->GetTextFormat(TextFormatRole::Caption)) {
        caption_size = cap_fmt->GetFontSize();
    }
    auto* wrap_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"",
        caption_size,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    auto layout = ctx.brushes->CreateTextLayout(
        text_,
        wrap_fmt,
        text_rect.Width(),
        text_rect.Height(),
        true);
    if (layout) {
        if (auto* text_brush = ctx.brushes->GetOrCreateSolidBrush(text_color)) {
            ctx.dc->PushAxisAlignedClip(
                D2D1::RectF(text_rect.left, text_rect.top, text_rect.right, text_rect.bottom),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(text_rect.left, text_rect.top),
                layout.Get(),
                text_brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);
            ctx.dc->PopAxisAlignedClip();
        }
    }
}

} // namespace liteshell::ui
