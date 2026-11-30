#include "os/pch.h"
#include "ui/controls/MarqueeSelectionBox.h"

namespace liteshell::ui {

void MarqueeSelectionBox::SetOnSelectionRectChanged(SelectionRectChangedCallback callback) {
    on_rect_changed_ = std::move(callback);
}

void MarqueeSelectionBox::ArmAtDocumentPoint(
    PointF document_anchor_dip,
    KeyModifiers modifiers,
    bool immediate_activate) noexcept {
    is_armed_ = true;
    is_active_ = immediate_activate;
    combine_mode_ = ResolveCombineMode(modifiers);
    anchor_doc_pos_dip_ = document_anchor_dip;
    current_doc_pos_dip_ = document_anchor_dip;
}

bool MarqueeSelectionBox::UpdateDocumentPoint(PointF document_current_dip) {
    if (!is_armed_) {
        return false;
    }

    const PointF prev_doc = current_doc_pos_dip_;
    current_doc_pos_dip_ = document_current_dip;

    bool just_activated = false;
    if (!is_active_) {
        const float dx = std::abs(current_doc_pos_dip_.x - anchor_doc_pos_dip_.x);
        const float dy = std::abs(current_doc_pos_dip_.y - anchor_doc_pos_dip_.y);
        if (dx >= kDragDebounceThresholdDip || dy >= kDragDebounceThresholdDip) {
            is_active_ = true;
            just_activated = true;
        } else {
            return false;
        }
    }

    if (just_activated || prev_doc != current_doc_pos_dip_) {
        if (on_rect_changed_) {
            auto cb = on_rect_changed_;
            cb(GetDocumentRect(), combine_mode_);
        }
        return true;
    }
    return false;
}

void MarqueeSelectionBox::End() noexcept {
    is_armed_ = false;
    is_active_ = false;
}

RectF MarqueeSelectionBox::GetDocumentRect() const noexcept {
    if (!is_active_) {
        return {};
    }
    const float l = (std::min)(anchor_doc_pos_dip_.x, current_doc_pos_dip_.x);
    const float t = (std::min)(anchor_doc_pos_dip_.y, current_doc_pos_dip_.y);
    float r = (std::max)(anchor_doc_pos_dip_.x, current_doc_pos_dip_.x);
    float b = (std::max)(anchor_doc_pos_dip_.y, current_doc_pos_dip_.y);
    // Keep a minimum 0.5 DIP span while active so crossing the anchor X/Y axis never produces an empty rect.
    if (r - l < 0.5f) {
        r = l + 0.5f;
    }
    if (b - t < 0.5f) {
        b = t + 0.5f;
    }
    return RectF{l, t, r, b};
}

RectF MarqueeSelectionBox::GetViewportRect(
    PointF scroll_offset_dip,
    PointF viewport_content_origin_dip) const noexcept {
    const RectF doc_rc = GetDocumentRect();
    if (doc_rc.IsEmpty()) {
        return {};
    }
    const float dx = viewport_content_origin_dip.x - scroll_offset_dip.x;
    const float dy = viewport_content_origin_dip.y - scroll_offset_dip.y;
    return doc_rc.Offset(dx, dy);
}

void MarqueeSelectionBox::Paint(
    const PaintContext& ctx,
    PointF scroll_offset_dip,
    PointF viewport_content_origin_dip) const {
    if (!is_active_ || !ctx.IsValid()) {
        return;
    }

    const RectF view_rc = GetViewportRect(scroll_offset_dip, viewport_content_origin_dip);
    if (view_rc.IsEmpty()) {
        return;
    }

    const D2D1_RECT_F d2d_rc = D2D1::RectF(view_rc.left, view_rc.top, view_rc.right, view_rc.bottom);

    ColorRgba fill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                             .WithAlpha(0.22f * ctx.accumulated_opacity);
    ColorRgba border_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                               .WithAlpha(0.85f * ctx.accumulated_opacity);

    if (auto* fill_brush = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
        ctx.dc->FillRectangle(d2d_rc, fill_brush);
    }
    if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
        ctx.dc->DrawRectangle(d2d_rc, border_brush, 1.0f);
    }
}

} // namespace liteshell::ui
