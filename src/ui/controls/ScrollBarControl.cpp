#include "os/pch.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::ui {

ScrollBarControl::ScrollBarControl(ScrollOrientation orientation)
    : orientation_(orientation) {
    if (orientation_ == ScrollOrientation::Vertical) {
        layout_constraint_.preferred_width_dip = kTrackSlotThicknessDip;
    } else {
        layout_constraint_.preferred_height_dip = kTrackSlotThicknessDip;
    }
}

void ScrollBarControl::SetOrientation(ScrollOrientation orientation) noexcept {
    if (orientation_ == orientation) {
        return;
    }
    orientation_ = orientation;
    Invalidate();
}

void ScrollBarControl::SetMetrics(
    float content_size_dip,
    float viewport_size_dip,
    float scroll_offset_dip) {
    const float next_content = (std::max)(0.0f, content_size_dip);
    const float next_viewport = (std::max)(0.0f, viewport_size_dip);
    const float max_offset = (std::max)(0.0f, next_content - next_viewport);
    const float next_offset = std::clamp(scroll_offset_dip, 0.0f, max_offset);

    if (std::abs(content_size_dip_ - next_content) > 0.05f ||
        std::abs(viewport_size_dip_ - next_viewport) > 0.05f ||
        std::abs(scroll_offset_dip_ - next_offset) > 0.05f) {
        content_size_dip_ = next_content;
        viewport_size_dip_ = next_viewport;
        scroll_offset_dip_ = next_offset;
        Invalidate();
    }
}

void ScrollBarControl::SetScrollOffset(float scroll_offset_dip) {
    SetMetrics(content_size_dip_, viewport_size_dip_, scroll_offset_dip);
}

void ScrollBarControl::SetOnScrollOffsetChanged(ScrollOffsetChangedCallback callback) {
    on_scroll_changed_ = std::move(callback);
}

void ScrollBarControl::SetVisualThicknessDip(float thickness_dip) {
    const float clamped = std::clamp(thickness_dip, kCollapsedThicknessDip, kExpandedThicknessDip);
    if (std::abs(visual_thickness_dip_ - clamped) > 0.05f) {
        visual_thickness_dip_ = clamped;
        Invalidate();
    }
}

void ScrollBarControl::SetProximityExpanded(bool expanded) {
    if (is_proximity_expanded_ == expanded) {
        return;
    }
    is_proximity_expanded_ = expanded;
    AnimateThicknessTo(ResolveTargetThicknessDip());
}

float ScrollBarControl::ResolveTargetThicknessDip() const noexcept {
    if (is_dragging_thumb_) {
        return kExpandedThicknessDip;
    }
    if (IsHovered() || is_proximity_expanded_) {
        return kHoveredThicknessDip;
    }
    return kCollapsedThicknessDip;
}

void ScrollBarControl::AnimateThicknessTo(float target_thickness_dip) {
    if (auto* host = GetHost()) {
        if (thickness_anim_handle_ != kInvalidAnimationHandle) {
            host->GetAnimations().Cancel(thickness_anim_handle_);
            thickness_anim_handle_ = kInvalidAnimationHandle;
        }
        const float step_dip = 1.0f / (std::max)(1.0f, host->GetScaleFactor());
        thickness_anim_handle_ = host->GetAnimations().StartPacedFloat(
            visual_thickness_dip_,
            target_thickness_dip,
            130.0f,
            EasingType::EaseOutCubic,
            step_dip,
            [this](float val) {
                SetVisualThicknessDip(val);
            },
            [this](bool) {
                thickness_anim_handle_ = kInvalidAnimationHandle;
            },
            0.0f,
            reinterpret_cast<uint64_t>(this));
    } else {
        SetVisualThicknessDip(target_thickness_dip);
    }
}

