#include "os/pch.h"
#include "AccessibilitySubView.h"
#include "QuickSettingsStyle.h"

namespace liteshell::modules {

namespace {

struct AccessibilityRowSpec {
    os::QuickAccessibilityFeature feature;
    FluentIconGlyph glyph;
    const wchar_t* title_zh;
    const wchar_t* title_en;
    bool is_app_backed;
};

constexpr std::array<AccessibilityRowSpec, 7> kAccessibilityRows = {{
    {
        os::QuickAccessibilityFeature::Magnifier,
        FluentIconGlyph::ZoomMagnifier,
        L"放大镜",
        L"Magnifier",
        true,
    },
    {
        os::QuickAccessibilityFeature::ColorFilters,
        FluentIconGlyph::ColorPalette,
        L"颜色滤镜",
        L"Color filters",
        false,
    },
    {
        os::QuickAccessibilityFeature::Narrator,
        FluentIconGlyph::SpeechNarrator,
        L"讲述人",
        L"Narrator",
        true,
    },
    {
        os::QuickAccessibilityFeature::MonoAudio,
        FluentIconGlyph::SpeakerMono,
        L"单声道音频",
        L"Mono audio",
        false,
    },
    {
        os::QuickAccessibilityFeature::LiveCaptions,
        FluentIconGlyph::ClosedCaption,
        L"实时字幕",
        L"Live captions",
        true,
    },
    {
        os::QuickAccessibilityFeature::StickyKeys,
        FluentIconGlyph::Keyboard,
        L"粘滞键",
        L"Sticky keys",
        false,
    },
    {
        os::QuickAccessibilityFeature::VoiceAccess,
        FluentIconGlyph::Microphone,
        L"语音访问",
        L"Voice access",
        true,
    },
}};

[[nodiscard]] const AccessibilityRowSpec& FindSpec(os::QuickAccessibilityFeature f) noexcept {
    const size_t idx = static_cast<size_t>(f);
    if (idx < kAccessibilityRows.size()) {
        return kAccessibilityRows[idx];
    }
    return kAccessibilityRows[0];
}

} // namespace

AccessibilitySubView::AccessibilitySubView()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)) {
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

AccessibilitySubView::~AccessibilitySubView() {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
}

void AccessibilitySubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
}

void AccessibilitySubView::RebuildVisibleItems() {
    visible_items_.clear();
    visible_items_.reserve(kAccessibilityRows.size());
    for (const auto& spec : kAccessibilityRows) {
        if (snapshot_.Get(spec.feature).available) {
            visible_items_.push_back(spec.feature);
        }
    }
    if (!visible_items_.empty() && kb_focus_index_ >= visible_items_.size()) {
        kb_focus_index_ = visible_items_.size() - 1;
    }
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
}

void AccessibilitySubView::RefreshStateNow() {
    const os::QuickAccessibilitySnapshot fresh = os::QueryQuickAccessibilitySnapshot();
    for (size_t i = 0; i < kFeatureCount; ++i) {
        const auto f = static_cast<os::QuickAccessibilityFeature>(i);
        const auto fresh_item = fresh.Get(f);
        auto apply_slot = [&](os::QuickAccessibilityItemState& dst) noexcept {
            dst.available = fresh_item.available;
            if (feature_in_flight_[i] == 0) {
                dst.enabled = fresh_item.enabled;
            }
        };
        switch (f) {
            case os::QuickAccessibilityFeature::Magnifier:    apply_slot(snapshot_.magnifier); break;
            case os::QuickAccessibilityFeature::ColorFilters: apply_slot(snapshot_.color_filters); break;
            case os::QuickAccessibilityFeature::Narrator:     apply_slot(snapshot_.narrator); break;
            case os::QuickAccessibilityFeature::MonoAudio:    apply_slot(snapshot_.mono_audio); break;
            case os::QuickAccessibilityFeature::LiveCaptions: apply_slot(snapshot_.live_captions); break;
            case os::QuickAccessibilityFeature::StickyKeys:   apply_slot(snapshot_.sticky_keys); break;
            case os::QuickAccessibilityFeature::VoiceAccess:  apply_slot(snapshot_.voice_access); break;
        }
    }
    RebuildVisibleItems();
    Invalidate();
}

void AccessibilitySubView::OnSubViewShown() {
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_index_.reset();
    pressed_index_.reset();
    status_text_.clear();
    RefreshStateNow();
}

