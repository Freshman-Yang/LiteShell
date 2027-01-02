#include "os/pch.h"
#include "os/system/UiAccessClient.h"
#include "ui/Widget.h"
#include "ui/controls/PopupMenuWindow.h"
#include "ui/controls/TooltipOverlay.h"

namespace liteshell::ui {

KeyModifiers QueryCurrentKeyModifiers() noexcept {
    auto is_down = [](int vk) noexcept -> bool {
        return ((::GetKeyState(vk) | ::GetAsyncKeyState(vk)) & 0x8000) != 0;
    };
    KeyModifiers mods = KeyModifiers::None;
    if (is_down(VK_CONTROL)) {
        mods = mods | KeyModifiers::Ctrl;
    }
    if (is_down(VK_SHIFT)) {
        mods = mods | KeyModifiers::Shift;
    }
    if (is_down(VK_MENU)) {
        mods = mods | KeyModifiers::Alt;
    }
    if (is_down(VK_LWIN) || is_down(VK_RWIN)) {
        mods = mods | KeyModifiers::Win;
    }
    if (is_down(VK_LBUTTON)) {
        mods = mods | KeyModifiers::LeftButton;
    }
    if (is_down(VK_RBUTTON)) {
        mods = mods | KeyModifiers::RightButton;
    }
    if (is_down(VK_MBUTTON)) {
        mods = mods | KeyModifiers::MiddleButton;
    }
    return mods;
}

KeyModifiers QueryMouseMessageKeyModifiers(WPARAM wparam) noexcept {
    const UINT mk = GET_KEYSTATE_WPARAM(wparam);
    KeyModifiers mods = KeyModifiers::None;
    if ((mk & MK_CONTROL) != 0) {
        mods = mods | KeyModifiers::Ctrl;
    }
    if ((mk & MK_SHIFT) != 0) {
        mods = mods | KeyModifiers::Shift;
    }
    if ((::GetKeyState(VK_MENU) & 0x8000) != 0) {
        mods = mods | KeyModifiers::Alt;
    }
    if ((mk & MK_LBUTTON) != 0) {
        mods = mods | KeyModifiers::LeftButton;
    }
    if ((mk & MK_RBUTTON) != 0) {
        mods = mods | KeyModifiers::RightButton;
    }
    if ((mk & MK_MBUTTON) != 0) {
        mods = mods | KeyModifiers::MiddleButton;
    }
    return mods;
}

// ============================================================================
// Widget Implementation
// ============================================================================

Widget::Widget() = default;

Widget::~Widget() {
    if (host_ != nullptr) {
        host_->NotifyWidgetDetaching(this);
    }
    for (auto& child : children_) {
        if (child) {
            child->parent_ = nullptr;
            child->SetHostRecursive(nullptr);
        }
    }
}

void Widget::SetId(std::string_view id_str) {
    debug_name_.assign(id_str.data(), id_str.size());
    id_ = HashFnv1a64(id_str);
}

void Widget::AddChild(const Ptr& child) {
    if (!child || child.get() == this) {
        return;
    }
    if (child->parent_ != nullptr) {
        child->parent_->RemoveChild(child);
    }
    child->parent_ = this;
    child->SetHostRecursive(GetHost());
    children_.push_back(child);
    Invalidate();
}

void Widget::InsertChild(size_t index, const Ptr& child) {
    if (!child || child.get() == this) {
        return;
    }
    if (child->parent_ != nullptr) {
        child->parent_->RemoveChild(child);
    }
    child->parent_ = this;
    child->SetHostRecursive(GetHost());
    if (index >= children_.size()) {
        children_.push_back(child);
    } else {
        children_.insert(children_.begin() + static_cast<std::ptrdiff_t>(index), child);
    }
    Invalidate();
}

bool Widget::RemoveChild(const Ptr& child) {
    if (!child) {
        return false;
    }
    for (auto it = children_.begin(); it != children_.end(); ++it) {
        if (*it == child) {
            if (auto* h = GetHost()) {
                h->NotifyWidgetDetaching(child.get());
            }
            child->parent_ = nullptr;
            child->SetHostRecursive(nullptr);
            children_.erase(it);
            Invalidate();
            return true;
        }
    }
    return false;
}

bool Widget::RemoveChildAt(size_t index) {
    if (index >= children_.size()) {
        return false;
    }
    auto child = children_[index];
    if (child) {
        if (auto* h = GetHost()) {
            h->NotifyWidgetDetaching(child.get());
        }
        child->parent_ = nullptr;
        child->SetHostRecursive(nullptr);
    }
    children_.erase(children_.begin() + static_cast<std::ptrdiff_t>(index));
    Invalidate();
    return true;
}

void Widget::ClearChildren() {
    auto* h = GetHost();
    for (auto& child : children_) {
        if (child) {
            if (h != nullptr) {
                h->NotifyWidgetDetaching(child.get());
            }
            child->parent_ = nullptr;
            child->SetHostRecursive(nullptr);
        }
    }
    children_.clear();
    Invalidate();
}

void Widget::SetHostRecursive(WidgetHost* host) noexcept {
    if (host_ != nullptr && host_ != host) {
        host_->NotifyWidgetDetaching(this);
    }
    host_ = host;
    for (auto& child : children_) {
        if (child) {
            child->SetHostRecursive(host);
        }
    }
}

WidgetHost* Widget::GetHost() const noexcept {
    if (host_ != nullptr) {
        return host_;
    }
    for (const Widget* p = parent_; p != nullptr; p = p->parent_) {
        if (p->host_ != nullptr) {
            return p->host_;
        }
    }
    return nullptr;
}

Widget* Widget::FindChildById(uint64_t id, bool recursive) noexcept {
    if (id == 0) {
        return nullptr;
    }
    for (const auto& child : children_) {
        if (child && child->id_ == id) {
            return child.get();
        }
    }
    if (recursive) {
        for (const auto& child : children_) {
            if (child) {
                if (auto* found = child->FindChildById(id, true)) {
                    return found;
                }
            }
        }
    }
    return nullptr;
}

Widget* Widget::FindChildById(std::string_view id_str, bool recursive) noexcept {
    return FindChildById(HashFnv1a64(id_str), recursive);
}

void Widget::SetBounds(const RectF& bounds_dip) {
    const RectF safe_bounds{
        bounds_dip.left,
        bounds_dip.top,
        (std::max)(bounds_dip.left, bounds_dip.right),
        (std::max)(bounds_dip.top, bounds_dip.bottom),
    };
    if (bounds_dip_ == safe_bounds) {
        return;
    }
    Invalidate();
    bounds_dip_ = safe_bounds;
    Invalidate();
}

void Widget::SetPosition(float x_dip, float y_dip) {
    SetBounds(RectF::FromXYWH(x_dip, y_dip, bounds_dip_.Width(), bounds_dip_.Height()));
}

void Widget::SetSize(float width_dip, float height_dip) {
    SetBounds(RectF::FromXYWH(bounds_dip_.left, bounds_dip_.top, width_dip, height_dip));
}

RectF Widget::GetWindowBounds() const noexcept {
    PointF origin = LocalToWindow(PointF{0.0f, 0.0f});
    return RectF::FromXYWH(origin.x, origin.y, bounds_dip_.Width(), bounds_dip_.Height());
}

PointF Widget::LocalToWindow(PointF local_pt_dip) const noexcept {
    PointF pt = local_pt_dip;
    for (const Widget* cur = this; cur != nullptr; cur = cur->parent_) {
        pt.x += cur->bounds_dip_.left + cur->render_offset_dip_.x;
        pt.y += cur->bounds_dip_.top + cur->render_offset_dip_.y;
    }
    return pt;
}

PointF Widget::WindowToLocal(PointF window_pt_dip) const noexcept {
    const PointF origin = LocalToWindow(PointF{0.0f, 0.0f});
    return PointF{window_pt_dip.x - origin.x, window_pt_dip.y - origin.y};
}

SizeF Widget::Measure(const SizeF& available_size_dip) {
    const float pad_h = layout_constraint_.padding.Horizontal();
    const float pad_v = layout_constraint_.padding.Vertical();

    const SizeF inner_avail{
        (std::max)(0.0f, available_size_dip.width - pad_h),
        (std::max)(0.0f, available_size_dip.height - pad_v),
    };

    const SizeF children_size = LayoutEngine::MeasureWidgetChildren(this, inner_avail);

    float w = (layout_constraint_.preferred_width_dip >= 0.0f)
                  ? layout_constraint_.preferred_width_dip
                  : (children_size.width + pad_h);
    float h = (layout_constraint_.preferred_height_dip >= 0.0f)
                  ? layout_constraint_.preferred_height_dip
                  : (children_size.height + pad_v);

    if (w <= 0.0f && bounds_dip_.Width() > 0.0f) {
        w = bounds_dip_.Width();
    }
    if (h <= 0.0f && bounds_dip_.Height() > 0.0f) {
        h = bounds_dip_.Height();
    }

    desired_size_dip_ = layout_constraint_.ClampSize(SizeF{w, h});
    return desired_size_dip_;
}

void Widget::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);
    const uint32_t dpi = (GetHost() != nullptr) ? GetHost()->GetDpi() : kDefaultSystemDpi;
    LayoutEngine::ArrangeWidgetChildren(this, GetContentLocalBounds(), dpi);
}

void Widget::SetVisible(bool visible) {
    if (visible_ == visible) {
        return;
    }
    Invalidate();
    visible_ = visible;
    if (!visible_) {
        if (auto* h = GetHost()) {
            h->NotifyWidgetDetaching(this);
        }
    }
    Invalidate();
}

bool Widget::IsEffectivelyVisible() const noexcept {
    for (const Widget* cur = this; cur != nullptr; cur = cur->parent_) {
        if (!cur->visible_) {
            return false;
        }
    }
    return true;
}

void Widget::SetEnabled(bool enabled) {
    if (enabled) {
        ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Disabled);
    } else {
        ModifyStateFlags(
            WidgetStateFlags::Disabled,
            WidgetStateFlags::Hovered | WidgetStateFlags::Pressed | WidgetStateFlags::Focused);
        if (auto* h = GetHost()) {
            if (h->GetFocusedWidget() == this) {
                h->SetFocusedWidget(nullptr);
            }
            if (h->GetCapturedWidget() == this) {
                h->ReleaseCapturedWidget(this);
            }
        }
    }
}

bool Widget::IsEffectivelyEnabled() const noexcept {
    for (const Widget* cur = this; cur != nullptr; cur = cur->parent_) {
        if (!cur->IsEnabled()) {
            return false;
        }
    }
    return true;
}

void Widget::SetOpacity(float opacity) {
    const float clamped = std::clamp(opacity, 0.0f, 1.0f);
    if (std::abs(opacity_ - clamped) > 0.001f) {
        opacity_ = clamped;
        Invalidate();
    }
}

void Widget::SetRenderOffsetDip(PointF offset_dip) {
    if (std::abs(render_offset_dip_.x - offset_dip.x) > 0.01f ||
        std::abs(render_offset_dip_.y - offset_dip.y) > 0.01f) {
        Invalidate();
        render_offset_dip_ = offset_dip;
        Invalidate();
    }
}

void Widget::SetStateFlags(WidgetStateFlags flags) {
    if (state_flags_ == flags) {
        return;
    }
    const WidgetStateFlags old_flags = state_flags_;
    state_flags_ = flags;
    OnStateChanged(old_flags, state_flags_);
    Invalidate();
}

void Widget::ModifyStateFlags(WidgetStateFlags add_flags, WidgetStateFlags remove_flags) {
    const WidgetStateFlags next = (state_flags_ & (~remove_flags)) | add_flags;
    SetStateFlags(next);
}

void Widget::RequestFocus(bool from_keyboard) {
    if (auto* h = GetHost()) {
        h->SetFocusedWidget(this, from_keyboard);
    }
}

void Widget::CaptureMouse() {
    if (auto* h = GetHost()) {
        h->SetCapturedWidget(this);
    }
}

void Widget::ReleaseMouseCapture() {
    if (auto* h = GetHost()) {
        h->ReleaseCapturedWidget(this);
    }
}

void Widget::Invalidate() {
    if (auto* h = GetHost()) {
        h->InvalidateRectDip(GetWindowBounds().Inflate(2.0f, 2.0f));
    }
}

void Widget::InvalidateLocalRect(const RectF& local_rect_dip) {
    if (auto* h = GetHost()) {
        const PointF win_tl = LocalToWindow(local_rect_dip.TopLeft());
        const RectF win_rect = RectF::FromXYWH(
            win_tl.x, win_tl.y, local_rect_dip.Width(), local_rect_dip.Height());
        h->InvalidateRectDip(win_rect.Inflate(2.0f, 2.0f));
    }
}

bool Widget::ContainsLocalPoint(PointF local_pos_dip) const noexcept {
    return GetLocalBounds().Contains(local_pos_dip);
}

Widget* Widget::HitTest(PointF window_pos_dip) {
    if (!visible_ || opacity_ <= 0.0f) {
        return nullptr;
    }

    const PointF local_pt = WindowToLocal(window_pos_dip);
    const bool inside_self = ContainsLocalPoint(local_pt);

    if (clip_to_bounds_ && !inside_self) {
        return nullptr;
    }

    // Reverse iteration: top-most Z-order child is tested first.
    for (auto it = children_.rbegin(); it != children_.rend(); ++it) {
        const auto& child = *it;
        if (child && child->IsVisible()) {
            if (Widget* hit_child = child->HitTest(window_pos_dip)) {
                return hit_child;
            }
        }
    }

    if (hit_test_visible_ && inside_self) {
        return this;
    }
    return nullptr;
}