RectF ScrollBarControl::ComputeThumbLocalRect() const noexcept {
    if (!IsScrollable()) {
        return {};
    }

    const RectF local_rc = GetLocalBounds();
    const bool is_vert = (orientation_ == ScrollOrientation::Vertical);
    const float track_length = is_vert ? local_rc.Height() : local_rc.Width();
    const float track_cross = is_vert ? local_rc.Width() : local_rc.Height();
    if (track_length <= 2.0f || content_size_dip_ <= 0.0f) {
        return {};
    }

    constexpr float kTrackMargin = 2.0f;
    const float usable_track = (std::max)(1.0f, track_length - kTrackMargin * 2.0f);
    const float ratio = std::clamp(viewport_size_dip_ / content_size_dip_, 0.0f, 1.0f);
    const float thumb_length = std::clamp(
        usable_track * ratio,
        (std::min)(kMinThumbLengthDip, usable_track),
        usable_track);

    const float max_scroll = GetMaxScrollOffset();
    const float scroll_ratio = (max_scroll > 0.0f)
                                   ? std::clamp(scroll_offset_dip_ / max_scroll, 0.0f, 1.0f)
                                   : 0.0f;
    const float thumb_pos = kTrackMargin + (usable_track - thumb_length) * scroll_ratio;

    const float thickness = std::clamp(visual_thickness_dip_, kCollapsedThicknessDip, kExpandedThicknessDip);
    // Align to right/bottom edge with margin clearing window resize / splitter zones
    const float cross_pos = (std::max)(0.0f, track_cross - thickness - kEdgeMarginDip);

    if (is_vert) {
        return RectF::FromXYWH(cross_pos, thumb_pos, thickness, thumb_length);
    }
    return RectF::FromXYWH(thumb_pos, cross_pos, thumb_length, thickness);
}

SizeF ScrollBarControl::Measure(const SizeF& available_size_dip) {
    if (orientation_ == ScrollOrientation::Vertical) {
        desired_size_dip_ = SizeF{kTrackSlotThicknessDip, available_size_dip.height};
    } else {
        desired_size_dip_ = SizeF{available_size_dip.width, kTrackSlotThicknessDip};
    }
    return desired_size_dip_;
}

void ScrollBarControl::OnPaint(const PaintContext& ctx) {
    if (!IsScrollable() || !ctx.IsValid()) {
        return;
    }

    const bool is_vert = (orientation_ == ScrollOrientation::Vertical);
    const RectF thumb_rc = ComputeThumbLocalRect();
    if (!thumb_rc.IsEmpty()) {
        const float radius = (is_vert ? thumb_rc.Width() : thumb_rc.Height()) * 0.5f;
        const D2D1_ROUNDED_RECT thumb_rrect = D2D1::RoundedRect(
            D2D1::RectF(thumb_rc.left, thumb_rc.top, thumb_rc.right, thumb_rc.bottom),
            radius,
            radius);

        const ScrollbarVisualState vis_state = is_dragging_thumb_
            ? ScrollbarVisualState::Dragging
            : (IsExpanded() ? ScrollbarVisualState::Hovered : ScrollbarVisualState::Idle);
        const ColorRgba thumb_col = ScrollbarStyle::ResolveThumbColor(
            ScrollbarStyle::IsDarkFromBrushes(ctx.brushes),
            vis_state,
            ctx.accumulated_opacity);

        if (auto* thumb_brush = ctx.brushes->GetOrCreateSolidBrush(thumb_col)) {
            ctx.dc->FillRoundedRectangle(thumb_rrect, thumb_brush);
        }
    }
}

void ScrollBarControl::OnMouseEnter(MouseEvent& event) {
    (void)event;
    AnimateThicknessTo(ResolveTargetThicknessDip());
    Invalidate();
}

void ScrollBarControl::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (!is_dragging_thumb_) {
        AnimateThicknessTo(ResolveTargetThicknessDip());
        Invalidate();
    }
}

