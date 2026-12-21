#include "os/pch.h"
#include "ProjectionSubView.h"
#include "QuickSettingsStyle.h"
#include "os/services/SystemSettingsService.h"

namespace liteshell::modules {

namespace {

struct ProjectionOptionSpec {
    ProjectionTopologyMode mode;
    FluentIconGlyph glyph;
    const wchar_t* title_zh;
    const wchar_t* desc_zh;
    const wchar_t* title_en;
    const wchar_t* desc_en;
};

constexpr std::array<ProjectionOptionSpec, 4> kProjectionOptions = {{
    {
        ProjectionTopologyMode::Internal,
        FluentIconGlyph::ThisPC,
        L"仅电脑屏幕",
        L"仅在主显示器上显示画面",
        L"PC screen only",
        L"Show only on primary display",
    },
    {
        ProjectionTopologyMode::Clone,
        FluentIconGlyph::DuplicateScreen,
        L"复制",
        L"在所有显示器上显示相同画面",
        L"Duplicate",
        L"Show the same desktop on all displays",
    },
    {
        ProjectionTopologyMode::Extend,
        FluentIconGlyph::ProjectScreen,
        L"扩展",
        L"将桌面扩展跨越到所有显示器",
        L"Extend",
        L"Extend desktop across all displays",
    },
    {
        ProjectionTopologyMode::External,
        FluentIconGlyph::SecondScreen,
        L"仅第二屏幕",
        L"仅在外接显示器或投影仪上显示",
        L"Second screen only",
        L"Show only on external display",
    },
}};

} // namespace

ProjectionSubView::ProjectionSubView() {
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(6.0f);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (on_back_requested_) {
            on_back_requested_();
        }
    });

    AddChild(back_btn_);
}

void ProjectionSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    RefreshCurrentTopology();
}

void ProjectionSubView::OnSubViewShown() noexcept {
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_index_.reset();
    pressed_index_.reset();
    RefreshCurrentTopology();
}

uint32_t ProjectionSubView::CountAvailableDisplayTargets() noexcept {
    return os::CountAvailableDisplayTargets();
}

ProjectionTopologyMode ProjectionSubView::QuerySystemTopologyMode() noexcept {
    switch (os::QueryDisplayTopologyMode()) {
        case os::DisplayTopologyMode::Clone:
            return ProjectionTopologyMode::Clone;
        case os::DisplayTopologyMode::Extend:
            return ProjectionTopologyMode::Extend;
        case os::DisplayTopologyMode::External:
            return ProjectionTopologyMode::External;
        case os::DisplayTopologyMode::Internal:
        default:
            return ProjectionTopologyMode::Internal;
    }
}

UINT32 ProjectionSubView::ToSetDisplayConfigFlag(ProjectionTopologyMode mode) noexcept {
    switch (mode) {
        case ProjectionTopologyMode::Clone:
            return os::ToSetDisplayConfigFlag(os::DisplayTopologyMode::Clone);
        case ProjectionTopologyMode::Extend:
            return os::ToSetDisplayConfigFlag(os::DisplayTopologyMode::Extend);
        case ProjectionTopologyMode::External:
            return os::ToSetDisplayConfigFlag(os::DisplayTopologyMode::External);
        case ProjectionTopologyMode::Internal:
        default:
            return os::ToSetDisplayConfigFlag(os::DisplayTopologyMode::Internal);
    }
}

void ProjectionSubView::RefreshCurrentTopology() noexcept {
    active_mode_ = QuerySystemTopologyMode();
    status_text_.clear();
    Invalidate();
}

bool ProjectionSubView::ApplyTopologyMode(ProjectionTopologyMode mode) noexcept {
    if (mode != ProjectionTopologyMode::Internal && CountAvailableDisplayTargets() == 1) {
        active_mode_ = ProjectionTopologyMode::Internal;
        status_text_ = TrZhEnC(L"未检测到外接显示器", L"No secondary display detected");
        if (on_topology_changed_) {
            on_topology_changed_(active_mode_);
        }
        Invalidate();
        return false;
    }

    if (mode == active_mode_) {
        status_text_.clear();
        Invalidate();
        return true;
    }

    const LONG ret = ::SetDisplayConfig(0, nullptr, 0, nullptr, ToSetDisplayConfigFlag(mode));
    if (ret == ERROR_SUCCESS) {
        active_mode_ = mode;
        status_text_.clear();
        if (on_topology_changed_) {
            on_topology_changed_(active_mode_);
        }
        Invalidate();
        return true;
    }

    active_mode_ = QuerySystemTopologyMode();
    status_text_ = TrZhEnC(L"未检测到外接显示器", L"No secondary display detected");
    if (on_topology_changed_) {
        on_topology_changed_(active_mode_);
    }
    Invalidate();
    return false;
}