void Widget::Paint(const PaintContext& ctx) {
    if (!visible_ || opacity_ <= 0.001f || !ctx.IsValid()) {
        return;
    }

    const RectF win_bounds = GetWindowBounds();
    if (win_bounds.IsEmpty()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() && !win_bounds.Intersects(ctx.clip_rect_dip) && clip_to_bounds_) {
        return;
    }

    D2D1_MATRIX_3X2_F saved_transform{};
    ctx.dc->GetTransform(&saved_transform);

    const D2D1_MATRIX_3X2_F local_transform =
        D2D1::Matrix3x2F::Translation(
            bounds_dip_.left + render_offset_dip_.x,
            bounds_dip_.top + render_offset_dip_.y) *
        saved_transform;
    ctx.dc->SetTransform(local_transform);

    const float effective_opacity = ctx.accumulated_opacity * opacity_ *
                                    (IsCutGhost() ? 0.50f : 1.0f);

    bool pushed_clip = false;
    if (clip_to_bounds_) {
        core::PushPixelSnappedClip(ctx.dc, GetLocalBounds(), ctx.scale_factor);
        pushed_clip = true;
    }

    PaintContext child_ctx = ctx;
    child_ctx.accumulated_opacity = effective_opacity;
    if (clip_to_bounds_ && !ctx.clip_rect_dip.IsEmpty()) {
        child_ctx.clip_rect_dip = ctx.clip_rect_dip.Intersect(win_bounds);
    }

    OnPaint(child_ctx);

    const auto children_snapshot = children_;
    for (const auto& child : children_snapshot) {
        if (child && child->GetParent() == this && child->IsVisible()) {
            child->Paint(child_ctx);
        }
    }

    OnPaintOverlay(child_ctx);

    if (pushed_clip) {
        ctx.dc->PopAxisAlignedClip();
    }

    ctx.dc->SetTransform(saved_transform);
}

void Widget::OnPaint(const PaintContext& ctx) {
    (void)ctx;
}

void Widget::DrawShadowedText(
    const PaintContext& ctx,
    IDWriteTextLayout* layout,
    PointF origin_dip,
    ID2D1Brush* foreground_brush,
    float shadow_offset_dip,
    float shadow_alpha) {
    if (!ctx.IsValid() || layout == nullptr || foreground_brush == nullptr) {
        return;
    }

    const float scale = (std::max)(1.0f, GetDpiScaleFactor(ctx.dpi));
    const float px_dip = 1.0f / scale;
    const float sx_px = std::round(origin_dip.x * scale);
    const float sy_px = std::round(origin_dip.y * scale);
    const float sx = sx_px * px_dip;
    const float sy = sy_px * px_dip;

    if (shadow_alpha > 0.01f && shadow_offset_dip > 0.0f) {
        // Use exact integer physical-pixel vertical offsets so Direct2D's vertical baseline
        // snapping never rounds differently across Western and CJK fallback font metrics.
        const float alpha_norm =
            std::clamp(shadow_alpha / 0.78f, 0.0f, 1.25f) * ctx.accumulated_opacity;
        const float clamped_off = std::clamp(shadow_offset_dip, 0.5f, 2.0f);
        const float halo_step_x = 0.5f * clamped_off;
        const float halo_px_y = (std::max)(1.0f, std::round(0.5f * clamped_off * scale));
        const float drop_px_y = (std::max)(1.0f, std::round(1.0f * clamped_off * scale));

        const float ring_alpha = std::clamp(0.24f * alpha_norm, 0.0f, 1.0f);
        if (ring_alpha > 0.005f) {
            if (auto* ring_brush = ctx.brushes->GetOrCreateSolidBrush(
                    ColorRgba{0.0f, 0.0f, 0.0f, ring_alpha})) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(sx - halo_step_x, sy),
                    layout,
                    ring_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(sx + halo_step_x, sy),
                    layout,
                    ring_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(sx, (sy_px - halo_px_y) * px_dip),
                    layout,
                    ring_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(sx, (sy_px + halo_px_y) * px_dip),
                    layout,
                    ring_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }

        const float drop_alpha = std::clamp(0.34f * alpha_norm, 0.0f, 1.0f);
        if (drop_alpha > 0.005f) {
            if (auto* drop_brush = ctx.brushes->GetOrCreateSolidBrush(
                    ColorRgba{0.0f, 0.0f, 0.0f, drop_alpha})) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(sx, (sy_px + drop_px_y) * px_dip),
                    layout,
                    drop_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }
    }

    ctx.dc->DrawTextLayout(
        D2D1::Point2F(sx, sy),
        layout,
        foreground_brush,
        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

ColorRgba Widget::ResolveInactiveSelectionFill(
    const core::BrushAndFontCache* brushes,
    bool is_hovered) noexcept {
    if (brushes == nullptr) {
        return ColorRgba{0.5f, 0.5f, 0.5f, is_hovered ? 0.21f : 0.16f};
    }
    const ColorRgba txt_pri = brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
    const bool is_dark = (txt_pri.r > 0.5f);
    const ColorRgba accent = brushes->GetBrushColor(
        is_dark ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
    const ColorRgba neutral = is_dark
        ? ColorRgba{0.82f, 0.84f, 0.88f, 1.0f}
        : ColorRgba{0.18f, 0.18f, 0.22f, 1.0f};
    constexpr float kAccentMix = 0.30f;
    const float alpha = is_dark
        ? (is_hovered ? 0.23f : 0.18f)
        : (is_hovered ? 0.21f : 0.16f);
    return ColorRgba{
        neutral.r + (accent.r - neutral.r) * kAccentMix,
        neutral.g + (accent.g - neutral.g) * kAccentMix,
        neutral.b + (accent.b - neutral.b) * kAccentMix,
        alpha,
    };
}

RectF Widget::DrawExpandableIconLabelCell(
    const PaintContext& ctx,
    const IconLabelRenderParams& params) {
    if (!ctx.IsValid() || params.cell_bounds_dip.IsEmpty()) {
        return params.cell_bounds_dip;
    }

    const bool is_hovered = HasWidgetState(params.state_flags, WidgetStateFlags::Hovered);
    const bool is_selected = HasWidgetState(params.state_flags, WidgetStateFlags::Selected);
    const bool is_focused = HasWidgetState(params.state_flags, WidgetStateFlags::Focused);
    const bool is_pressed = HasWidgetState(params.state_flags, WidgetStateFlags::Pressed);
    const bool is_cut_ghost = HasWidgetState(params.state_flags, WidgetStateFlags::CutGhost);
    const bool expand_full_label = is_hovered || is_selected;

    const float item_opacity = ctx.accumulated_opacity * (is_cut_ghost ? 0.50f : 1.0f);

    constexpr float kTopPadding = 6.0f;
    constexpr float kSidePadding = 4.0f;
    constexpr float kIconTextGap = 4.0f;
    constexpr float kBottomPadding = 6.0f;

    const float cell_w = params.cell_bounds_dip.Width();
    const float text_max_w = (std::max)(16.0f, cell_w - kSidePadding * 2.0f);
    const float collapsed_text_h = static_cast<float>((std::max)(1u, params.collapsed_max_lines)) * 16.5f;
    const float max_text_h = expand_full_label ? 160.0f : collapsed_text_h;

    auto* base_format = params.pre_resolved_text_format
                            ? params.pre_resolved_text_format
                            : ctx.brushes->GetOrCreateTextFormat(
                                  L"Segoe UI Variable Text",
                                  12.0f,
                                  DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_TEXT_ALIGNMENT_CENTER,
                                  DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                                  DWRITE_WORD_WRAPPING_WRAP);

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (!params.label_text.empty() && base_format != nullptr) {
        layout = ctx.brushes->GetOrCreateTextLayout(
            params.label_text,
            base_format,
            text_max_w,
            max_text_h,
            !expand_full_label);
    }

    float measured_text_h = collapsed_text_h;
    if (expand_full_label && layout) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            measured_text_h = std::ceil(tm.height);
        }
    }

    const float content_h = kTopPadding + params.icon_size_dip + kIconTextGap + measured_text_h + kBottomPadding;
    const float visual_h = expand_full_label
                               ? (std::max)(params.cell_bounds_dip.Height(), content_h)
                               : params.cell_bounds_dip.Height();

    const RectF plate_rect = RectF::FromXYWH(
        params.cell_bounds_dip.left,
        params.cell_bounds_dip.top,
        cell_w,
        visual_h);

    // 1. Highlight background plate when Hovered or Selected
    if (is_selected || is_hovered || is_pressed || is_focused) {
        const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
            D2D1::RectF(plate_rect.left, plate_rect.top, plate_rect.right, plate_rect.bottom),
            params.corner_radius_dip,
            params.corner_radius_dip);

        if (is_selected || is_hovered || is_pressed) {
            ColorRgba fill_col{};
            if (is_selected) {
                if (params.selection_inactive) {
                    fill_col = ResolveInactiveSelectionFill(ctx.brushes, is_hovered);
                } else {
                    fill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::SelectionFill);
                }
            } else {
                fill_col = is_pressed
                               ? ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay)
                               : ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            }
            fill_col.a *= item_opacity;

            if (auto* fill_brush = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
                ctx.dc->FillRoundedRectangle(rrect, fill_brush);
            }
        }

        // Stroke only the single focused item so Ctrl+A / marquee multi-selection
        // in grid views never stacks dozens of DrawRoundedRectangle calls in one frame.
        if (is_focused) {
            ColorRgba border_col = is_selected
                ? ctx.brushes->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(0.75f * item_opacity)
                : ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus).WithAlpha(0.90f * item_opacity);
            if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                ctx.dc->DrawRoundedRectangle(rrect, border_brush, is_selected ? 1.25f : 1.0f);
            }
        }
    }

    // 2. Icon rendering (with 50% opacity when CutGhost Ctrl+X, pixel-snapped for crisp DPI)
    const float icon_x = LayoutEngine::SnapDipToPixel(
        params.cell_bounds_dip.left + (cell_w - params.icon_size_dip) * 0.5f, ctx.dpi);
    const float icon_y = LayoutEngine::SnapDipToPixel(
        params.cell_bounds_dip.top + kTopPadding, ctx.dpi);
    const RectF icon_rect = RectF::FromXYWH(icon_x, icon_y, params.icon_size_dip, params.icon_size_dip);

    if (params.icon_bitmap != nullptr) {
        const D2D1_SIZE_U bmp_px = params.icon_bitmap->GetPixelSize();
        const D2D1_SIZE_F bmp_sz = params.icon_bitmap->GetSize();
        const bool is_square_bmp = (bmp_px.width == bmp_px.height);
        const RectF draw_rc = is_square_bmp
                                  ? LayoutEngine::SnapRectSizePreservingToPixels(icon_rect, ctx.dpi)
                                  : LayoutEngine::FitBitmapRectInSlot(
                                        icon_rect, bmp_sz.width, bmp_sz.height, AspectFitVerticalAlign::Bottom, ctx.dpi);
        const uint32_t dest_w_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
        const uint32_t dest_h_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
        const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
        const D2D1_RECT_F d2d_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
        ctx.dc->DrawBitmap(
            params.icon_bitmap,
            &d2d_rc,
            item_opacity,
            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
            nullptr);
    } else {
        ColorRgba icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentLight).WithAlpha(item_opacity);
        if (auto* icon_brush = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                params.fallback_glyph,
                icon_rect,
                icon_brush,
                params.icon_size_dip * 0.75f);
        }
    }

    // Optional shortcut arrow badge in bottom-left of icon
    if (params.show_shortcut_arrow) {
        const float badge_size = (std::max)(12.0f, params.icon_size_dip * 0.30f);
        const RectF badge_rect = RectF::FromXYWH(
            icon_rect.left,
            icon_rect.bottom - badge_size,
            badge_size,
            badge_size);
        const D2D1_ROUNDED_RECT badge_bg = D2D1::RoundedRect(
            D2D1::RectF(badge_rect.left, badge_rect.top, badge_rect.right, badge_rect.bottom),
            3.0f,
            3.0f);
        if (auto* bg_b = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.10f, 0.10f, 0.14f, 0.85f * item_opacity})) {
            ctx.dc->FillRoundedRectangle(badge_bg, bg_b);
        }
        if (auto* fg_b = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.95f * item_opacity})) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::ShortcutArrow,
                badge_rect,
                fg_b,
                badge_size * 0.75f);
        }
    }

    // 3. Label text rendering (with desktop drop shadow if requested)
    if (layout) {
        const PointF text_origin{
            LayoutEngine::SnapDipToPixel(params.cell_bounds_dip.left + kSidePadding, ctx.dpi),
            LayoutEngine::SnapDipToPixel(icon_rect.bottom + kIconTextGap, ctx.dpi),
        };
        // Native Windows 10/11 Desktop icon labels always render crisp pure white (#FFFFFF)
        // over a soft dark halo in both Light and Dark themes so labels stay legible over wallpapers.
        ID2D1Brush* text_brush = nullptr;
        if (!params.draw_desktop_text_shadow && item_opacity >= 0.999f) {
            text_brush = ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary);
        } else {
            const ColorRgba text_col =
                params.draw_desktop_text_shadow
                    ? ColorRgba{1.0f, 1.0f, 1.0f, item_opacity}
                    : ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).WithAlpha(item_opacity);
            text_brush = ctx.brushes->GetOrCreateSolidBrush(text_col);
        }
        if (text_brush != nullptr) {
            if (params.draw_desktop_text_shadow) {
                DrawShadowedText(ctx, layout.Get(), text_origin, text_brush, 1.0f, 0.78f);
            } else {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_origin.x, text_origin.y),
                    layout.Get(),
                    text_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }

    return plate_rect;
}

