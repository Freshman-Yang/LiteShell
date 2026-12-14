#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

enum class ScrollOrientation : uint8_t {
    Vertical = 0,
    Horizontal = 1,
};

enum class ScrollbarVisualState : uint8_t {
    Idle = 0,
    Hovered = 1,
    Dragging = 2,
};

// ============================================================================
// Unified Modern Scrollbar Design Language (Win+V Sleek Capsule + 3-State Feedback)
// ============================================================================

struct ScrollbarStyle {
    inline static constexpr float kIdleThicknessDip = 3.0f;
    inline static constexpr float kHoverThicknessDip = 5.0f;
    inline static constexpr float kDraggingThicknessDip = 6.0f;
    inline static constexpr float kMinThumbLengthDip = 24.0f;
    inline static constexpr float kHitTrackWidthDip = 12.0f;
    inline static constexpr float kFlyoutRightInsetDip = 2.5f;
    inline static constexpr float kDragToleranceDip = 150.0f;

    [[nodiscard]] static constexpr float ResolveThicknessDip(ScrollbarVisualState state) noexcept {
        switch (state) {
            case ScrollbarVisualState::Dragging:
                return kDraggingThicknessDip;
            case ScrollbarVisualState::Hovered:
                return kHoverThicknessDip;
            default:
                return kIdleThicknessDip;
        }
    }

    [[nodiscard]] static constexpr ColorRgba ResolveThumbColor(
        bool is_dark_mode,
        ScrollbarVisualState state,
        float opacity_scale = 1.0f) noexcept {
        if (is_dark_mode) {
            const float a = (state == ScrollbarVisualState::Dragging)
                                ? 0.68f
                                : ((state == ScrollbarVisualState::Hovered) ? 0.48f : 0.30f);
            return ColorRgba{1.0f, 1.0f, 1.0f, a * opacity_scale};
        }
        if (state == ScrollbarVisualState::Dragging) {
            return ColorRgba{0x4A / 255.0f, 0x4F / 255.0f, 0x56 / 255.0f, 0.70f * opacity_scale};
        }
        const float a = (state == ScrollbarVisualState::Hovered) ? 0.52f : 0.36f;
        return ColorRgba{0x5C / 255.0f, 0x61 / 255.0f, 0x68 / 255.0f, a * opacity_scale};
    }

    [[nodiscard]] static bool IsDarkFromBrushes(const core::BrushAndFontCache* brushes) noexcept {
        if (brushes == nullptr) {
            return true;
        }
        return brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary).r > 0.5f;
    }
};

// Lightweight stateless-metrics inline vertical scrollbar helper for custom-painted views
struct InlineVerticalScrollbar {
    bool hovered = false;
    bool dragging = false;
    float drag_grab_offset_dip = 0.0f;
    float drag_start_scroll_dip = 0.0f;

    void Reset() noexcept {
        hovered = false;
        dragging = false;
        drag_grab_offset_dip = 0.0f;
        drag_start_scroll_dip = 0.0f;
    }

    [[nodiscard]] ScrollbarVisualState GetVisualState() const noexcept {
        if (dragging) {
            return ScrollbarVisualState::Dragging;
        }
        if (hovered) {
            return ScrollbarVisualState::Hovered;
        }
        return ScrollbarVisualState::Idle;
    }

    [[nodiscard]] static RectF MakeRightTrackRect(
        float container_right_dip,
        float track_top_dip,
        float track_bottom_dip,
        float hit_width_dip = ScrollbarStyle::kHitTrackWidthDip) noexcept {
        if (track_bottom_dip <= track_top_dip + 2.0f || container_right_dip <= hit_width_dip) {
            return {};
        }
        return RectF{
            container_right_dip - hit_width_dip,
            track_top_dip,
            container_right_dip,
            track_bottom_dip,
        };
    }

    [[nodiscard]] static float ComputeThumbHeight(
        float track_height_dip,
        float content_height_dip,
        float viewport_height_dip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        if (track_height_dip <= 0.0f || content_height_dip <= 0.0f || viewport_height_dip <= 0.0f) {
            return 0.0f;
        }
        const float ratio = std::clamp(viewport_height_dip / content_height_dip, 0.0f, 1.0f);
        return std::clamp(
            track_height_dip * ratio,
            (std::min)(min_thumb_dip, track_height_dip),
            track_height_dip);
    }