RectF ProjectionSubView::GetListViewportRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float top = kHeaderHeightDip + 10.0f;
    const float bottom = (std::max)(top + 40.0f, local.Height() - 12.0f);
    return RectF{
        kHorizontalPaddingDip,
        top,
        (std::max)(kHorizontalPaddingDip + 80.0f, local.Width() - kHorizontalPaddingDip),
        bottom,
    };
}

float ProjectionSubView::GetMaxScrollY() const noexcept {
    constexpr float kTotalContentH = 4.0f * kOptionRowHeightDip + 3.0f * kOptionRowGapDip;
    const RectF vp = GetListViewportRectLocal();
    return (std::max)(0.0f, kTotalContentH - vp.Height());
}

std::optional<size_t> ProjectionSubView::HitTestOptionRow(PointF local_pt) const noexcept {
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    const float rel_y = local_pt.y - vp.top + scroll_offset_y_;
    if (rel_y < 0.0f) {
        return std::nullopt;
    }
    const float step = kOptionRowHeightDip + kOptionRowGapDip;
    const size_t idx = static_cast<size_t>(rel_y / step);
    if (idx >= kProjectionOptions.size()) {
        return std::nullopt;
    }
    if ((rel_y - static_cast<float>(idx) * step) > kOptionRowHeightDip) {
        return std::nullopt;
    }
    return idx;
}

SizeF ProjectionSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 360.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void ProjectionSubView::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);

    if (back_btn_) {
        back_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }
}

void ProjectionSubView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    const float op = ctx.accumulated_opacity;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    auto mod_brush = [&](ThemeBrushRole role, float extra_a = 1.0f) -> ID2D1SolidColorBrush* {
        if (op >= 0.999f && extra_a >= 0.999f) {
            return ctx.brushes->GetBrush(role);
        }
        ColorRgba c = ctx.brushes->GetBrushColor(role);
        c.a *= (op * extra_a);
        return ctx.brushes->GetOrCreateSolidBrush(c);
    };

    ID2D1SolidColorBrush* text_primary = mod_brush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* text_secondary = mod_brush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::AccentTextFill);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // Header Title ("投影" / "Project")
    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                TrZhEn(L"投影", L"Project"),
                TextFormatRole::Body,
                120.0f,
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    if (!status_text_.empty() && text_secondary != nullptr) {
        const float st_x = title_x + (is_en ? 64.0f : 44.0f);
        const float st_w = (std::max)(40.0f, local.Width() - kHorizontalPaddingDip - st_x);
        if (auto sl = ctx.brushes->CreateTextLayout(status_text_, TextFormatRole::Caption, st_w, kHeaderHeightDip, true)) {
            sl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            ctx.dc->DrawTextLayout(D2D1::Point2F(st_x, 0.0f), sl.Get(), text_secondary);
        }
    }

    // 1px Header Divider
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }

    const RectF vp = GetListViewportRectLocal();
    core::PushPixelSnappedClip(ctx.dc, vp, ctx.scale_factor);

    for (size_t i = 0; i < kProjectionOptions.size(); ++i) {
        const ProjectionOptionSpec& opt = kProjectionOptions[i];
        const float row_y = vp.top - scroll_offset_y_ +
                            static_cast<float>(i) * (kOptionRowHeightDip + kOptionRowGapDip);
        const RectF row_rc = RectF::FromXYWH(vp.left, row_y, vp.Width(), kOptionRowHeightDip);
        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const bool is_active = (opt.mode == active_mode_);
        const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == i);

        qs_style::PaintFramelessRowBackground(
            ctx.dc, ctx.brushes, row_rc, is_active, is_hovered, is_pressed, op, 6.0f);
        if (is_active) {
            qs_style::PaintRowAccentIndicator(ctx.dc, ctx.brushes, row_rc, op);
        }
        if (IsKbFocusRingVisible() && kb_focus_index_ == i) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
        }

        // Option Icon
        const RectF icon_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top, 26.0f, row_rc.Height());
        ID2D1SolidColorBrush* icon_br = is_active && accent_brush != nullptr ? accent_brush : text_primary;
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, opt.glyph, icon_rc, icon_br, 18.0f);
        }

        // Option Title & Description (keep regular Body weight even when active)
        const float text_x = icon_rc.right + 10.0f;
        const float text_w = (std::max)(60.0f, row_rc.right - (is_active ? 34.0f : 12.0f) - text_x);
        if (text_primary != nullptr) {
            if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                    is_en ? std::wstring_view(opt.title_en) : ZhUi(opt.title_zh),
                    TextFormatRole::Body,
                    text_w,
                    22.0f,
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 6.0f), tl.Get(), text_primary);
            }
        }
        if (text_secondary != nullptr) {
            if (auto dl = ctx.brushes->GetOrCreateTextLayout(
                    is_en ? std::wstring_view(opt.desc_en) : ZhUi(opt.desc_zh),
                    TextFormatRole::Caption,
                    text_w,
                    18.0f,
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 27.0f), dl.Get(), text_secondary);
            }
        }

        // Trailing CheckMark on Active Topology
        if (is_active && accent_brush != nullptr) {
            const RectF check_rc = RectF::FromXYWH(row_rc.right - 30.0f, row_rc.top, 24.0f, row_rc.Height());
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, check_rc, accent_brush, 14.0f);
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