// ============================================================================
// WidgetHost Implementation
// ============================================================================

namespace {

[[nodiscard]] std::vector<Widget::Ptr> BuildBubbleChain(Widget* start) {
    std::vector<Widget::Ptr> chain;
    for (Widget* cur = start; cur != nullptr; cur = cur->GetParent()) {
        if (auto locked = cur->weak_from_this().lock()) {
            chain.push_back(std::move(locked));
        }
    }
    return chain;
}

// Shared on-demand DwmFlush() VSync frame pacer for all active WidgetHosts.
// - While >=1 window has active animations, posts coalesced WM_TIMER(kInternalFrameTimerId)
//   messages locked to DWM VBlank (full 60/120/144/180/240Hz instead of 63Hz SetTimer).
// - When idle, sleeps on a condition variable (0% CPU, 0 CS/s) and exits its worker thread
//   cleanly after 5 seconds of inactivity so idle thread count stays 0.
class SharedVsyncFramePacer final {
public:
    static SharedVsyncFramePacer& Instance() noexcept {
        static auto* s_instance = new SharedVsyncFramePacer();
        return *s_instance;
    }

    bool Register(HWND hwnd, UINT_PTR timer_id, std::shared_ptr<std::atomic<bool>> pending_flag) noexcept {
        if (hwnd == nullptr || !pending_flag) {
            return false;
        }
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& t : targets_) {
                if (t.hwnd == hwnd && t.timer_id == timer_id) {
                    t.pending = std::move(pending_flag);
                    cv_.notify_one();
                    return true;
                }
            }
            targets_.push_back(Target{hwnd, timer_id, std::move(pending_flag)});
            if (!thread_running_) {
                if (worker_.joinable()) {
                    worker_.join();
                }
                thread_running_ = true;
                worker_ = std::thread([this]() { ThreadMain(); });
            }
            cv_.notify_one();
            return true;
        } catch (...) {
            return false;
        }
    }

    void Unregister(HWND hwnd, UINT_PTR timer_id) noexcept {
        if (hwnd == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        std::erase_if(targets_, [hwnd, timer_id](const Target& t) {
            return t.hwnd == hwnd && t.timer_id == timer_id;
        });
    }

private:
    struct Target {
        HWND hwnd = nullptr;
        UINT_PTR timer_id = 0;
        std::shared_ptr<std::atomic<bool>> pending;
        uint32_t skipped_pulses = 0;
    };

    SharedVsyncFramePacer() = default;

    static void WaitFallbackHighResMs(HANDLE& h_timer, uint32_t delay_ms) noexcept {
        if (h_timer == nullptr) {
            h_timer = ::CreateWaitableTimerExW(
                nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (h_timer == nullptr) {
                h_timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
            }
        }
        if (h_timer != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(delay_ms) * 10000LL;
            if (::SetWaitableTimer(h_timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
                ::WaitForSingleObject(h_timer, delay_ms + 16u);
                return;
            }
        }
        ::Sleep(delay_ms);
    }

    void ThreadMain() noexcept {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        HANDLE fallback_timer = nullptr;
        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        std::vector<HWND> stale_hwnds;

        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (targets_.empty()) {
                    const bool woke_with_work = cv_.wait_for(
                        lock,
                        std::chrono::seconds(5),
                        [this]() { return !targets_.empty(); });
                    if (!woke_with_work) {
                        thread_running_ = false;
                        break;
                    }
                }
            }

            LARGE_INTEGER t0{}, t1{};
            ::QueryPerformanceCounter(&t0);
            const HRESULT hr = ::DwmFlush();
            ::QueryPerformanceCounter(&t1);
            const double flush_ms = (freq.QuadPart > 0)
                ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                   static_cast<double>(freq.QuadPart))
                : 0.0;
            if (FAILED(hr) || flush_ms < 0.8) {
                // Guard against headless/RDP/display-off where DwmFlush returns immediately.
                WaitFallbackHighResMs(fallback_timer, 8u);
            }

            stale_hwnds.clear();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& t : targets_) {
                    if (!t.pending) {
                        continue;
                    }
                    if (t.pending->load(std::memory_order_acquire)) {
                        // Deadman guard: if a window deferred RenderToSurface (e.g. occluded/modal)
                        // for > 24 VBlanks, release the gate so animations can never stall permanently.
                        if (++t.skipped_pulses < 24u) {
                            continue;
                        }
                        t.pending->store(false, std::memory_order_release);
                    }
                    t.skipped_pulses = 0;
                    if (!t.pending->exchange(true, std::memory_order_acq_rel)) {
                        if (::PostMessageW(t.hwnd, WM_TIMER, t.timer_id, 0) == FALSE) {
                            t.pending->store(false, std::memory_order_release);
                            if (::IsWindow(t.hwnd) == FALSE) {
                                stale_hwnds.push_back(t.hwnd);
                            }
                        }
                    }
                }
                if (!stale_hwnds.empty()) {
                    std::erase_if(targets_, [&stale_hwnds](const Target& t) {
                        return std::find(stale_hwnds.begin(), stale_hwnds.end(), t.hwnd) != stale_hwnds.end();
                    });
                }
            }
        }

        if (fallback_timer != nullptr) {
            ::CloseHandle(fallback_timer);
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Target> targets_;
    std::thread worker_;
    bool thread_running_ = false;
};

} // namespace

WidgetHost::WidgetHost()
    : vsync_tick_pending_(std::make_shared<std::atomic<bool>>(false)),
      tooltip_(std::make_unique<TooltipOverlay>()) {
    animations_.SetFrameInvalidationCallback([this]() {
        // Only fall back to full-window InvalidateAll() if no animation callback
        // in the current tick recorded a partial Widget::Invalidate() dirty rect.
        if (in_animation_tick_) {
            if (!frame_dirty_rect_recorded_) {
                InvalidateAll();
            }
        } else if (surface_ == nullptr || !surface_->HasDirtyRegion()) {
            InvalidateAll();
        }
    });
    animations_.SetActiveStateChangedCallback([this](bool) {
        SyncFrameTimerState();
    });
}

WidgetHost::~WidgetHost() {
    StopFramePacing(hwnd_);
    StopTooltipDelayTimer(hwnd_);
    StopCaretBlinkTimer();
    animations_.SetActiveStateChangedCallback(nullptr);
    animations_.SetFrameInvalidationCallback(nullptr);
    animations_.CancelAll(false);
    if (root_) {
        root_->SetHostRecursive(nullptr);
    }
}

void WidgetHost::BindWindowAndSurface(
    HWND hwnd,
    SwapChainSurface* surface,
    RenderEngine* engine,
    BrushAndFontCache* brushes,
    TextureResourcePool* textures) {
    if (hwnd_ != hwnd) {
        StopFramePacing(hwnd_);
        StopTooltipDelayTimer(hwnd_);
        StopCaretBlinkTimer();
        has_last_present_time_ = false;
        skipped_present_since_last_render_ = false;
    }
    hwnd_ = hwnd;
    surface_ = surface;
    engine_ = engine;
    brushes_ = brushes;
    textures_ = textures;
    if (surface_ != nullptr) {
        dpi_ = surface_->GetDpi();
    }
    smoothed_present_interval_ms_ = QueryMonitorFramePeriodMs();
    SyncFrameTimerState();
}

void WidgetHost::SetExternalFrameDriver(bool external) noexcept {
    if (external_frame_driver_ == external) {
        return;
    }
    external_frame_driver_ = external;
    if (external_frame_driver_) {
        StopFramePacing(hwnd_);
        StopTooltipDelayTimer(hwnd_);
    } else {
        SyncFrameTimerState();
    }
}

bool WidgetHost::HasActiveFrameWork() const noexcept {
    return animations_.HasActiveAnimations() || (tooltip_ && tooltip_->IsAnimating());
}

void WidgetHost::SetInternalTooltipEnabled(bool enabled) {
    if (enabled) {
        if (!tooltip_) {
            tooltip_ = std::make_unique<TooltipOverlay>();
        }
    } else if (tooltip_) {
        DismissTooltipWithInvalidate();
        tooltip_.reset();
        SyncFrameTimerState();
    }
}

float WidgetHost::QueryMonitorFramePeriodMs() const noexcept {
    if (hwnd_ != nullptr) {
        HMONITOR hmon = ::MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        if (hmon != nullptr) {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hmon, &mi) != FALSE) {
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (::EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) != FALSE &&
                    dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 500) {
                    return 1000.0f / static_cast<float>(dm.dmDisplayFrequency);
                }
            }
        }
    }
    return 16.667f;
}

uint32_t WidgetHost::QueryMonitorFrameIntervalMs() const noexcept {
    return (std::max)(4u, static_cast<uint32_t>(QueryMonitorFramePeriodMs()));
}

void WidgetHost::StopFramePacing(HWND target_hwnd) noexcept {
    if (target_hwnd != nullptr) {
        SharedVsyncFramePacer::Instance().Unregister(target_hwnd, kInternalFrameTimerId);
        if (using_fallback_wm_timer_ && ::IsWindow(target_hwnd) != FALSE) {
            ::KillTimer(target_hwnd, kInternalFrameTimerId);
        }
    }
    if (vsync_tick_pending_) {
        vsync_tick_pending_->store(false, std::memory_order_release);
    }
    internal_timer_running_ = false;
    using_fallback_wm_timer_ = false;
}

void WidgetHost::StopTooltipDelayTimer(HWND target_hwnd) noexcept {
    if (tooltip_delay_timer_running_ && target_hwnd != nullptr && ::IsWindow(target_hwnd) != FALSE) {
        ::KillTimer(target_hwnd, kInternalTooltipTimerId);
    }
    tooltip_delay_timer_running_ = false;
    has_last_tooltip_timer_time_ = false;
}

void WidgetHost::SyncFrameTimerState(std::optional<bool> visibility_override) noexcept {
    const bool window_valid = (hwnd_ != nullptr) && (::IsWindow(hwnd_) != FALSE);
    const bool window_visible = visibility_override.has_value()
                                    ? *visibility_override
                                    : (window_valid &&
                                       (::IsWindowVisible(hwnd_) != FALSE) &&
                                       (::IsIconic(hwnd_) == FALSE));
    const bool tooltip_fading = tooltip_ && tooltip_->IsVisible() && tooltip_->IsAnimating();
    const bool tooltip_waiting_delay = tooltip_ && tooltip_->HasPendingTimer() && !tooltip_fading;
    const bool anim_active_visual = animations_.HasActiveVisualAnimations();
    const bool anim_waiting_delay = animations_.HasActiveAnimations() && !anim_active_visual;

    // Only engage the high-frequency VSync pacer for actual visual animations (never for
    // silent hover tooltip delays, delayed-only tracks, or externally driven hosts).
    const bool should_run_vsync =
        !external_frame_driver_ &&
        window_valid &&
        window_visible &&
        (anim_active_visual || tooltip_fading);

    if (should_run_vsync && !internal_timer_running_) {
        if (vsync_tick_pending_) {
            vsync_tick_pending_->store(false, std::memory_order_release);
        }
        bool started = SharedVsyncFramePacer::Instance().Register(
            hwnd_, kInternalFrameTimerId, vsync_tick_pending_);
        if (started) {
            using_fallback_wm_timer_ = false;
        } else if (::SetTimer(hwnd_, kInternalFrameTimerId, QueryMonitorFrameIntervalMs(), nullptr) != 0) {
            started = true;
            using_fallback_wm_timer_ = true;
        }
        if (started) {
            internal_timer_running_ = true;
            if (smoothed_present_interval_ms_ <= 1.0f) {
                smoothed_present_interval_ms_ = QueryMonitorFramePeriodMs();
            }
            last_vsync_tick_time_ = std::chrono::steady_clock::now();
            has_last_vsync_tick_time_ = true;
            has_last_present_time_ = false;
            skipped_present_since_last_render_ = false;
            animations_.ResetClock();
        }
    } else if (!should_run_vsync && internal_timer_running_) {
        StopFramePacing(hwnd_);
        has_last_vsync_tick_time_ = false;
        has_last_present_time_ = false;
        skipped_present_since_last_render_ = false;
        animations_.ResetClock();
    }

    // Use a lightweight 60ms Win32 timer for silent tooltip/animation delay countdowns (zero VSync wakeups).
    const bool should_run_tooltip_delay =
        !external_frame_driver_ &&
        window_valid &&
        window_visible &&
        (tooltip_waiting_delay || anim_waiting_delay) &&
        !should_run_vsync;
    if (should_run_tooltip_delay && !tooltip_delay_timer_running_) {
        if (::SetTimer(hwnd_, kInternalTooltipTimerId, 60u, nullptr) != 0) {
            tooltip_delay_timer_running_ = true;
            last_tooltip_timer_time_ = std::chrono::steady_clock::now();
            has_last_tooltip_timer_time_ = true;
        }
    } else if (!should_run_tooltip_delay && tooltip_delay_timer_running_) {
        StopTooltipDelayTimer(hwnd_);
    }

    SyncCaretTimerState(visibility_override);
}