void AccessibilitySubView::OnSubViewHidden() {
    hovered_index_.reset();
    pressed_index_.reset();
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
}

RectF AccessibilitySubView::GetListViewportRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float top = kHeaderHeightDip + 8.0f;
    const float bottom = (std::max)(top + 40.0f, local.Height() - 12.0f);
    return RectF{
        0.0f,
        top,
        (std::max)(80.0f, local.Width()),
        bottom,
    };
}

float AccessibilitySubView::GetMaxScrollY() const noexcept {
    if (visible_items_.empty()) {
        return 0.0f;
    }
    const float count = static_cast<float>(visible_items_.size());
    const float total_h = count * kRowHeightDip + (count - 1.0f) * kRowGapDip;
    const RectF vp = GetListViewportRectLocal();
    return (std::max)(0.0f, total_h - vp.Height());
}

RectF AccessibilitySubView::GetRowRectLocal(size_t visible_idx) const noexcept {
    const RectF vp = GetListViewportRectLocal();
    const float y = vp.top - scroll_offset_y_ +
                    static_cast<float>(visible_idx) * (kRowHeightDip + kRowGapDip);
    const float row_w = (std::max)(80.0f, vp.Width() - kHorizontalPaddingDip * 2.0f);
    return RectF::FromXYWH(kHorizontalPaddingDip, y, row_w, kRowHeightDip);
}

RectF AccessibilitySubView::GetSwitchRectLocal(size_t visible_idx) const noexcept {
    const RectF row_rc = GetRowRectLocal(visible_idx);
    return RectF::FromXYWH(
        row_rc.right - qs_style::kSwitchWidthDip,
        row_rc.top + (row_rc.Height() - qs_style::kSwitchHeightDip) * 0.5f,
        qs_style::kSwitchWidthDip,
        qs_style::kSwitchHeightDip);
}

std::optional<size_t> AccessibilitySubView::HitTestSwitch(PointF local_pt) const noexcept {
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt) || visible_items_.empty()) {
        return std::nullopt;
    }
    for (size_t i = 0; i < visible_items_.size(); ++i) {
        const RectF sw_rc = GetSwitchRectLocal(i);
        if (sw_rc.bottom < vp.top - qs_style::kToggleHitPadDip ||
            sw_rc.top > vp.bottom + qs_style::kToggleHitPadDip) {
            continue;
        }
        if (qs_style::ExpandToggleHitRect(sw_rc).Contains(local_pt)) {
            return i;
        }
    }
    return std::nullopt;
}