void ProjectionSubView::OnMouseMove(MouseEvent& event) {
    const auto hit = HitTestOptionRow(event.local_pos_dip);
    if (hit != hovered_index_) {
        hovered_index_ = hit;
        Invalidate();
    }
}

void ProjectionSubView::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (hovered_index_.has_value() || pressed_index_.has_value()) {
        hovered_index_.reset();
        pressed_index_.reset();
        Invalidate();
    }
}

void ProjectionSubView::OnMouseDown(MouseEvent& event) {
    if (event.button == MouseButton::Left) {
        const auto hit = HitTestOptionRow(event.local_pos_dip);
        if (hit.has_value()) {
            pressed_index_ = hit;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
    }
}

void ProjectionSubView::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Left && pressed_index_.has_value()) {
        const size_t idx = *pressed_index_;
        pressed_index_.reset();
        ReleaseMouseCapture();

        const auto released = HitTestOptionRow(event.local_pos_dip);
        hovered_index_ = released;
        if (released.has_value() && *released == idx && idx < kProjectionOptions.size()) {
            kb_focus_index_ = idx;
            (void)ApplyTopologyMode(kProjectionOptions[idx].mode);
        } else {
            Invalidate();
        }
        event.handled = true;
    }
}

void ProjectionSubView::OnMouseCaptureLost() {
    if (pressed_index_.has_value()) {
        pressed_index_.reset();
        Invalidate();
    }
}

void ProjectionSubView::OnSubViewHidden() noexcept {
    hovered_index_.reset();
    pressed_index_.reset();
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
}

void ProjectionSubView::OnFocusGained() {
    if (kb_focus_index_ >= kProjectionOptions.size()) {
        kb_focus_index_ = static_cast<size_t>(active_mode_);
    }
    Invalidate();
}

void ProjectionSubView::OnFocusLost() {
    Invalidate();
}

bool ProjectionSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void ProjectionSubView::ScrollOptionIntoView(size_t idx) {
    const RectF vp = GetListViewportRectLocal();
    const float row_top = vp.top - scroll_offset_y_ +
        static_cast<float>(idx) * (kOptionRowHeightDip + kOptionRowGapDip);
    const float row_bottom = row_top + kOptionRowHeightDip;
    if (row_bottom > vp.bottom) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ + (row_bottom - vp.bottom), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    } else if (row_top < vp.top) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - row_top), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
}

void ProjectionSubView::FocusOption(size_t idx, bool from_kb) {
    if (idx >= kProjectionOptions.size()) {
        return;
    }
    kb_focus_index_ = idx;
    ScrollOptionIntoView(idx);
    RequestFocus(from_kb);
    Invalidate();
}

void ProjectionSubView::OnMouseWheel(MouseEvent& event) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            18.0f, GetListViewportRectLocal().Height());
        smooth_scroll_.HandleWheel(
            this,
            scroll_offset_y_,
            max_scroll,
            event.wheel_delta,
            notch_dist,
            [this](float new_y) {
                if (std::abs(new_y - scroll_offset_y_) > 0.05f) {
                    scroll_offset_y_ = new_y;
                    Invalidate();
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }
}

void ProjectionSubView::OnKeyDown(KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool back_usable = (back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled());
    const size_t count = kProjectionOptions.size();

    if (event.virtual_key == VK_TAB) {
        if (cur_focus == back_btn_.get()) {
            FocusOption(std::min(kb_focus_index_, count - 1), true);
        } else if (back_usable) {
            back_btn_->RequestFocus(true);
        } else {
            FocusOption(std::min(kb_focus_index_, count - 1), true);
        }
        event.handled = true;
        return;
    }

    if (cur_focus == back_btn_.get()) {
        if (event.virtual_key == VK_DOWN) {
            FocusOption(0, true);
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
        const bool was_kb = (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
        size_t cur = was_kb ? std::min(kb_focus_index_, count - 1) : static_cast<size_t>(active_mode_);
        size_t next = cur;
        if (event.virtual_key == VK_HOME) {
            next = 0;
        } else if (event.virtual_key == VK_END) {
            next = count - 1;
        } else if (event.virtual_key == VK_UP) {
            if (was_kb && cur == 0 && back_usable) {
                back_btn_->RequestFocus(true);
                event.handled = true;
                return;
            }
            next = (cur > 0) ? (cur - 1) : (count - 1);
        } else {
            next = (cur + 1 < count) ? (cur + 1) : 0;
        }
        FocusOption(next, true);
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        const size_t idx = std::min(kb_focus_index_, count - 1);
        (void)ApplyTopologyMode(kProjectionOptions[idx].mode);
        event.handled = true;
    }
}

} // namespace liteshell::modules