void WidgetHost::SyncCaretTimerState(std::optional<bool> visibility_override) noexcept {
    const bool window_valid = (hwnd_ != nullptr) && (::IsWindow(hwnd_) != FALSE);
    const bool window_visible = visibility_override.has_value()
                                    ? *visibility_override
                                    : (window_valid &&
                                       (::IsWindowVisible(hwnd_) != FALSE) &&
                                       (::IsIconic(hwnd_) == FALSE));
    const bool wants_blink = (focused_widget_ != nullptr) &&
                             focused_widget_->IsEffectivelyVisible() &&
                             focused_widget_->IsEffectivelyEnabled() &&
                             focused_widget_->WantsCaretBlinkTimer();
    const UINT raw_blink_ms = (window_valid && window_visible && wants_blink)
                                  ? ::GetCaretBlinkTime()
                                  : 0u;
    if (raw_blink_ms != 0u && raw_blink_ms != INFINITE) {
        if (!caret_timer_running_) {
            const UINT safe_ms = std::clamp(raw_blink_ms, 100u, 5000u);
            if (::SetTimer(hwnd_, kInternalCaretTimerId, safe_ms, nullptr) != 0) {
                caret_timer_running_ = true;
            }
        }
    } else if (caret_timer_running_) {
        if (window_valid) {
            ::KillTimer(hwnd_, kInternalCaretTimerId);
        }
        caret_timer_running_ = false;
    }
}

void WidgetHost::RestartCaretBlinkTimer() noexcept {
    const bool window_valid = (hwnd_ != nullptr) && (::IsWindow(hwnd_) != FALSE);
    const bool window_visible = window_valid &&
                                (::IsWindowVisible(hwnd_) != FALSE) &&
                                (::IsIconic(hwnd_) == FALSE);
    const bool wants_blink = (focused_widget_ != nullptr) &&
                             focused_widget_->IsEffectivelyVisible() &&
                             focused_widget_->IsEffectivelyEnabled() &&
                             focused_widget_->WantsCaretBlinkTimer();
    if (!wants_blink) {
        StopCaretBlinkTimer();
        return;
    }
    const UINT raw_blink_ms = ::GetCaretBlinkTime();
    if (!window_visible || raw_blink_ms == 0u || raw_blink_ms == INFINITE) {
        StopCaretBlinkTimer();
        return;
    }
    const UINT safe_ms = std::clamp(raw_blink_ms, 100u, 5000u);
    if (::SetTimer(hwnd_, kInternalCaretTimerId, safe_ms, nullptr) != 0) {
        caret_timer_running_ = true;
    }
}

void WidgetHost::StopCaretBlinkTimer() noexcept {
    if (caret_timer_running_ && hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::KillTimer(hwnd_, kInternalCaretTimerId);
    }
    caret_timer_running_ = false;
}

void WidgetHost::SetRootWidget(const Widget::Ptr& root) {
    if (root_ == root) {
        return;
    }
    if (root_) {
        NotifyWidgetDetaching(root_.get());
        root_->SetHostRecursive(nullptr);
    }
    root_ = root;
    if (root_) {
        root_->SetHostRecursive(this);
    }
    InvalidateAll();
    SyncFrameTimerState();
}

void WidgetHost::SetDpi(uint32_t dpi) noexcept {
    if (dpi > 0 && dpi_ != dpi) {
        dpi_ = dpi;
        InvalidateAll();
    }
}

void WidgetHost::SetInvalidateCallback(InvalidateCallback callback) {
    invalidate_callback_ = std::move(callback);
}

void WidgetHost::SetTextInputFocusCallback(TextInputFocusCallback callback) {
    text_input_focus_callback_ = std::move(callback);
}

void WidgetHost::UpdateLayout(const SizeF& viewport_size_dip) {
    if (!root_) {
        return;
    }
    const SizeF safe_size{
        (std::max)(0.0f, viewport_size_dip.width),
        (std::max)(0.0f, viewport_size_dip.height),
    };
    root_->Measure(safe_size);
    root_->Arrange(RectF::FromXYWH(0.0f, 0.0f, safe_size.width, safe_size.height));
}

bool WidgetHost::TickFrame(float delta_ms) {
    frame_dirty_rect_recorded_ = false;
    bool anim_updated = false;
    {
        struct ScopedAnimTickGuard {
            bool& flag;
            explicit ScopedAnimTickGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedAnimTickGuard() noexcept { flag = false; }
        } anim_guard{in_animation_tick_};
        anim_updated = animations_.Tick(delta_ms);
    }

    SizeF host_size{};
    if (surface_ != nullptr) {
        host_size = surface_->GetSizeDip();
    } else if (root_) {
        host_size = root_->GetBounds().Size();
    }

    bool tooltip_updated = false;
    if (tooltip_) {
        if (PopupMenuWindow::IsSharedMenuOpenForOwner(hwnd_)) {
            if (tooltip_->IsVisible() || tooltip_->HasPendingTimer()) {
                DismissTooltipWithInvalidate();
                tooltip_updated = true;
            }
        } else {
            tooltip_updated = tooltip_->Tick(delta_ms, host_size, brushes_);
            if (tooltip_updated) {
                InvalidateRectDip(tooltip_->GetBoundsDip().Inflate(4.0f, 4.0f));
            }
        }
    }

    if ((anim_updated || tooltip_updated) && !frame_dirty_rect_recorded_) {
        InvalidateAll();
    }

    SyncFrameTimerState();
    return anim_updated || tooltip_updated || frame_dirty_rect_recorded_;
}

bool WidgetHost::TickVSyncFrame() {
    const auto now = std::chrono::steady_clock::now();
    // Predict the actual presentation time of the frame we are about to draw so that
    // asynchronous DwmFlush() wakeups beating against DXGI Present() / VRR cadence never
    // produce alternating short/long dt steps (eliminates beat-frequency judder on any display).
    // When previous VBlanks intentionally skipped Present (paced/deduped scroll ticks), anchor
    // directly to `now` so skipped intervals never skew predicted display phase.
    auto target_display_time = now;
    if (has_last_present_time_ && !skipped_present_since_last_render_) {
        const std::chrono::duration<float, std::milli> since_present = now - last_present_time_;
        const float period_ms = std::clamp(smoothed_present_interval_ms_, 2.0f, 33.333f);
        if (since_present.count() >= 0.0f && since_present.count() < period_ms * 1.5f) {
            const auto predicted_present =
                last_present_time_ +
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<float, std::milli>(period_ms));
            const auto min_future = now + std::chrono::microseconds(500);
            target_display_time = (predicted_present > min_future) ? predicted_present : min_future;
        }
    }

    float delta_ms = std::clamp(smoothed_present_interval_ms_, 2.0f, 16.667f);
    if (has_last_vsync_tick_time_) {
        const std::chrono::duration<float, std::milli> elapsed =
            target_display_time - last_vsync_tick_time_;
        delta_ms = std::clamp(elapsed.count(), 1.0f, 50.0f);
    }
    last_vsync_tick_time_ = target_display_time;
    has_last_vsync_tick_time_ = true;

    const bool updated = TickFrame(delta_ms);
    if (!updated && (surface_ == nullptr || !surface_->HasDirtyRegion())) {
        skipped_present_since_last_render_ = true;
    }
    if (!HasActiveFrameWork()) {
        has_last_vsync_tick_time_ = false;
        has_last_present_time_ = false;
        skipped_present_since_last_render_ = false;
    }
    return updated;
}

void WidgetHost::SuspendAnimationTimer() noexcept {
    StopFramePacing(hwnd_);
    StopTooltipDelayTimer(hwnd_);
    StopCaretBlinkTimer();
    has_last_vsync_tick_time_ = false;
    has_last_present_time_ = false;
    skipped_present_since_last_render_ = false;
    animations_.ResetClock();
}

void WidgetHost::PaintTree(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (root_ && root_->IsVisible()) {
        root_->Paint(ctx);
    }
    if (tooltip_ && tooltip_->IsVisible() && !PopupMenuWindow::IsSharedMenuOpenForOwner(hwnd_)) {
        tooltip_->Paint(ctx);
    }
    if (HasActiveFrameWork() != (internal_timer_running_ || tooltip_delay_timer_running_)) {
        SyncFrameTimerState();
    }
    if (!in_render_pass_ && vsync_tick_pending_) {
        vsync_tick_pending_->store(false, std::memory_order_release);
    }
}

bool WidgetHost::RenderToSurface(std::optional<ColorRgba> clear_color, bool wait_for_vblank) {
    if (in_render_pass_ || surface_ == nullptr || !surface_->IsValid() || brushes_ == nullptr) {
        return false;
    }

    if (!surface_->BeginDraw(clear_color)) {
        return false;
    }

    struct ScopedRenderPassGuard {
        bool& flag;
        explicit ScopedRenderPassGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedRenderPassGuard() noexcept { flag = false; }
    } render_guard{in_render_pass_};

    PaintContext ctx{};
    ctx.dc = surface_->GetDeviceContext();
    ctx.brushes = brushes_;
    ctx.textures = textures_;
    ctx.engine = engine_;
    ctx.dpi = surface_->GetDpi();
    ctx.scale_factor = surface_->GetScaleFactor();
    ctx.clip_rect_dip = surface_->GetDirtyBoundsDip();
    ctx.accumulated_opacity = 1.0f;
    ctx.force_opaque_surface = force_opaque_surface_;

    PaintTree(ctx);

    const bool presented = surface_->EndDrawAndPresent(wait_for_vblank);
    if (presented) {
        if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
            ::ValidateRect(hwnd_, nullptr);
        }
        const auto present_now = std::chrono::steady_clock::now();
        if (has_last_present_time_ && !skipped_present_since_last_render_) {
            const std::chrono::duration<float, std::milli> present_dt = present_now - last_present_time_;
            if (present_dt.count() >= 2.0f && present_dt.count() <= 40.0f) {
                smoothed_present_interval_ms_ =
                    smoothed_present_interval_ms_ * 0.7f + present_dt.count() * 0.3f;
            }
        } else if (!has_last_present_time_ && internal_timer_running_) {
            // Anchor Frame-0 synchronous presentation (e.g. inside WM_MOUSEWHEEL) so Frame-1
            // advances by exactly one display period with zero initial phase jump.
            last_vsync_tick_time_ = present_now;
            has_last_vsync_tick_time_ = true;
        }
        last_present_time_ = present_now;
        has_last_present_time_ = true;
        skipped_present_since_last_render_ = false;
    }
    if (vsync_tick_pending_) {
        vsync_tick_pending_->store(false, std::memory_order_release);
    }
    return presented;
}