void AccessibilitySubView::ToggleVisibleRow(size_t visible_idx) {
    if (visible_idx >= visible_items_.size()) {
        return;
    }
    const os::QuickAccessibilityFeature feature = visible_items_[visible_idx];
    const size_t f_idx = static_cast<size_t>(feature);
    if (f_idx >= kFeatureCount) {
        return;
    }

    const bool target_on = !snapshot_.Get(feature).enabled;
    snapshot_.SetEnabled(feature, target_on);
    status_text_.clear();
    const uint64_t my_seq = ++feature_seq_[f_idx];
    EventBus* bus = ctx_.eventBus;
    if (bus != nullptr) {
        ++feature_in_flight_[f_idx];
    }
    Invalidate();

    const bool is_app_backed = FindSpec(feature).is_app_backed;
    const std::shared_ptr<std::atomic<bool>> token = alive_token_;

    auto worker = [this, token, bus, feature, f_idx, target_on, my_seq, is_app_backed]() {
        if (!token || !token->load(std::memory_order_acquire)) {
            return;
        }
        const bool ok = os::SetQuickAccessibilityFeature(feature, target_on);
        os::QuickAccessibilitySnapshot verified = os::QueryQuickAccessibilitySnapshot();
        if (ok && is_app_backed && verified.Get(feature).enabled != target_on) {
            for (int attempt = 0; attempt < 10; ++attempt) {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                ::Sleep(100);
                verified = os::QueryQuickAccessibilitySnapshot();
                if (verified.Get(feature).enabled == target_on) {
                    break;
                }
            }
        }
        if (bus != nullptr && token->load(std::memory_order_acquire)) {
            bus->PostCallbackToMainThread([this, token, f_idx, my_seq, ok, verified]() {
                if (!token || !token->load(std::memory_order_acquire)) {
                    return;
                }
                if (feature_in_flight_[f_idx] > 0) {
                    --feature_in_flight_[f_idx];
                }
                for (size_t i = 0; i < kFeatureCount; ++i) {
                    const auto cur_f = static_cast<os::QuickAccessibilityFeature>(i);
                    const bool can_update_state =
                        (i == f_idx) ? (feature_seq_[i] == my_seq) : (feature_in_flight_[i] == 0);
                    const auto v_item = verified.Get(cur_f);
                    auto merge_slot = [&](os::QuickAccessibilityItemState& dst) noexcept {
                        dst.available = v_item.available;
                        if (can_update_state) {
                            dst.enabled = v_item.enabled;
                        }
                    };
                    switch (cur_f) {
                        case os::QuickAccessibilityFeature::Magnifier:    merge_slot(snapshot_.magnifier); break;
                        case os::QuickAccessibilityFeature::ColorFilters: merge_slot(snapshot_.color_filters); break;
                        case os::QuickAccessibilityFeature::Narrator:     merge_slot(snapshot_.narrator); break;
                        case os::QuickAccessibilityFeature::MonoAudio:    merge_slot(snapshot_.mono_audio); break;
                        case os::QuickAccessibilityFeature::LiveCaptions: merge_slot(snapshot_.live_captions); break;
                        case os::QuickAccessibilityFeature::StickyKeys:   merge_slot(snapshot_.sticky_keys); break;
                        case os::QuickAccessibilityFeature::VoiceAccess:  merge_slot(snapshot_.voice_access); break;
                    }
                }
                if (feature_seq_[f_idx] == my_seq) {
                    if (!ok) {
                        status_text_ = TrZhEnC(L"操作未能完成", L"Action failed");
                    } else {
                        status_text_.clear();
                    }
                }
                RebuildVisibleItems();
                Invalidate();
            });
        }
    };

    if (ctx_.threadPool != nullptr) {
        ctx_.threadPool->SubmitMta(std::move(worker));
    } else {
        std::thread(std::move(worker)).detach();
    }
}

SizeF AccessibilitySubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : qs_style::kSubViewMinHeightDip;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void AccessibilitySubView::Arrange(const RectF& final_rect_dip) {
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

void AccessibilitySubView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    const float op = ctx.accumulated_opacity;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const ColorRgba text_pri_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (text_pri_raw.r > 0.5f);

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

    // 1. Header Title ("辅助功能" / "Accessibility")
    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                TrZhEn(L"辅助功能", L"Accessibility"),
                TextFormatRole::Body,
                160.0f,
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    if (!status_text_.empty() && text_secondary != nullptr) {
        const float st_x = title_x + (is_en ? 104.0f : 72.0f);
        const float st_w = (std::max)(40.0f, local.Width() - kHorizontalPaddingDip - st_x);
        if (auto sl = ctx.brushes->CreateTextLayout(
                status_text_, TextFormatRole::Caption, st_w, kHeaderHeightDip, true)) {
            sl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            ctx.dc->DrawTextLayout(D2D1::Point2F(st_x, 0.0f), sl.Get(), text_secondary);
        }
    }

    // 1px Header Divider
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }

    // 2. Scrollable Switch List
    const RectF vp = GetListViewportRectLocal();
    core::PushPixelSnappedClip(ctx.dc, vp, ctx.scale_factor);

    for (size_t i = 0; i < visible_items_.size(); ++i) {
        const os::QuickAccessibilityFeature feature = visible_items_[i];
        const AccessibilityRowSpec& spec = FindSpec(feature);
        const RectF row_rc = GetRowRectLocal(i);
        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const bool is_on = snapshot_.Get(feature).enabled;
        const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == i);

        // Leading Icon
        const RectF icon_rc = RectF::FromXYWH(row_rc.left + 4.0f, row_rc.top, 24.0f, row_rc.Height());
        ID2D1SolidColorBrush* icon_br = (is_on && accent_brush != nullptr) ? accent_brush : text_secondary;
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, spec.glyph, icon_rc, icon_br, 15.5f);
        }

        // Trailing Zero-Curve Pill Switch (only the toggle switch is interactive, matching Settings & other subviews)
        const RectF sw_rc = GetSwitchRectLocal(i);
        qs_style::DrawToggleSwitch(
            ctx.dc, ctx.brushes, sw_rc, is_on, true, is_dark_theme, is_hovered, is_pressed, op);
        if (IsKbFocusRingVisible() && kb_focus_index_ == i) {
            qs_style::DrawKeyboardFocusRing(
                ctx.dc, ctx.brushes, sw_rc.Inflate(3.0f, 3.0f), sw_rc.Height() * 0.5f + 3.0f, op);
        }

        // Feature Label
        const float text_x = icon_rc.right + 8.0f;
        const float text_w = (std::max)(40.0f, sw_rc.left - 12.0f - text_x);
        if (text_primary != nullptr) {
            if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                    is_en ? std::wstring_view(spec.title_en) : ZhUi(spec.title_zh),
                    TextFormatRole::Body,
                    text_w,
                    row_rc.Height(),
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top), ll.Get(), text_primary);
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