    [[nodiscard]] static RectF ComputeThumbHitRect(
        const RectF& track_rc,
        float content_height_dip,
        float viewport_height_dip,
        float scroll_offset_dip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        const float max_scroll = (std::max)(0.0f, content_height_dip - viewport_height_dip);
        if (track_rc.IsEmpty() || max_scroll <= 0.5f) {
            return {};
        }
        const float thumb_h = ComputeThumbHeight(
            track_rc.Height(), content_height_dip, viewport_height_dip, min_thumb_dip);
        const float travel = (std::max)(0.0f, track_rc.Height() - thumb_h);
        const float ratio = std::clamp(scroll_offset_dip / max_scroll, 0.0f, 1.0f);
        const float top = track_rc.top + travel * ratio;
        return RectF{track_rc.left, top, track_rc.right, top + thumb_h};
    }

    bool UpdateHover(bool can_scroll, const RectF& track_rc, PointF local_pt) noexcept {
        const bool next = can_scroll && !track_rc.IsEmpty() && track_rc.Contains(local_pt);
        if (next != hovered) {
            hovered = next;
            return true;
        }
        return false;
    }

    bool HandleMouseDown(
        const RectF& track_rc,
        float content_height_dip,
        float viewport_height_dip,
        PointF local_pt,
        float& in_out_scroll_dip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        const float max_scroll = (std::max)(0.0f, content_height_dip - viewport_height_dip);
        if (max_scroll <= 0.5f || track_rc.IsEmpty() || !track_rc.Contains(local_pt)) {
            return false;
        }
        const RectF thumb_rc = ComputeThumbHitRect(
            track_rc, content_height_dip, viewport_height_dip, in_out_scroll_dip, min_thumb_dip);
        dragging = true;
        hovered = true;
        drag_start_scroll_dip = in_out_scroll_dip;
        if (local_pt.y >= thumb_rc.top && local_pt.y <= thumb_rc.bottom) {
            drag_grab_offset_dip = local_pt.y - thumb_rc.top;
        } else {
            const float thumb_h = thumb_rc.Height();
            const float travel = (std::max)(1.0f, track_rc.Height() - thumb_h);
            const float centered_top = std::clamp(
                local_pt.y - thumb_h * 0.5f - track_rc.top, 0.0f, travel);
            in_out_scroll_dip = std::clamp((centered_top / travel) * max_scroll, 0.0f, max_scroll);
            const RectF updated_thumb = ComputeThumbHitRect(
                track_rc, content_height_dip, viewport_height_dip, in_out_scroll_dip, min_thumb_dip);
            drag_grab_offset_dip = local_pt.y - updated_thumb.top;
        }
        return true;
    }

    bool HandleMouseMove(
        const RectF& track_rc,
        float content_height_dip,
        float viewport_height_dip,
        PointF local_pt,
        float& in_out_scroll_dip,
        bool* out_scroll_changed = nullptr,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        if (out_scroll_changed != nullptr) {
            *out_scroll_changed = false;
        }
        if (!dragging) {
            return false;
        }
        const float max_scroll = (std::max)(0.0f, content_height_dip - viewport_height_dip);
        if (max_scroll <= 0.5f || track_rc.IsEmpty()) {
            return true;
        }
        float cross_dev = 0.0f;
        if (local_pt.x < track_rc.left) {
            cross_dev = track_rc.left - local_pt.x;
        } else if (local_pt.x > track_rc.right) {
            cross_dev = local_pt.x - track_rc.right;
        }

        float next_scroll = drag_start_scroll_dip;
        if (cross_dev <= ScrollbarStyle::kDragToleranceDip) {
            const float thumb_h = ComputeThumbHeight(
                track_rc.Height(), content_height_dip, viewport_height_dip, min_thumb_dip);
            const float travel = (std::max)(1.0f, track_rc.Height() - thumb_h);
            const float rel_y = std::clamp(
                local_pt.y - drag_grab_offset_dip - track_rc.top, 0.0f, travel);
            next_scroll = std::clamp((rel_y / travel) * max_scroll, 0.0f, max_scroll);
        }
        if (std::abs(next_scroll - in_out_scroll_dip) > 0.05f) {
            in_out_scroll_dip = next_scroll;
            if (out_scroll_changed != nullptr) {
                *out_scroll_changed = true;
            }
        }
        return true;
    }

    bool HandleMouseUp(bool can_scroll, const RectF& track_rc, PointF local_pt) noexcept {
        if (!dragging) {
            return false;
        }
        dragging = false;
        hovered = can_scroll && !track_rc.IsEmpty() && track_rc.Contains(local_pt);
        return true;
    }