void WidgetHost::InvalidateRectDip(const RectF& dirty_rect_dip) {
    if (in_render_pass_ || dirty_rect_dip.IsEmpty()) {
        return;
    }
    frame_dirty_rect_recorded_ = true;
    if (surface_ != nullptr) {
        surface_->InvalidateRect(dirty_rect_dip);
    }
    if (invalidate_callback_) {
        invalidate_callback_(dirty_rect_dip);
    } else if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WidgetHost::InvalidateAll() {
    if (in_render_pass_) {
        return;
    }
    frame_dirty_rect_recorded_ = true;
    if (surface_ != nullptr) {
        surface_->Invalidate();
    }
    if (invalidate_callback_) {
        SizeF sz = (surface_ != nullptr)
                       ? surface_->GetSizeDip()
                       : (root_ ? root_->GetBounds().Size() : SizeF{});
        if (sz.width <= 0.0f || sz.height <= 0.0f) {
            RECT rc{};
            if (hwnd_ != nullptr && ::GetClientRect(hwnd_, &rc) != FALSE) {
                sz.width = (std::max)(1.0f, PhysicalToDip(rc.right - rc.left, dpi_));
                sz.height = (std::max)(1.0f, PhysicalToDip(rc.bottom - rc.top, dpi_));
            } else {
                sz = SizeF{1.0f, 1.0f};
            }
        }
        invalidate_callback_(RectF::FromXYWH(0.0f, 0.0f, sz.width, sz.height));
    } else if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WidgetHost::SetFocusedWidget(Widget* widget, bool from_keyboard) {
    if (widget != nullptr && (!widget->IsEffectivelyVisible() || !widget->IsEffectivelyEnabled())) {
        return;
    }
    const bool next_kb = (widget != nullptr) ? from_keyboard : false;
    if (focused_widget_ == widget) {
        if (focus_from_keyboard_ != next_kb) {
            focus_from_keyboard_ = next_kb;
            if (focused_widget_ != nullptr) {
                focused_widget_->Invalidate();
            }
        }
        return;
    }

    Widget* prev = focused_widget_;
    const bool prev_wants_text = (prev != nullptr && prev->GetImeCaretRectDip().has_value());
    auto prev_guard = (prev != nullptr) ? prev->weak_from_this().lock() : Widget::Ptr{};
    auto next_guard = (widget != nullptr) ? widget->weak_from_this().lock() : Widget::Ptr{};
    focused_widget_ = widget;
    focus_from_keyboard_ = next_kb;

    if (prev != nullptr) {
        prev->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Focused);
        prev->OnFocusLost();
    }
    const bool next_valid =
        (focused_widget_ != nullptr && focused_widget_ == widget && focused_widget_->GetHost() == this);
    if (next_valid) {
        focused_widget_->ModifyStateFlags(WidgetStateFlags::Focused, WidgetStateFlags::None);
        focused_widget_->OnFocusGained();
    }
    const bool next_wants_text =
        (focused_widget_ != nullptr &&
         focused_widget_->GetHost() == this &&
         focused_widget_->GetImeCaretRectDip().has_value());
    if (next_wants_text != prev_wants_text && text_input_focus_callback_) {
        auto cb = text_input_focus_callback_;
        cb(next_wants_text);
    }
    if (next_valid && focused_widget_ == widget) {
        UpdateImeCandidateWindowPosition();
    }
    SyncCaretTimerState();
}

void WidgetHost::SetFocusFromKeyboard(bool from_keyboard) {
    const bool next_kb = (focused_widget_ != nullptr) ? from_keyboard : false;
    if (focus_from_keyboard_ != next_kb) {
        focus_from_keyboard_ = next_kb;
        if (focused_widget_ != nullptr) {
            focused_widget_->Invalidate();
        }
    }
}

void WidgetHost::CollectFocusableWidgets(Widget* node, std::vector<Widget*>& out_list) {
    if (node == nullptr || !node->IsVisible() || !node->IsEnabled()) {
        return;
    }
    if (node->IsFocusable()) {
        out_list.push_back(node);
    }
    for (const auto& child : node->GetChildren()) {
        CollectFocusableWidgets(child.get(), out_list);
    }
}

bool WidgetHost::MoveFocusByTab(bool forward) {
    if (!root_) {
        return false;
    }
    std::vector<Widget*> focusables;
    CollectFocusableWidgets(root_.get(), focusables);
    if (focusables.empty()) {
        return false;
    }

    std::stable_sort(focusables.begin(), focusables.end(), [](const Widget* a, const Widget* b) {
        return a->GetTabIndex() < b->GetTabIndex();
    });

    auto it = std::find(focusables.begin(), focusables.end(), focused_widget_);
    if (it == focusables.end()) {
        SetFocusedWidget(forward ? focusables.front() : focusables.back(), true);
        return true;
    }

    const ptrdiff_t idx = std::distance(focusables.begin(), it);
    const ptrdiff_t count = static_cast<ptrdiff_t>(focusables.size());
    const ptrdiff_t next_idx = forward ? ((idx + 1) % count) : ((idx - 1 + count) % count);
    SetFocusedWidget(focusables[static_cast<size_t>(next_idx)], true);
    return true;
}

bool WidgetHost::MoveFocusByDirection(uint32_t arrow_vk) {
    if (!root_) {
        return false;
    }
    std::vector<Widget*> focusables;
    CollectFocusableWidgets(root_.get(), focusables);
    if (focusables.empty()) {
        return false;
    }
    if (focused_widget_ == nullptr) {
        SetFocusedWidget(focusables.front(), true);
        return true;
    }

    const PointF origin = focused_widget_->GetWindowBounds().Center();
    PointF dir{0.0f, 0.0f};
    switch (arrow_vk) {
        case VK_LEFT:  dir = {-1.0f, 0.0f}; break;
        case VK_RIGHT: dir = {1.0f, 0.0f}; break;
        case VK_UP:    dir = {0.0f, -1.0f}; break;
        case VK_DOWN:  dir = {0.0f, 1.0f}; break;
        default: return false;
    }

    Widget* best_candidate = nullptr;
    float best_score = std::numeric_limits<float>::infinity();

    for (Widget* candidate : focusables) {
        if (candidate == focused_widget_) {
            continue;
        }
        const PointF target = candidate->GetWindowBounds().Center();
        const float dx = target.x - origin.x;
        const float dy = target.y - origin.y;
        const float primary_proj = dx * dir.x + dy * dir.y;
        if (primary_proj <= 1.0f) {
            continue;
        }
        const float perp_dist = std::abs(dx * dir.y - dy * dir.x);
        const float score = primary_proj + perp_dist * 2.5f;
        if (score < best_score) {
            best_score = score;
            best_candidate = candidate;
        }
    }

    if (best_candidate != nullptr) {
        SetFocusedWidget(best_candidate, true);
        return true;
    }
    return false;
}

void WidgetHost::SetCapturedWidget(Widget* widget) {
    if (captured_widget_ == widget) {
        if (hwnd_ != nullptr && widget != nullptr && active_pointer_id_ == 0 && ::GetCapture() != hwnd_) {
            ::SetCapture(hwnd_);
        }
        return;
    }
    Widget* prev_captured = captured_widget_;
    std::weak_ptr<Widget> prev_weak =
        (prev_captured != nullptr) ? prev_captured->weak_from_this() : std::weak_ptr<Widget>{};
    captured_widget_ = widget;
    if (hwnd_ != nullptr && widget != nullptr && active_pointer_id_ == 0 && ::GetCapture() != hwnd_) {
        ::SetCapture(hwnd_);
    }
    if (widget != nullptr && hovered_widget_ != nullptr && hovered_widget_ != widget) {
        MouseEvent leave_ev{};
        leave_ev.window_pos_dip = last_mouse_pos_dip_;
        leave_ev.modifiers = QueryCurrentKeyModifiers();
        UpdateHoveredWidget(nullptr, leave_ev);
    }
    if (auto prev_guard = prev_weak.lock()) {
        prev_guard->ModifyStateFlags(
            WidgetStateFlags::None,
            WidgetStateFlags::Pressed | WidgetStateFlags::Dragging);
        prev_guard->OnMouseCaptureLost();
    }
}

void WidgetHost::ReleaseCapturedWidget(Widget* widget) {
    if (widget == nullptr || captured_widget_ == widget) {
        captured_widget_ = nullptr;
        if (hwnd_ != nullptr && active_pointer_id_ == 0 && ::GetCapture() == hwnd_) {
            ::ReleaseCapture();
        }
    }
}

void WidgetHost::DismissTooltipWithInvalidate(bool clear_suppression) noexcept {
    if (!tooltip_) {
        return;
    }
    if (tooltip_->IsVisible()) {
        InvalidateRectDip(tooltip_->GetBoundsDip().Inflate(4.0f, 4.0f));
    }
    tooltip_->Dismiss();
    if (clear_suppression) {
        tooltip_->ClearSuppression();
    }
    SyncFrameTimerState();
}

void WidgetHost::SuppressTooltipWithInvalidate(Widget* target_widget, std::wstring text) noexcept {
    if (!tooltip_) {
        return;
    }
    if (tooltip_->IsVisible()) {
        InvalidateRectDip(tooltip_->GetBoundsDip().Inflate(4.0f, 4.0f));
    }
    tooltip_->SuppressTarget(target_widget, std::move(text));
    SyncFrameTimerState();
}

void WidgetHost::ResetPointerState(bool release_os_capture) noexcept {
    CancelMouseCaptureAndPress(release_os_capture);
    if (hovered_widget_ != nullptr) {
        Widget* hw = hovered_widget_;
        hovered_widget_ = nullptr;
        DismissTooltipWithInvalidate(true);
        if (!hw->weak_from_this().expired()) {
            auto guard = hw->weak_from_this().lock();
            hw->ModifyStateFlags(
                WidgetStateFlags::None,
                WidgetStateFlags::Hovered | WidgetStateFlags::Pressed);
            MouseEvent leave_ev{};
            leave_ev.window_pos_dip = PointF{-10000.0f, -10000.0f};
            leave_ev.local_pos_dip = PointF{-10000.0f, -10000.0f};
            hw->OnMouseLeave(leave_ev);
        }
    }
}

void WidgetHost::CancelMouseCaptureAndPress(bool release_os_capture) noexcept {
    active_pointer_id_ = 0;
    suppressed_mouse_up_mask_ = 0;

    Widget* lost_capture = captured_widget_;
    captured_widget_ = nullptr;

    Widget* lost_press = pressed_widget_;
    pressed_widget_ = nullptr;

    if (release_os_capture && hwnd_ != nullptr && ::GetCapture() == hwnd_) {
        ::ReleaseCapture();
    }

    if (lost_press != nullptr && !lost_press->weak_from_this().expired()) {
        auto press_guard = lost_press->weak_from_this().lock();
        lost_press->ModifyStateFlags(
            WidgetStateFlags::None,
            WidgetStateFlags::Pressed | WidgetStateFlags::Dragging);
    }

    if (lost_capture != nullptr && !lost_capture->weak_from_this().expired()) {
        auto cap_guard = lost_capture->weak_from_this().lock();
        lost_capture->ModifyStateFlags(
            WidgetStateFlags::None,
            WidgetStateFlags::Pressed | WidgetStateFlags::Dragging);
        lost_capture->OnMouseCaptureLost();
    }
}

void WidgetHost::CancelSubtreeAnimations(Widget* subtree_root) noexcept {
    if (subtree_root == nullptr) {
        return;
    }
    animations_.CancelByOwnerTag(reinterpret_cast<uint64_t>(subtree_root), false);
    for (const auto& child : subtree_root->GetChildren()) {
        if (child) {
            CancelSubtreeAnimations(child.get());
        }
    }
}

void WidgetHost::NotifyWidgetDetaching(Widget* widget) noexcept {
    if (widget == nullptr) {
        return;
    }

    CancelSubtreeAnimations(widget);

    auto is_in_subtree = [](const Widget* root, const Widget* target) noexcept -> bool {
        for (const Widget* cur = target; cur != nullptr; cur = cur->GetParent()) {
            if (cur == root) {
                return true;
            }
        }
        return false;
    };

    if (is_in_subtree(widget, pressed_widget_)) {
        Widget* pw = pressed_widget_;
        pressed_widget_ = nullptr;
        if (!pw->weak_from_this().expired()) {
            auto guard = pw->weak_from_this().lock();
            pw->ModifyStateFlags(
                WidgetStateFlags::None,
                WidgetStateFlags::Pressed | WidgetStateFlags::Dragging);
        }
    }

    if (tooltip_ &&
        (is_in_subtree(widget, tooltip_->GetTargetWidget()) ||
         is_in_subtree(widget, tooltip_->GetSuppressedWidget()))) {
        DismissTooltipWithInvalidate(true);
    }

    if (is_in_subtree(widget, hovered_widget_)) {
        Widget* hw = hovered_widget_;
        hovered_widget_ = nullptr;
        DismissTooltipWithInvalidate(true);
        if (!hw->weak_from_this().expired()) {
            auto guard = hw->weak_from_this().lock();
            hw->ModifyStateFlags(
                WidgetStateFlags::None,
                WidgetStateFlags::Hovered | WidgetStateFlags::Pressed);
            if (!widget->weak_from_this().expired()) {
                MouseEvent leave_ev{};
                leave_ev.window_pos_dip = PointF{-10000.0f, -10000.0f};
                leave_ev.local_pos_dip = PointF{-10000.0f, -10000.0f};
                hw->OnMouseLeave(leave_ev);
            }
        }
    }

    if (is_in_subtree(widget, captured_widget_)) {
        Widget* cw = captured_widget_;
        captured_widget_ = nullptr;
        active_pointer_id_ = 0;
        if (hwnd_ != nullptr && ::GetCapture() == hwnd_) {
            ::ReleaseCapture();
        }
        if (!cw->weak_from_this().expired()) {
            auto guard = cw->weak_from_this().lock();
            cw->ModifyStateFlags(
                WidgetStateFlags::None,
                WidgetStateFlags::Pressed | WidgetStateFlags::Dragging);
            cw->OnMouseCaptureLost();
        }
    }

    if (is_in_subtree(widget, focused_widget_)) {
        Widget* fw = focused_widget_;
        focused_widget_ = nullptr;
        focus_from_keyboard_ = false;
        if (!fw->weak_from_this().expired()) {
            auto guard = fw->weak_from_this().lock();
            fw->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Focused);
            fw->OnFocusLost();
        }
    }

    SyncFrameTimerState();
}

void WidgetHost::UpdateHoveredWidget(Widget* new_hovered, const MouseEvent& base_event) {
    if (hovered_widget_ == new_hovered) {
        if (hovered_widget_ != nullptr &&
            hovered_widget_->GetHost() == this &&
            hovered_widget_->IsEffectivelyEnabled() &&
            !hovered_widget_->IsHovered()) {
            hovered_widget_->ModifyStateFlags(WidgetStateFlags::Hovered, WidgetStateFlags::None);
            MouseEvent enter_ev = base_event;
            enter_ev.local_pos_dip = hovered_widget_->WindowToLocal(base_event.window_pos_dip);
            hovered_widget_->OnMouseEnter(enter_ev);
        }
        return;
    }

    Widget* old_hovered = hovered_widget_;
    auto old_guard = (old_hovered != nullptr) ? old_hovered->weak_from_this().lock() : Widget::Ptr{};
    auto new_guard = (new_hovered != nullptr) ? new_hovered->weak_from_this().lock() : Widget::Ptr{};
    hovered_widget_ = new_hovered;

    if (old_hovered != nullptr) {
        old_hovered->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Hovered);
        MouseEvent leave_ev = base_event;
        leave_ev.local_pos_dip = old_hovered->WindowToLocal(base_event.window_pos_dip);
        old_hovered->OnMouseLeave(leave_ev);
    }

    if (hovered_widget_ != nullptr &&
        hovered_widget_ == new_hovered &&
        hovered_widget_->GetHost() == this &&
        hovered_widget_->IsEffectivelyEnabled()) {
        hovered_widget_->ModifyStateFlags(WidgetStateFlags::Hovered, WidgetStateFlags::None);
        MouseEvent enter_ev = base_event;
        enter_ev.local_pos_dip = hovered_widget_->WindowToLocal(base_event.window_pos_dip);
        hovered_widget_->OnMouseEnter(enter_ev);
    }
}