CursorType AccessibilitySubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (HitTestSwitch(local_pos_dip).has_value()) {
        return CursorType::Hand;
    }
    return CursorType::Arrow;
}

void AccessibilitySubView::OnMouseMove(MouseEvent& event) {
    const auto hit = HitTestSwitch(event.local_pos_dip);
    if (hit != hovered_index_) {
        hovered_index_ = hit;
        Invalidate();
    }
}

void AccessibilitySubView::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (hovered_index_.has_value() || pressed_index_.has_value()) {
        hovered_index_.reset();
        pressed_index_.reset();
        Invalidate();
    }
}

void AccessibilitySubView::OnMouseDown(MouseEvent& event) {
    if (event.button == MouseButton::Left) {
        const auto hit = HitTestSwitch(event.local_pos_dip);
        if (hit.has_value()) {
            pressed_index_ = hit;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
    }
}

void AccessibilitySubView::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Left && pressed_index_.has_value()) {
        const size_t idx = *pressed_index_;
        pressed_index_.reset();
        ReleaseMouseCapture();

        const auto released = HitTestSwitch(event.local_pos_dip);
        hovered_index_ = released;
        if (released.has_value() && *released == idx && idx < visible_items_.size()) {
            kb_focus_index_ = idx;
            RequestFocus(false);
            ToggleVisibleRow(idx);
        } else {
            Invalidate();
        }
        event.handled = true;
    }
}

void AccessibilitySubView::OnMouseCaptureLost() {
    if (pressed_index_.has_value()) {
        pressed_index_.reset();
        Invalidate();
    }
}

void AccessibilitySubView::OnFocusGained() {
    if (!visible_items_.empty() && kb_focus_index_ >= visible_items_.size()) {
        kb_focus_index_ = 0;
    }
    Invalidate();
}

void AccessibilitySubView::OnFocusLost() {
    Invalidate();
}

bool AccessibilitySubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void AccessibilitySubView::ScrollRowIntoView(size_t visible_idx) {
    const RectF vp = GetListViewportRectLocal();
    const float row_top = vp.top - scroll_offset_y_ +
        static_cast<float>(visible_idx) * (kRowHeightDip + kRowGapDip);
    const float row_bottom = row_top + kRowHeightDip;
    if (row_bottom > vp.bottom) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ + (row_bottom - vp.bottom), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    } else if (row_top < vp.top) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - row_top), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
}

void AccessibilitySubView::FocusRow(size_t visible_idx, bool from_kb) {
    if (visible_idx >= visible_items_.size()) {
        return;
    }
    kb_focus_index_ = visible_idx;
    ScrollRowIntoView(visible_idx);
    RequestFocus(from_kb);
    Invalidate();
}

void AccessibilitySubView::OnMouseWheel(MouseEvent& event) {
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

void AccessibilitySubView::OnKeyDown(KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool back_usable = (back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled());
    const size_t count = visible_items_.size();

    if (event.virtual_key == VK_TAB) {
        if (cur_focus == back_btn_.get()) {
            if (count > 0) {
                FocusRow(std::min(kb_focus_index_, count - 1), true);
            }
        } else if (back_usable) {
            back_btn_->RequestFocus(true);
        }
        event.handled = true;
        return;
    }

    if (cur_focus == back_btn_.get()) {
        if (event.virtual_key == VK_DOWN && count > 0) {
            FocusRow(0, true);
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

    if (count == 0) {
        return;
    }

    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
        const bool was_kb = (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
        const size_t cur = was_kb ? std::min(kb_focus_index_, count - 1) : 0;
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
        FocusRow(next, true);
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) {
            host->SetFocusFromKeyboard(true);
        }
        ToggleVisibleRow(std::min(kb_focus_index_, count - 1));
        event.handled = true;
    }
}

} // namespace liteshell::modules