    void Paint(
        const PaintContext& ctx,
        const RectF& track_rc,
        float content_height_dip,
        float viewport_height_dip,
        float scroll_offset_dip,
        float right_edge_dip,
        float right_inset_dip = ScrollbarStyle::kFlyoutRightInsetDip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) const {
        if (!ctx.IsValid()) {
            return;
        }
        const RectF thumb_hit = ComputeThumbHitRect(
            track_rc, content_height_dip, viewport_height_dip, scroll_offset_dip, min_thumb_dip);
        if (thumb_hit.IsEmpty()) {
            return;
        }
        const ScrollbarVisualState st = GetVisualState();
        const float w = ScrollbarStyle::ResolveThicknessDip(st);
        const float right = right_edge_dip - right_inset_dip;
        const float left = right - w;
        const ColorRgba col = ScrollbarStyle::ResolveThumbColor(
            ScrollbarStyle::IsDarkFromBrushes(ctx.brushes),
            st,
            ctx.accumulated_opacity);
        if (ID2D1SolidColorBrush* br = ctx.brushes->GetOrCreateSolidBrush(col)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(left, thumb_hit.top, right, thumb_hit.bottom),
                    w * 0.5f,
                    w * 0.5f),
                br);
        }
    }
};

// Lightweight stateless-metrics inline horizontal scrollbar helper for custom-painted views
struct InlineHorizontalScrollbar {
    bool hovered = false;
    bool dragging = false;
    float drag_grab_offset_dip = 0.0f;
    float drag_start_scroll_dip = 0.0f;

    void Reset() noexcept {
        hovered = false;
        dragging = false;
        drag_grab_offset_dip = 0.0f;
        drag_start_scroll_dip = 0.0f;
    }

    [[nodiscard]] ScrollbarVisualState GetVisualState() const noexcept {
        if (dragging) {
            return ScrollbarVisualState::Dragging;
        }
        if (hovered) {
            return ScrollbarVisualState::Hovered;
        }
        return ScrollbarVisualState::Idle;
    }

    [[nodiscard]] static RectF MakeBottomTrackRect(
        float track_left_dip,
        float track_right_dip,
        float container_bottom_dip,
        float hit_height_dip = ScrollbarStyle::kHitTrackWidthDip) noexcept {
        if (track_right_dip <= track_left_dip + 2.0f || container_bottom_dip <= hit_height_dip) {
            return {};
        }
        return RectF{
            track_left_dip,
            container_bottom_dip - hit_height_dip,
            track_right_dip,
            container_bottom_dip,
        };
    }

    [[nodiscard]] static float ComputeThumbWidth(
        float track_width_dip,
        float content_width_dip,
        float viewport_width_dip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        if (track_width_dip <= 0.0f || content_width_dip <= 0.0f || viewport_width_dip <= 0.0f) {
            return 0.0f;
        }
        const float ratio = std::clamp(viewport_width_dip / content_width_dip, 0.0f, 1.0f);
        return std::clamp(
            track_width_dip * ratio,
            (std::min)(min_thumb_dip, track_width_dip),
            track_width_dip);
    }

    [[nodiscard]] static RectF ComputeThumbHitRect(
        const RectF& track_rc,
        float content_width_dip,
        float viewport_width_dip,
        float scroll_offset_dip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        const float max_scroll = (std::max)(0.0f, content_width_dip - viewport_width_dip);
        if (track_rc.IsEmpty() || max_scroll <= 0.5f) {
            return {};
        }
        const float thumb_w = ComputeThumbWidth(
            track_rc.Width(), content_width_dip, viewport_width_dip, min_thumb_dip);
        const float travel = (std::max)(0.0f, track_rc.Width() - thumb_w);
        const float ratio = std::clamp(scroll_offset_dip / max_scroll, 0.0f, 1.0f);
        const float left = track_rc.left + travel * ratio;
        return RectF{left, track_rc.top, left + thumb_w, track_rc.bottom};
    }

    bool UpdateHover(bool can_scroll, const RectF& track_rc, PointF local_pt) noexcept {
        const bool next = can_scroll && !track_rc.IsEmpty() && track_rc.Contains(local_pt);
        if (next != hovered) {
            hovered = next;
            return true;
        }
        return false;
    }