void WidgetHost::ApplyWidgetCursor(Widget* target, PointF window_pos_dip) noexcept {
    CursorType desired = CursorType::Arrow;
    if (target != nullptr && target == captured_widget_) {
        if (target->IsEffectivelyEnabled()) {
            desired = target->GetCursorAt(target->WindowToLocal(window_pos_dip));
        }
    } else {
        for (Widget* cur = target; cur != nullptr; cur = cur->GetParent()) {
            if (cur->IsEffectivelyEnabled()) {
                const CursorType candidate = cur->GetCursorAt(cur->WindowToLocal(window_pos_dip));
                if (candidate != CursorType::Arrow) {
                    desired = candidate;
                    break;
                }
            }
        }
    }
    current_cursor_ = desired;

    LPCWSTR cursor_id = IDC_ARROW;
    switch (desired) {
        case CursorType::Hand:     cursor_id = IDC_ARROW; break;
        case CursorType::IBeam:    cursor_id = IDC_IBEAM; break;
        case CursorType::SizeWE:   cursor_id = IDC_SIZEWE; break;
        case CursorType::SizeNS:   cursor_id = IDC_SIZENS; break;
        case CursorType::SizeNWSE: cursor_id = IDC_SIZENWSE; break;
        case CursorType::SizeNESW: cursor_id = IDC_SIZENESW; break;
        case CursorType::SizeAll:  cursor_id = IDC_SIZEALL; break;
        case CursorType::No:       cursor_id = IDC_NO; break;
        case CursorType::Arrow:
        default:
            cursor_id = IDC_ARROW;
            break;
    }
    ::SetCursor(::LoadCursorW(nullptr, cursor_id));
}

namespace {

[[nodiscard]] constexpr uint8_t MouseButtonMaskBit(MouseButton button) noexcept {
    const uint8_t idx = static_cast<uint8_t>(button);
    return (idx >= 1u && idx <= 5u) ? static_cast<uint8_t>(1u << idx) : 0u;
}

} // namespace

int32_t WidgetHost::ResolveEffectiveClickCountOnDown(
    MouseButton button,
    WPARAM wparam,
    LPARAM lparam,
    bool is_dblclk_msg) noexcept {
    using Stage = PhantomDblClkGuard::Stage;
    const LONG msg_time = ::GetMessageTime();

    if (is_dblclk_msg) {
        // On Windows 11 26H2, the first click-activation of an IME-enabled window in a
        // fresh process causes win32k/IMM32 to deliver a single hardware press twice with
        // identical GetMessageTime() and lParam and no intervening WM_*BUTTONUP:
        //   1) WM_*BUTTONDOWN  with (wparam & MK_*BUTTON) == 0
        //   2) WM_*BUTTONDBLCLK with (wparam & MK_*BUTTON) != 0
        // Suppress the phantom duplicate DBLCLK and keep the guard armed so a genuine
        // follow-up click (whose OS double-click state was reset) is promoted back to 2.
        const bool awaiting_phantom =
            (phantom_dblclk_guard_.stage == Stage::AwaitPhantomDblClk) ||
            (phantom_dblclk_guard_.stage == Stage::AwaitPhantomDblClkNoPromote);
        if (awaiting_phantom &&
            phantom_dblclk_guard_.button == button &&
            phantom_dblclk_guard_.down_msg_time == msg_time &&
            phantom_dblclk_guard_.down_lparam == lparam) {
            if (phantom_dblclk_guard_.stage == Stage::AwaitPhantomDblClk) {
                phantom_dblclk_guard_.stage = Stage::AwaitButtonUp;
            } else {
                phantom_dblclk_guard_.Reset();
            }
            return 0;
        }
        phantom_dblclk_guard_.Reset();
        return 2;
    }

    if (phantom_dblclk_guard_.stage == Stage::AwaitSecondDown &&
        phantom_dblclk_guard_.button == button) {
        const uint32_t elapsed_ms =
            static_cast<uint32_t>(msg_time) - static_cast<uint32_t>(phantom_dblclk_guard_.down_msg_time);
        const uint32_t dbl_time_ms = ::GetDoubleClickTime();
        const UINT effective_dpi = (dpi_ > 0) ? dpi_ : kDefaultSystemDpi;
        const int32_t cx_dbl = (std::max)(1, ::GetSystemMetricsForDpi(SM_CXDOUBLECLK, effective_dpi));
        const int32_t cy_dbl = (std::max)(1, ::GetSystemMetricsForDpi(SM_CYDOUBLECLK, effective_dpi));
        const int32_t dx = std::abs(GET_X_LPARAM(lparam) - GET_X_LPARAM(phantom_dblclk_guard_.down_lparam));
        const int32_t dy = std::abs(GET_Y_LPARAM(lparam) - GET_Y_LPARAM(phantom_dblclk_guard_.down_lparam));
        phantom_dblclk_guard_.Reset();
        if (elapsed_ms <= dbl_time_ms && (dx * 2) <= cx_dbl && (dy * 2) <= cy_dbl) {
            return 2;
        }
    } else {
        phantom_dblclk_guard_.Reset();
    }

    WORD expected_mk = 0;
    switch (button) {
        case MouseButton::Left:     expected_mk = MK_LBUTTON; break;
        case MouseButton::Right:    expected_mk = MK_RBUTTON; break;
        case MouseButton::XButton1: expected_mk = MK_XBUTTON1; break;
        case MouseButton::XButton2: expected_mk = MK_XBUTTON2; break;
        default: break;
    }
    if (expected_mk != 0 && (GET_KEYSTATE_WPARAM(wparam) & expected_mk) == 0) {
        phantom_dblclk_guard_.stage = Stage::AwaitPhantomDblClk;
        phantom_dblclk_guard_.button = button;
        phantom_dblclk_guard_.down_msg_time = msg_time;
        phantom_dblclk_guard_.down_lparam = lparam;
    }
    return 1;
}

void WidgetHost::NotifyMouseButtonUpForPhantomGuard(MouseButton button) noexcept {
    using Stage = PhantomDblClkGuard::Stage;
    if (phantom_dblclk_guard_.stage == Stage::Idle ||
        phantom_dblclk_guard_.button != button) {
        return;
    }
    if (phantom_dblclk_guard_.stage == Stage::AwaitButtonUp) {
        phantom_dblclk_guard_.stage = Stage::AwaitSecondDown;
    } else {
        phantom_dblclk_guard_.Reset();
    }
}

bool WidgetHost::DispatchMouseButtonDown(
    MouseButton button,
    PointF window_pos_dip,
    int32_t click_count) {
    const uint8_t btn_bit = MouseButtonMaskBit(button);
    suppressed_mouse_up_mask_ &= static_cast<uint8_t>(~btn_bit);

    Widget* target = captured_widget_;
    if (target == nullptr && root_) {
        target = root_->HitTest(window_pos_dip);
    }

    if (target != nullptr && target->GetHost() == this && target->IsEffectivelyEnabled()) {
        SuppressTooltipWithInvalidate(
            target,
            target->GetTooltipTextAt(target->WindowToLocal(window_pos_dip)));
    } else {
        DismissTooltipWithInvalidate(true);
    }

    if (target == nullptr || !target->IsEffectivelyEnabled()) {
        Widget* disabled_preserve_owner = nullptr;
        for (Widget* cur = target; cur != nullptr; cur = cur->GetParent()) {
            if (cur->PreservesFocusOnMouseDown()) {
                disabled_preserve_owner = cur;
                break;
            }
        }
        if (disabled_preserve_owner != nullptr) {
            if (focus_from_keyboard_) {
                SetFocusFromKeyboard(false);
            }
            if (focused_widget_ != nullptr &&
                (focused_widget_ == disabled_preserve_owner ||
                 focused_widget_->GetImeCaretRectDip().has_value())) {
                SetFocusedWidget(nullptr, false);
            }
        } else if (focused_widget_ != nullptr) {
            SetFocusedWidget(nullptr, false);
        }
        return false;
    }

    auto target_guard = target->weak_from_this().lock();

    Widget* focus_target = nullptr;
    Widget* preserve_owner = nullptr;
    for (Widget* cur = target; cur != nullptr; cur = cur->GetParent()) {
        if (cur->PreservesFocusOnMouseDown()) {
            preserve_owner = cur;
            break;
        }
        if (cur->IsFocusable()) {
            focus_target = cur;
            break;
        }
    }

    if (focus_from_keyboard_) {
        SetFocusFromKeyboard(false);
    }

    if (button == MouseButton::Left) {
        if (pressed_widget_ != nullptr && pressed_widget_ != target) {
            auto prev_press_guard = pressed_widget_->weak_from_this().lock();
            pressed_widget_->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Pressed);
        }
        pressed_widget_ = target;
        target->ModifyStateFlags(WidgetStateFlags::Pressed, WidgetStateFlags::None);
        // Walk up to find closest focusable ancestor or self.
        // Passive command toolbars preserve current non-text focus so clicking Copy/View/Sort
        // keeps the main file list actively focused; if the toolbar itself had keyboard focus,
        // blur it so Enter/Space cannot later trigger a stale toolbar button invisibly.
        if (preserve_owner != nullptr) {
            if (focused_widget_ != nullptr &&
                (focused_widget_ == preserve_owner ||
                 focused_widget_->GetImeCaretRectDip().has_value())) {
                SetFocusedWidget(nullptr, false);
            }
        } else if (focus_target != nullptr) {
            SetFocusedWidget(focus_target, false);
        } else if (focused_widget_ != nullptr) {
            SetFocusedWidget(nullptr, false);
        }
        if (target->GetHost() != this || !target->IsEffectivelyEnabled()) {
            return true;
        }
    } else if (focused_widget_ != nullptr &&
               (focused_widget_->PreservesFocusOnMouseDown() ||
                (focused_widget_->GetImeCaretRectDip().has_value() &&
                 focus_target != focused_widget_))) {
        SetFocusedWidget(
            focused_widget_->GetImeCaretRectDip().has_value() ? focus_target : nullptr,
            false);
        if (target->GetHost() != this || !target->IsEffectivelyEnabled()) {
            return true;
        }
    }

    MouseEvent ev{};
    ev.window_pos_dip = window_pos_dip;
    ev.local_pos_dip = target->WindowToLocal(window_pos_dip);
    ev.button = button;
    ev.modifiers = QueryCurrentKeyModifiers();
    ev.click_count = click_count;

    const auto chain = BuildBubbleChain(target);
    if (click_count == 2) {
        target->OnMouseDoubleClick(ev);
    }
    if (!ev.handled) {
        for (const auto& node : chain) {
            if (ev.handled) {
                break;
            }
            if (node->GetHost() != this || !node->IsEffectivelyEnabled()) {
                continue;
            }
            ev.local_pos_dip = node->WindowToLocal(window_pos_dip);
            node->OnMouseDown(ev);
        }
    }
    if (ev.handled && captured_widget_ == nullptr && target_guard &&
        (!target_guard->IsEffectivelyVisible() || target_guard->GetHost() != this)) {
        suppressed_mouse_up_mask_ |= btn_bit;
    }
    return ev.handled;
}

bool WidgetHost::DispatchMouseButtonUp(
    MouseButton button,
    PointF window_pos_dip,
    bool allow_hover_sync) {
    const bool had_capture = (captured_widget_ != nullptr);
    const uint8_t btn_bit = MouseButtonMaskBit(button);
    if ((suppressed_mouse_up_mask_ & btn_bit) != 0) {
        suppressed_mouse_up_mask_ &= static_cast<uint8_t>(~btn_bit);
        if (captured_widget_ == nullptr) {
            if (button == MouseButton::Left && pressed_widget_ != nullptr) {
                auto press_guard = pressed_widget_->weak_from_this().lock();
                Widget* pw = pressed_widget_;
                pressed_widget_ = nullptr;
                pw->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Pressed);
            }
            return true;
        }
    }

    Widget* target = captured_widget_;
    if (target == nullptr && root_) {
        target = root_->HitTest(window_pos_dip);
    }

    if (focus_from_keyboard_) {
        SetFocusFromKeyboard(false);
    }

    if (button == MouseButton::Left) {
        if (pressed_widget_ != nullptr) {
            auto press_guard = pressed_widget_->weak_from_this().lock();
            Widget* pw = pressed_widget_;
            pressed_widget_ = nullptr;
            pw->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Pressed);
        }
        if (hovered_widget_ != nullptr) {
            auto hov_guard = hovered_widget_->weak_from_this().lock();
            hovered_widget_->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Pressed);
        }
        if (target != nullptr) {
            auto tgt_guard = target->weak_from_this().lock();
            target->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Pressed);
        }
    }

    if (target == nullptr || target->GetHost() != this || !target->IsEffectivelyEnabled()) {
        return false;
    }

    MouseEvent ev{};
    ev.window_pos_dip = window_pos_dip;
    ev.local_pos_dip = target->WindowToLocal(window_pos_dip);
    ev.button = button;
    ev.modifiers = QueryCurrentKeyModifiers();

    const auto chain = BuildBubbleChain(target);
    for (const auto& node : chain) {
        if (ev.handled) {
            break;
        }
        if (node->GetHost() != this || !node->IsEffectivelyEnabled()) {
            continue;
        }
        ev.local_pos_dip = node->WindowToLocal(window_pos_dip);
        node->OnMouseUp(ev);
    }

    if (allow_hover_sync && had_capture && captured_widget_ == nullptr) {
        Widget* hover_hit = (root_ != nullptr) ? root_->HitTest(window_pos_dip) : nullptr;
        MouseEvent hover_ev{};
        hover_ev.window_pos_dip = window_pos_dip;
        hover_ev.modifiers = ev.modifiers;
        UpdateHoveredWidget(hover_hit, hover_ev);
    }

    // Refresh post-click tooltip suppression in case the click toggled the button's tooltip label
    // (e.g., Mute -> Unmute, Collapse -> Expand) so it does not re-pop while the cursor stays put.
    if (tooltip_ && root_ != nullptr) {
        Widget* up_hit = root_->HitTest(window_pos_dip);
        if (up_hit != nullptr && up_hit->GetHost() == this && up_hit->IsEffectivelyEnabled()) {
            std::wstring updated_tip = up_hit->GetTooltipTextAt(up_hit->WindowToLocal(window_pos_dip));
            if (!updated_tip.empty()) {
                SuppressTooltipWithInvalidate(up_hit, std::move(updated_tip));
            }
        }
    }
    return ev.handled;
}