void ScrollBarControl::OnMouseDown(MouseEvent& event) {
    if (event.button != MouseButton::Left || !IsScrollable()) {
        return;
    }

    const RectF thumb_rc = ComputeThumbLocalRect();
    const bool is_vert = (orientation_ == ScrollOrientation::Vertical);
    const RectF hit_thumb = is_vert
                                ? RectF{0.0f, thumb_rc.top, GetLocalBounds().Width(), thumb_rc.bottom}
                                : RectF{thumb_rc.left, 0.0f, thumb_rc.right, GetLocalBounds().Height()};

    if (hit_thumb.Contains(event.local_pos_dip)) {
        is_dragging_thumb_ = true;
        drag_start_local_pos_dip_ = event.local_pos_dip;
        drag_start_scroll_offset_dip_ = scroll_offset_dip_;
        CaptureMouse();
        AnimateThicknessTo(ResolveTargetThicknessDip());
        Invalidate();
        event.handled = true;
        return;
    }

    // Clicked on track outside thumb: jump position toward click and allow immediate drag
    const float click_main = is_vert ? event.local_pos_dip.y : event.local_pos_dip.x;
    const float thumb_len = is_vert ? thumb_rc.Height() : thumb_rc.Width();
    const float track_len = (is_vert ? GetLocalBounds().Height() : GetLocalBounds().Width()) - 4.0f;
    const float movable_track = (std::max)(1.0f, track_len - thumb_len);

    const float target_thumb_start = std::clamp(
        click_main - thumb_len * 0.5f - 2.0f, 0.0f, movable_track);
    const float target_scroll = (target_thumb_start / movable_track) * GetMaxScrollOffset();

    NotifyScrollChanged(target_scroll);

    is_dragging_thumb_ = true;
    drag_start_local_pos_dip_ = event.local_pos_dip;
    drag_start_scroll_offset_dip_ = scroll_offset_dip_;
    CaptureMouse();
    AnimateThicknessTo(ResolveTargetThicknessDip());
    Invalidate();
    event.handled = true;
}

void ScrollBarControl::OnMouseMove(MouseEvent& event) {
    if (!is_dragging_thumb_ || !IsScrollable()) {
        return;
    }

    const RectF local_rc = GetLocalBounds();
    const bool is_vert = (orientation_ == ScrollOrientation::Vertical);

    // 150 DIP anti-drop horizontal/perpendicular drag tolerance.
    // While within 150 DIP of the scrollbar bounds on the cross axis, thumb tracks smoothly;
    // if cursor strays further than 150 DIP away, revert to drag_start_scroll_offset_dip_ without losing capture.
    const float cross_pos = is_vert ? event.local_pos_dip.x : event.local_pos_dip.y;
    const float cross_size = is_vert ? local_rc.Width() : local_rc.Height();
    float cross_deviation = 0.0f;
    if (cross_pos < 0.0f) {
        cross_deviation = -cross_pos;
    } else if (cross_pos > cross_size) {
        cross_deviation = cross_pos - cross_size;
    }

    if (cross_deviation > kDragToleranceDip) {
        NotifyScrollChanged(drag_start_scroll_offset_dip_);
        event.handled = true;
        return;
    }

    const RectF thumb_rc = ComputeThumbLocalRect();
    const float thumb_len = is_vert ? thumb_rc.Height() : thumb_rc.Width();
    const float usable_track = (std::max)(
        1.0f, (is_vert ? local_rc.Height() : local_rc.Width()) - 4.0f - thumb_len);

    const float delta_main = is_vert
                                 ? (event.local_pos_dip.y - drag_start_local_pos_dip_.y)
                                 : (event.local_pos_dip.x - drag_start_local_pos_dip_.x);
    const float delta_scroll = (delta_main / usable_track) * GetMaxScrollOffset();
    NotifyScrollChanged(drag_start_scroll_offset_dip_ + delta_scroll);
    event.handled = true;
}

void ScrollBarControl::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Left && is_dragging_thumb_) {
        is_dragging_thumb_ = false;
        ReleaseMouseCapture();
        AnimateThicknessTo(ResolveTargetThicknessDip());
        Invalidate();
        event.handled = true;
    }
}

void ScrollBarControl::OnMouseWheel(MouseEvent& event) {
    if (delegate_wheel_to_parent_ || !IsScrollable()) {
        return;
    }
    constexpr float kWheelStepDip = 48.0f * 3.0f;
    NotifyScrollChanged(scroll_offset_dip_ - event.wheel_delta * kWheelStepDip);
    event.handled = true;
}

void ScrollBarControl::OnMouseCaptureLost() {
    if (is_dragging_thumb_) {
        is_dragging_thumb_ = false;
        AnimateThicknessTo(ResolveTargetThicknessDip());
        Invalidate();
    }
}

void ScrollBarControl::NotifyScrollChanged(float new_offset_dip) {
    const float clamped = std::clamp(new_offset_dip, 0.0f, GetMaxScrollOffset());
    if (std::abs(scroll_offset_dip_ - clamped) > 0.05f) {
        auto self_guard = weak_from_this().lock();
        scroll_offset_dip_ = clamped;
        Invalidate();
        if (on_scroll_changed_) {
            auto cb = on_scroll_changed_;
            cb(scroll_offset_dip_);
        }
    }
}

} // namespace liteshell::ui