    bool HandleMouseDown(
        const RectF& track_rc,
        float content_width_dip,
        float viewport_width_dip,
        PointF local_pt,
        float& in_out_scroll_dip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        const float max_scroll = (std::max)(0.0f, content_width_dip - viewport_width_dip);
        if (max_scroll <= 0.5f || track_rc.IsEmpty() || !track_rc.Contains(local_pt)) {
            return false;
        }
        const RectF thumb_rc = ComputeThumbHitRect(
            track_rc, content_width_dip, viewport_width_dip, in_out_scroll_dip, min_thumb_dip);
        dragging = true;
        hovered = true;
        drag_start_scroll_dip = in_out_scroll_dip;
        if (local_pt.x >= thumb_rc.left && local_pt.x <= thumb_rc.right) {
            drag_grab_offset_dip = local_pt.x - thumb_rc.left;
        } else {
            const float thumb_w = thumb_rc.Width();
            const float travel = (std::max)(1.0f, track_rc.Width() - thumb_w);
            const float centered_left = std::clamp(
                local_pt.x - thumb_w * 0.5f - track_rc.left, 0.0f, travel);
            in_out_scroll_dip = std::clamp((centered_left / travel) * max_scroll, 0.0f, max_scroll);
            const RectF updated_thumb = ComputeThumbHitRect(
                track_rc, content_width_dip, viewport_width_dip, in_out_scroll_dip, min_thumb_dip);
            drag_grab_offset_dip = local_pt.x - updated_thumb.left;
        }
        return true;
    }

    bool HandleMouseMove(
        const RectF& track_rc,
        float content_width_dip,
        float viewport_width_dip,
        PointF local_pt,
        float& in_out_scroll_dip,
        bool* out_scroll_changed = nullptr,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) noexcept {
        if (out_scroll_changed != nullptr) {
            *out_scroll_changed = false;
        }
        if (!dragging) {
            return false;
        }
        const float max_scroll = (std::max)(0.0f, content_width_dip - viewport_width_dip);
        if (max_scroll <= 0.5f || track_rc.IsEmpty()) {
            return true;
        }
        float cross_dev = 0.0f;
        if (local_pt.y < track_rc.top) {
            cross_dev = track_rc.top - local_pt.y;
        } else if (local_pt.y > track_rc.bottom) {
            cross_dev = local_pt.y - track_rc.bottom;
        }

        float next_scroll = drag_start_scroll_dip;
        if (cross_dev <= ScrollbarStyle::kDragToleranceDip) {
            const float thumb_w = ComputeThumbWidth(
                track_rc.Width(), content_width_dip, viewport_width_dip, min_thumb_dip);
            const float travel = (std::max)(1.0f, track_rc.Width() - thumb_w);
            const float rel_x = std::clamp(
                local_pt.x - drag_grab_offset_dip - track_rc.left, 0.0f, travel);
            next_scroll = std::clamp((rel_x / travel) * max_scroll, 0.0f, max_scroll);
        }
        if (std::abs(next_scroll - in_out_scroll_dip) > 0.05f) {
            in_out_scroll_dip = next_scroll;
            if (out_scroll_changed != nullptr) {
                *out_scroll_changed = true;
            }
        }
        return true;
    }

    bool HandleMouseUp(bool can_scroll, const RectF& track_rc, PointF local_pt) noexcept {
        if (!dragging) {
            return false;
        }
        dragging = false;
        hovered = can_scroll && !track_rc.IsEmpty() && track_rc.Contains(local_pt);
        return true;
    }

    void Paint(
        const PaintContext& ctx,
        const RectF& track_rc,
        float content_width_dip,
        float viewport_width_dip,
        float scroll_offset_dip,
        float bottom_edge_dip,
        float bottom_inset_dip = ScrollbarStyle::kFlyoutRightInsetDip,
        float min_thumb_dip = ScrollbarStyle::kMinThumbLengthDip) const {
        if (!ctx.IsValid()) {
            return;
        }
        const RectF thumb_hit = ComputeThumbHitRect(
            track_rc, content_width_dip, viewport_width_dip, scroll_offset_dip, min_thumb_dip);
        if (thumb_hit.IsEmpty()) {
            return;
        }
        const ScrollbarVisualState st = GetVisualState();
        const float h = ScrollbarStyle::ResolveThicknessDip(st);
        const float bottom = bottom_edge_dip - bottom_inset_dip;
        const float top = bottom - h;
        const ColorRgba col = ScrollbarStyle::ResolveThumbColor(
            ScrollbarStyle::IsDarkFromBrushes(ctx.brushes),
            st,
            ctx.accumulated_opacity);
        if (ID2D1SolidColorBrush* br = ctx.brushes->GetOrCreateSolidBrush(col)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(thumb_hit.left, top, thumb_hit.right, bottom),
                    h * 0.5f,
                    h * 0.5f),
                br);
        }
    }
};