void WidgetHost::UpdateImeCandidateWindowPosition() noexcept {
    if (hwnd_ == nullptr || focused_widget_ == nullptr) {
        return;
    }
    const auto caret_opt = focused_widget_->GetImeCaretRectDip();
    if (!caret_opt.has_value()) {
        return;
    }

    const PointF win_caret_tl = focused_widget_->LocalToWindow(caret_opt->TopLeft());
    const int32_t px_x = DipToPhysical(win_caret_tl.x, dpi_);
    const int32_t top_px_y = DipToPhysical(win_caret_tl.y, dpi_);
    const int32_t bottom_px_y = DipToPhysical(win_caret_tl.y + caret_opt->Height(), dpi_);
    const int32_t right_px_x = (std::max)(px_x + 2, DipToPhysical(win_caret_tl.x + caret_opt->Width(), dpi_));

    HIMC himc = ::ImmGetContext(hwnd_);
    if (himc != nullptr) {
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_FORCE_POSITION;
        cf.ptCurrentPos.x = px_x;
        cf.ptCurrentPos.y = top_px_y;
        ::ImmSetCompositionWindow(himc, &cf);

        CANDIDATEFORM cand{};
        cand.dwIndex = 0;
        cand.dwStyle = CFS_EXCLUDE;
        cand.ptCurrentPos.x = px_x;
        cand.ptCurrentPos.y = bottom_px_y;
        cand.rcArea = RECT{px_x, top_px_y, right_px_x, (std::max)(top_px_y + 2, bottom_px_y)};
        ::ImmSetCandidateWindow(himc, &cand);

        ::ImmReleaseContext(hwnd_, himc);
    }
}

std::optional<LRESULT> WidgetHost::HandleWin32Message(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (msg == WM_TIMER) {
        if (wparam == kInternalFrameTimerId) {
            if (!internal_timer_running_) {
                if (vsync_tick_pending_) {
                    vsync_tick_pending_->store(false, std::memory_order_release);
                }
                return 0;
            }
            const bool updated = TickVSyncFrame();
            if (updated && !frame_dirty_rect_recorded_ &&
                (surface_ == nullptr || !surface_->HasDirtyRegion())) {
                InvalidateAll();
            }
            // If nothing marked the surface dirty (so no RenderToSurface will follow),
            // or if this host has no bound surface, release the VSync gate immediately.
            // Otherwise RenderToSurface() releases it right after Present() completes so
            // posted VSync ticks can never outpace rendering or starve Win32 input messages.
            if (vsync_tick_pending_ &&
                (!updated || surface_ == nullptr || !surface_->HasDirtyRegion())) {
                vsync_tick_pending_->store(false, std::memory_order_release);
            }
            return 0;
        }
        if (wparam == kInternalTooltipTimerId) {
            if (!tooltip_delay_timer_running_ ||
                (!tooltip_ && !animations_.HasActiveAnimations())) {
                StopTooltipDelayTimer(hwnd);
                return 0;
            }
            const auto now = std::chrono::steady_clock::now();
            float delta_ms = 60.0f;
            if (has_last_tooltip_timer_time_) {
                const std::chrono::duration<float, std::milli> elapsed = now - last_tooltip_timer_time_;
                delta_ms = std::clamp(elapsed.count(), 1.0f, 500.0f);
            }
            last_tooltip_timer_time_ = now;
            has_last_tooltip_timer_time_ = true;

            (void)TickFrame(delta_ms);
            return 0;
        }
        if (wparam == kInternalCaretTimerId) {
            if (focused_widget_ != nullptr &&
                focused_widget_->IsEffectivelyVisible() &&
                focused_widget_->IsEffectivelyEnabled() &&
                focused_widget_->WantsCaretBlinkTimer()) {
                auto focus_guard = focused_widget_->weak_from_this().lock();
                focused_widget_->OnCaretBlinkTimer();
            } else {
                StopCaretBlinkTimer();
            }
            return 0;
        }
        return std::nullopt;
    }

    if (!root_) {
        return std::nullopt;
    }

    auto lparam_to_dip = [&](LPARAM lp) noexcept -> PointF {
        const int32_t px_x = GET_X_LPARAM(lp);
        const int32_t px_y = GET_Y_LPARAM(lp);
        return PointF{PhysicalToDip(px_x, dpi_), PhysicalToDip(px_y, dpi_)};
    };

    auto screen_lparam_to_dip = [&](LPARAM lp) noexcept -> PointF {
        POINT pt_screen{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (hwnd != nullptr) {
            ::ScreenToClient(hwnd, &pt_screen);
        }
        return PointF{PhysicalToDip(pt_screen.x, dpi_), PhysicalToDip(pt_screen.y, dpi_)};
    };

    switch (msg) {
        case WM_POINTERDOWN: {
            const uint32_t pointer_id = GET_POINTERID_WPARAM(wparam);
            POINTER_INPUT_TYPE ptr_type = PT_POINTER;
            if (IS_POINTER_PRIMARY_WPARAM(wparam) &&
                ::GetPointerType(pointer_id, &ptr_type) != FALSE &&
                (ptr_type == PT_TOUCH || ptr_type == PT_PEN)) {
                const PointF pos_dip = screen_lparam_to_dip(lparam);
                Widget* hit = (captured_widget_ != nullptr) ? captured_widget_ : root_->HitTest(pos_dip);
                if (hit != nullptr &&
                    hit->IsEffectivelyEnabled() &&
                    hit->WantsDirectTouchPointer(hit->WindowToLocal(pos_dip))) {
                    active_pointer_id_ = pointer_id;
                    last_mouse_pos_dip_ = pos_dip;
                    DispatchMouseButtonDown(MouseButton::Left, pos_dip, 1);
                    return 0;
                }
            }
            break;
        }

        case WM_POINTERUPDATE: {
            const uint32_t pointer_id = GET_POINTERID_WPARAM(wparam);
            if (active_pointer_id_ != 0 && pointer_id == active_pointer_id_) {
                const PointF pos_dip = screen_lparam_to_dip(lparam);
                last_mouse_pos_dip_ = pos_dip;
                Widget* active_target = (captured_widget_ != nullptr) ? captured_widget_ : root_->HitTest(pos_dip);
                if (active_target != nullptr && active_target->IsEffectivelyEnabled()) {
                    MouseEvent ev{};
                    ev.window_pos_dip = pos_dip;
                    ev.modifiers = QueryCurrentKeyModifiers() | KeyModifiers::LeftButton;
                    const auto chain = BuildBubbleChain(active_target);
                    for (const auto& node : chain) {
                        if (ev.handled) {
                            break;
                        }
                        if (node->GetHost() != this || !node->IsEffectivelyEnabled()) {
                            continue;
                        }
                        ev.local_pos_dip = node->WindowToLocal(pos_dip);
                        node->OnMouseMove(ev);
                    }
                }
                return 0;
            }
            break;
        }

        case WM_POINTERUP: {
            const uint32_t pointer_id = GET_POINTERID_WPARAM(wparam);
            if (active_pointer_id_ != 0 && pointer_id == active_pointer_id_) {
                active_pointer_id_ = 0;
                const PointF pos_dip = screen_lparam_to_dip(lparam);
                last_mouse_pos_dip_ = pos_dip;
                DispatchMouseButtonUp(MouseButton::Left, pos_dip, false);
                return 0;
            }
            break;
        }

        case WM_POINTERCAPTURECHANGED: {
            const uint32_t pointer_id = GET_POINTERID_WPARAM(wparam);
            if (active_pointer_id_ != 0 && pointer_id == active_pointer_id_) {
                CancelMouseCaptureAndPress(false);
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (hwnd != nullptr && !tracking_mouse_leave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (::TrackMouseEvent(&tme) != FALSE) {
                    tracking_mouse_leave_ = true;
                }
            }

            const PointF pos_dip = lparam_to_dip(lparam);
            if (focus_from_keyboard_ && last_mouse_pos_dip_.x > -9000.0f) {
                const float dx = pos_dip.x - last_mouse_pos_dip_.x;
                const float dy = pos_dip.y - last_mouse_pos_dip_.y;
                if ((dx * dx + dy * dy) >= 4.0f) {
                    SetFocusFromKeyboard(false);
                }
            }
            last_mouse_pos_dip_ = pos_dip;

            Widget* hit = root_->HitTest(pos_dip);
            Widget* active_target = (captured_widget_ != nullptr) ? captured_widget_ : hit;
            Widget* hover_target = (captured_widget_ != nullptr)
                ? ((hit == captured_widget_) ? captured_widget_ : nullptr)
                : hit;

            MouseEvent ev{};
            ev.window_pos_dip = pos_dip;
            ev.modifiers = QueryMouseMessageKeyModifiers(wparam);

            UpdateHoveredWidget(hover_target, ev);

            // Re-resolve active_target in case OnMouseLeave/OnMouseEnter mutated the tree
            if (active_target != nullptr && active_target->GetHost() != this) {
                active_target = (captured_widget_ != nullptr) ? captured_widget_ : (root_ ? root_->HitTest(pos_dip) : nullptr);
            }
            ApplyWidgetCursor(active_target, pos_dip);

            if (tooltip_) {
                const bool popup_open = PopupMenuWindow::IsSharedMenuOpenForOwner(hwnd_);
                if (captured_widget_ == nullptr &&
                    !popup_open &&
                    hit != nullptr &&
                    hit->GetHost() == this &&
                    hit->IsEffectivelyEnabled()) {
                    const std::wstring tip = hit->GetTooltipTextAt(hit->WindowToLocal(pos_dip));

                    bool suppressed_by_recent_popup_dismiss = false;
                    PointI dismiss_screen_pt{};
                    const uint64_t dismiss_seq =
                        PopupMenuWindow::GetSharedDismissInfoForOwner(hwnd_, dismiss_screen_pt);
                    if (dismiss_seq != 0 && dismiss_seq != last_seen_popup_dismiss_seq_) {
                        last_seen_popup_dismiss_seq_ = dismiss_seq;
                        if (!tip.empty() && hwnd != nullptr && root_ != nullptr) {
                            POINT pt_client{dismiss_screen_pt.x, dismiss_screen_pt.y};
                            if (::ScreenToClient(hwnd, &pt_client) != FALSE) {
                                const PointF dismiss_dip{
                                    PhysicalToDip(pt_client.x, dpi_),
                                    PhysicalToDip(pt_client.y, dpi_),
                                };
                                Widget* dismiss_hit = root_->HitTest(dismiss_dip);
                                if (dismiss_hit == hit &&
                                    hit->GetTooltipTextAt(hit->WindowToLocal(dismiss_dip)) == tip) {
                                    SuppressTooltipWithInvalidate(hit, tip);
                                    suppressed_by_recent_popup_dismiss = true;
                                }
                            }
                        }
                    }

                    if (!suppressed_by_recent_popup_dismiss) {
                        const bool was_visible = tooltip_->IsVisible();
                        const RectF old_tip_bounds = tooltip_->GetBoundsDip();
                        tooltip_->UpdateHoverTarget(hit, tip, pos_dip);
                        if (was_visible &&
                            (!tooltip_->IsVisible() || old_tip_bounds != tooltip_->GetBoundsDip()) &&
                            !old_tip_bounds.IsEmpty()) {
                            InvalidateRectDip(old_tip_bounds.Inflate(4.0f, 4.0f));
                        }
                        SyncFrameTimerState();
                    }
                } else {
                    const bool clear_suppression = (captured_widget_ == nullptr && !popup_open);
                    DismissTooltipWithInvalidate(clear_suppression);
                }
            }

            if (active_target != nullptr &&
                active_target->GetHost() == this &&
                active_target->IsEffectivelyEnabled()) {
                const auto chain = BuildBubbleChain(active_target);
                for (const auto& node : chain) {
                    if (ev.handled) {
                        break;
                    }
                    if (node->GetHost() != this || !node->IsEffectivelyEnabled()) {
                        continue;
                    }
                    ev.local_pos_dip = node->WindowToLocal(pos_dip);
                    node->OnMouseMove(ev);
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            tracking_mouse_leave_ = false;
            last_mouse_pos_dip_ = PointF{-10000.0f, -10000.0f};
            if (captured_widget_ == nullptr && pressed_widget_ != nullptr) {
                auto press_guard = pressed_widget_->weak_from_this().lock();
                Widget* pw = pressed_widget_;
                pressed_widget_ = nullptr;
                pw->ModifyStateFlags(WidgetStateFlags::None, WidgetStateFlags::Pressed);
            }
            MouseEvent ev{};
            ev.window_pos_dip = last_mouse_pos_dip_;
            ev.modifiers = QueryCurrentKeyModifiers();
            UpdateHoveredWidget(nullptr, ev);
            DismissTooltipWithInvalidate(true);
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            const int32_t clicks = ResolveEffectiveClickCountOnDown(
                MouseButton::Left, wparam, lparam, msg == WM_LBUTTONDBLCLK);
            if (clicks > 0) {
                DispatchMouseButtonDown(MouseButton::Left, lparam_to_dip(lparam), clicks);
            }
            return 0;
        }

        case WM_LBUTTONUP:
            NotifyMouseButtonUpForPhantomGuard(MouseButton::Left);
            DispatchMouseButtonUp(MouseButton::Left, lparam_to_dip(lparam));
            return 0;

        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK: {
            const int32_t clicks = ResolveEffectiveClickCountOnDown(
                MouseButton::Right, wparam, lparam, msg == WM_RBUTTONDBLCLK);
            if (clicks > 0) {
                DispatchMouseButtonDown(MouseButton::Right, lparam_to_dip(lparam), clicks);
            }
            return 0;
        }

        case WM_RBUTTONUP:
            NotifyMouseButtonUpForPhantomGuard(MouseButton::Right);
            DispatchMouseButtonUp(MouseButton::Right, lparam_to_dip(lparam));
            return 0;

        case WM_MBUTTONDOWN:
            phantom_dblclk_guard_.Reset();
            DispatchMouseButtonDown(MouseButton::Middle, lparam_to_dip(lparam), 1);
            return 0;

        case WM_MBUTTONUP:
            DispatchMouseButtonUp(MouseButton::Middle, lparam_to_dip(lparam));
            return 0;

        case WM_XBUTTONDOWN:
        case WM_XBUTTONDBLCLK: {
            const MouseButton xbtn = (GET_XBUTTON_WPARAM(wparam) == XBUTTON1)
                                         ? MouseButton::XButton1
                                         : MouseButton::XButton2;
            const int32_t clicks = ResolveEffectiveClickCountOnDown(
                xbtn, wparam, lparam, msg == WM_XBUTTONDBLCLK);
            if (clicks == 0) {
                return TRUE;
            }
            if (DispatchMouseButtonDown(xbtn, lparam_to_dip(lparam), clicks)) {
                return TRUE;
            }
            break;
        }

        case WM_XBUTTONUP: {
            const MouseButton xbtn = (GET_XBUTTON_WPARAM(wparam) == XBUTTON1)
                                         ? MouseButton::XButton1
                                         : MouseButton::XButton2;
            NotifyMouseButtonUpForPhantomGuard(xbtn);
            if (DispatchMouseButtonUp(xbtn, lparam_to_dip(lparam))) {
                return TRUE;
            }
            break;
        }

        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            DismissTooltipWithInvalidate(true);

            const PointF pos_dip = screen_lparam_to_dip(lparam);
            Widget* target = (captured_widget_ != nullptr) ? captured_widget_ : root_->HitTest(pos_dip);

            if (target != nullptr && target->IsEffectivelyEnabled()) {
                MouseEvent ev{};
                ev.window_pos_dip = pos_dip;
                ev.modifiers = QueryMouseMessageKeyModifiers(wparam);
                const short raw_delta = GET_WHEEL_DELTA_WPARAM(wparam);
                ev.raw_wheel_delta = static_cast<int16_t>(raw_delta);
                ev.wheel_delta = static_cast<float>(raw_delta) /
                                 static_cast<float>(WHEEL_DELTA);
                ev.is_horizontal_wheel = (msg == WM_MOUSEHWHEEL);

                const auto chain = BuildBubbleChain(target);
                for (const auto& node : chain) {
                    if (ev.handled) {
                        break;
                    }
                    if (node->GetHost() != this || !node->IsEffectivelyEnabled()) {
                        continue;
                    }
                    ev.local_pos_dip = node->WindowToLocal(pos_dip);
                    node->OnMouseWheel(ev);
                }
                if (ev.handled) {
                    return 0;
                }
            }
            break;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lparam) == HTCLIENT) {
                Widget* target = (captured_widget_ != nullptr) ? captured_widget_ : hovered_widget_;
                ApplyWidgetCursor(target, last_mouse_pos_dip_);
                return TRUE;
            }
            break;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            KeyEvent ev{};
            ev.virtual_key = static_cast<uint32_t>(wparam);
            ev.scan_code = static_cast<uint32_t>((lparam >> 16) & 0xFFu);
            ev.is_repeat = ((lparam & (1LL << 30)) != 0);
            ev.modifiers = QueryCurrentKeyModifiers();

            Widget* start_node = (focused_widget_ != nullptr) ? focused_widget_ : root_.get();
            const auto chain = BuildBubbleChain(start_node);
            for (const auto& node : chain) {
                if (ev.handled) {
                    break;
                }
                if (node->GetHost() == this && node->IsEffectivelyEnabled()) {
                    node->OnKeyDown(ev);
                }
            }

            if (!ev.handled && ev.virtual_key == VK_TAB) {
                const bool forward = !HasKeyModifier(ev.modifiers, KeyModifiers::Shift);
                if (MoveFocusByTab(forward)) {
                    return 0;
                }
            }
            if (ev.handled) {
                UpdateImeCandidateWindowPosition();
                return 0;
            }
            break;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP: {
            KeyEvent ev{};
            ev.virtual_key = static_cast<uint32_t>(wparam);
            ev.scan_code = static_cast<uint32_t>((lparam >> 16) & 0xFFu);
            ev.modifiers = QueryCurrentKeyModifiers();

            Widget* start_node = (focused_widget_ != nullptr) ? focused_widget_ : root_.get();
            const auto chain = BuildBubbleChain(start_node);
            for (const auto& node : chain) {
                if (ev.handled) {
                    break;
                }
                if (node->GetHost() == this && node->IsEffectivelyEnabled()) {
                    node->OnKeyUp(ev);
                }
            }
            if (ev.handled) {
                return 0;
            }
            break;
        }

        case WM_CHAR: {
            if (focused_widget_ != nullptr && focused_widget_->IsEffectivelyEnabled()) {
                auto focus_guard = focused_widget_->weak_from_this().lock();
                Widget* target = focused_widget_;
                CharEvent ev{};
                ev.ch = static_cast<wchar_t>(wparam);
                ev.modifiers = QueryCurrentKeyModifiers();
                target->OnChar(ev);
                if (ev.handled) {
                    UpdateImeCandidateWindowPosition();
                    return 0;
                }
            }
            break;
        }

        case WM_IME_STARTCOMPOSITION: {
            if (focused_widget_ != nullptr &&
                focused_widget_->IsEffectivelyEnabled() &&
                focused_widget_->GetImeCaretRectDip().has_value()) {
                UpdateImeCandidateWindowPosition();
                return 0;
            }
            break;
        }

        case WM_IME_COMPOSITION: {
            if (focused_widget_ != nullptr && focused_widget_->IsEffectivelyEnabled() && hwnd != nullptr) {
                auto focus_guard = focused_widget_->weak_from_this().lock();
                Widget* target = focused_widget_;
                HIMC himc = ::ImmGetContext(hwnd);
                if (himc != nullptr) {
                    ImeCompositionEvent ev{};

                    if ((lparam & GCS_RESULTSTR) != 0) {
                        const LONG bytes = ::ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
                        if (bytes > 0) {
                            ev.result_text.resize(static_cast<size_t>(bytes) / sizeof(wchar_t));
                            ::ImmGetCompositionStringW(
                                himc,
                                GCS_RESULTSTR,
                                ev.result_text.data(),
                                static_cast<DWORD>(bytes));
                        }
                        ev.is_committed = true;
                    }

                    if (lparam == 0 || (lparam & (GCS_COMPSTR | GCS_CURSORPOS)) != 0) {
                        ev.has_composition_update = true;
                        if (lparam != 0) {
                            const LONG bytes = ::ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                            if (bytes > 0) {
                                ev.composition_text.resize(static_cast<size_t>(bytes) / sizeof(wchar_t));
                                ::ImmGetCompositionStringW(
                                    himc,
                                    GCS_COMPSTR,
                                    ev.composition_text.data(),
                                    static_cast<DWORD>(bytes));
                            }
                            const LONG cursor = ::ImmGetCompositionStringW(himc, GCS_CURSORPOS, nullptr, 0);
                            if (cursor >= 0) {
                                ev.cursor_pos = static_cast<size_t>(cursor);
                            } else {
                                ev.cursor_pos = ev.composition_text.size();
                            }
                        }
                    }

                    ::ImmReleaseContext(hwnd, himc);

                    target->OnImeComposition(ev);
                    UpdateImeCandidateWindowPosition();
                    if (ev.handled) {
                        return 0;
                    }
                }
            }
            break;
        }

        case WM_IME_ENDCOMPOSITION: {
            if (focused_widget_ != nullptr && focused_widget_->IsEffectivelyEnabled()) {
                auto focus_guard = focused_widget_->weak_from_this().lock();
                Widget* target = focused_widget_;
                ImeCompositionEvent ev{};
                ev.is_cancelled = true;
                target->OnImeComposition(ev);
                if (ev.handled) {
                    return 0;
                }
            }
            break;
        }

        case WM_CAPTURECHANGED: {
            CancelMouseCaptureAndPress(false);
            break;
        }

        case WM_CANCELMODE: {
            phantom_dblclk_guard_.CancelPromotion();
            CancelMouseCaptureAndPress(true);
            DismissTooltipWithInvalidate(true);
            break;
        }

        case WM_KILLFOCUS: {
            phantom_dblclk_guard_.CancelPromotion();
            const bool is_no_activate =
                (hwnd != nullptr) &&
                ((::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0);
            const bool any_mouse_down =
                (os::uiaccess::QueryAsyncInputMaskWithFallback() &
                 (liteshell::uiaccess::AsyncInputBit::kLButton |
                  liteshell::uiaccess::AsyncInputBit::kRButton)) != 0;
            if (!is_no_activate || !any_mouse_down) {
                CancelMouseCaptureAndPress(true);
            }
            DismissTooltipWithInvalidate();
            if (!is_no_activate ||
                (focused_widget_ != nullptr && focused_widget_->GetImeCaretRectDip().has_value())) {
                SetFocusedWidget(nullptr);
            }
            break;
        }

        case WM_SHOWWINDOW: {
            if (wparam == FALSE) {
                phantom_dblclk_guard_.CancelPromotion();
                tracking_mouse_leave_ = false;
                last_mouse_pos_dip_ = PointF{-10000.0f, -10000.0f};
                CancelMouseCaptureAndPress(true);
                MouseEvent leave_ev{};
                leave_ev.window_pos_dip = last_mouse_pos_dip_;
                UpdateHoveredWidget(nullptr, leave_ev);
                DismissTooltipWithInvalidate(true);
            }
            SyncFrameTimerState(wparam != FALSE);
            break;
        }

        case WM_SIZE: {
            if (wparam == SIZE_MINIMIZED) {
                SyncFrameTimerState(false);
            } else {
                SyncFrameTimerState();
            }
            break;
        }

        case WM_WINDOWPOSCHANGED: {
            if (lparam != 0) {
                const auto* wp = reinterpret_cast<const WINDOWPOS*>(lparam);
                if ((wp->flags & SWP_HIDEWINDOW) != 0) {
                    phantom_dblclk_guard_.CancelPromotion();
                    tracking_mouse_leave_ = false;
                    last_mouse_pos_dip_ = PointF{-10000.0f, -10000.0f};
                    CancelMouseCaptureAndPress(true);
                    MouseEvent leave_ev{};
                    leave_ev.window_pos_dip = last_mouse_pos_dip_;
                    UpdateHoveredWidget(nullptr, leave_ev);
                    DismissTooltipWithInvalidate(true);
                    SyncFrameTimerState(false);
                } else if ((wp->flags & SWP_SHOWWINDOW) != 0) {
                    SyncFrameTimerState(true);
                }
            }
            break;
        }

        case WM_DESTROY: {
            phantom_dblclk_guard_.Reset();
            CancelMouseCaptureAndPress(false);
            StopFramePacing(hwnd);
            StopTooltipDelayTimer(hwnd);
            if (caret_timer_running_ && hwnd != nullptr) {
                ::KillTimer(hwnd, kInternalCaretTimerId);
                caret_timer_running_ = false;
            }
            break;
        }

        default:
            break;
    }

    return std::nullopt;
}

} // namespace liteshell::ui