// ============================================================================
// 4.1.3 ScrollBarControl: 3 -> 5 -> 6 DIP Dynamic Modern Capsule ScrollBar
// Supports 150 DIP anti-drop perpendicular drag tolerance & track jump.
// ============================================================================

class ScrollBarControl : public Widget {
public:
    using ScrollOffsetChangedCallback = std::function<void(float new_scroll_offset_dip)>;

    inline static constexpr float kCollapsedThicknessDip = ScrollbarStyle::kIdleThicknessDip;
    inline static constexpr float kHoveredThicknessDip = ScrollbarStyle::kHoverThicknessDip;
    inline static constexpr float kExpandedThicknessDip = ScrollbarStyle::kDraggingThicknessDip;
    inline static constexpr float kTrackSlotThicknessDip = 14.0f;
    inline static constexpr float kEdgeMarginDip = 4.0f;
    inline static constexpr float kMinThumbLengthDip = ScrollbarStyle::kMinThumbLengthDip;
    inline static constexpr float kDragToleranceDip = ScrollbarStyle::kDragToleranceDip;

    explicit ScrollBarControl(ScrollOrientation orientation = ScrollOrientation::Vertical);
    ~ScrollBarControl() override = default;

    void SetOrientation(ScrollOrientation orientation) noexcept;
    [[nodiscard]] ScrollOrientation GetOrientation() const noexcept { return orientation_; }

    // Updates document content size, visible viewport size, and current scroll offset (in DIP).
    void SetMetrics(float content_size_dip, float viewport_size_dip, float scroll_offset_dip);
    void SetScrollOffset(float scroll_offset_dip);

    [[nodiscard]] float GetContentSize() const noexcept { return content_size_dip_; }
    [[nodiscard]] float GetViewportSize() const noexcept { return viewport_size_dip_; }
    [[nodiscard]] float GetScrollOffset() const noexcept { return scroll_offset_dip_; }
    [[nodiscard]] float GetMaxScrollOffset() const noexcept {
        return (std::max)(0.0f, content_size_dip_ - viewport_size_dip_);
    }
    [[nodiscard]] bool IsScrollable() const noexcept {
        return content_size_dip_ > viewport_size_dip_ + 0.5f;
    }
    [[nodiscard]] bool IsDraggingThumb() const noexcept { return is_dragging_thumb_; }

    void SetOnScrollOffsetChanged(ScrollOffsetChangedCallback callback);

    // When true, wheel events over the scrollbar bubble up to the parent scrollable container
    // so parent smooth-scroll physics handles wheel ticks uniformly.
    void SetDelegateWheelToParent(bool delegate) noexcept {
        delegate_wheel_to_parent_ = delegate;
    }

    // Visual width/thickness interpolation (4.0 DIP <-> 12.0 DIP).
    void SetVisualThicknessDip(float thickness_dip);
    [[nodiscard]] float GetVisualThicknessDip() const noexcept { return visual_thickness_dip_; }

    // Notifies proximity when cursor is near the scrollbar edge in parent viewport.
    void SetProximityExpanded(bool expanded);
    [[nodiscard]] bool IsExpanded() const noexcept {
        return is_proximity_expanded_ || IsHovered() || is_dragging_thumb_;
    }

    [[nodiscard]] RectF ComputeThumbLocalRect() const noexcept;

    // Widget overrides
    SizeF Measure(const SizeF& available_size_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseEnter(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnMouseCaptureLost() override;

private:
    [[nodiscard]] float ResolveTargetThicknessDip() const noexcept;
    void AnimateThicknessTo(float target_thickness_dip);
    void NotifyScrollChanged(float new_offset_dip);

    ScrollOrientation orientation_ = ScrollOrientation::Vertical;
    float content_size_dip_ = 0.0f;
    float viewport_size_dip_ = 0.0f;
    float scroll_offset_dip_ = 0.0f;

    float visual_thickness_dip_ = kCollapsedThicknessDip;
    AnimationHandle thickness_anim_handle_ = kInvalidAnimationHandle;

    bool is_proximity_expanded_ = false;
    bool is_dragging_thumb_ = false;
    bool delegate_wheel_to_parent_ = false;
    PointF drag_start_local_pos_dip_{0.0f, 0.0f};
    float drag_start_scroll_offset_dip_ = 0.0f;

    ScrollOffsetChangedCallback on_scroll_changed_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::ScrollBarControl;
using ui::ScrollOrientation;
} // namespace liteshell
