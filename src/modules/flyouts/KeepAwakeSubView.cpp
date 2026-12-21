#include "os/pch.h"
#include "KeepAwakeSubView.h"
#include "QuickSettingsStyle.h"

namespace liteshell::modules {

namespace {

struct KeepAwakeModeSpec {
    KeepAwakeMode mode;
    uint32_t interval_minutes;
    FluentIconGlyph glyph;
    const wchar_t* label_zh;
    const wchar_t* label_en;
};

constexpr std::array<KeepAwakeModeSpec, 4> kKeepAwakeModes = {{
    {KeepAwakeMode::Indefinite, 0, FluentIconGlyph::KeepAwake, L"一直保持唤醒", L"Keep awake indefinitely"},
    {KeepAwakeMode::Interval, 30, FluentIconGlyph::Timer, L"保持 30 分钟", L"For 30 minutes"},
    {KeepAwakeMode::Interval, 60, FluentIconGlyph::Timer, L"保持 1 小时", L"For 1 hour"},
    {KeepAwakeMode::Interval, 120, FluentIconGlyph::Timer, L"保持 2 小时", L"For 2 hours"},
}};

constexpr float kToggleHitPadDip = 6.0f;

[[nodiscard]] constexpr RectF ExpandToggleHitRect(const RectF& rc) noexcept {
    return RectF{
        rc.left - kToggleHitPadDip,
        rc.top - kToggleHitPadDip,
        rc.right + kToggleHitPadDip,
        rc.bottom + kToggleHitPadDip};
}

} // namespace

KeepAwakeSubView::KeepAwakeSubView() {
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(qs_style::kButtonRadiusDip);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (on_back_requested_) {
            on_back_requested_();
        }
    });

    AddChild(back_btn_);
}

void KeepAwakeSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.keepAwakeService != nullptr) {
        OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
    }
}

void KeepAwakeSubView::OnSubViewShown() {
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_zone_ = HitZone::None;
    if (pressed_zone_ != HitZone::None) {
        pressed_zone_ = HitZone::None;
        ReleaseMouseCapture();
    }
    if (ctx_.keepAwakeService != nullptr) {
        ctx_.keepAwakeService->RefreshRemainingTime();
        OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
    } else {
        Invalidate();
    }
}

void KeepAwakeSubView::OnKeepAwakeStateChanged(const KeepAwakeSnapshot& snapshot) {
    snapshot_ = snapshot;
    Invalidate();
}

RectF KeepAwakeSubView::GetHeaderToggleSwitchRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    constexpr float kW = qs_style::kSwitchWidthDip;
    constexpr float kH = qs_style::kSwitchHeightDip;
    return RectF::FromXYWH(
        local.Width() - kHorizontalPaddingDip - kW,
        (kHeaderHeightDip - kH) * 0.5f,
        kW,
        kH);
}

RectF KeepAwakeSubView::GetBodyViewportRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float top = kHeaderHeightDip + 1.0f;
    return RectF::FromXYWH(
        0.0f,
        top,
        local.Width(),
        (std::max)(40.0f, local.Height() - top));
}

float KeepAwakeSubView::GetMaxScrollY() const noexcept {
    constexpr float kTotalContentH =
        kBodyTopGapDip +
        static_cast<float>(kKeepAwakeModes.size()) * kModeRowHeightDip +
        static_cast<float>(kKeepAwakeModes.size() - 1) * kModeRowGapDip +
        kSectionGapDip * 2.0f +
        kScreenRowHeightDip +
        12.0f;
    const RectF vp = GetBodyViewportRectLocal();
    return (std::max)(0.0f, kTotalContentH - vp.Height());
}

RectF KeepAwakeSubView::GetModeRowRectLocal(size_t index) const noexcept {
    if (index >= kKeepAwakeModes.size()) {
        return {};
    }
    const RectF vp = GetBodyViewportRectLocal();
    const float w = (std::max)(80.0f, vp.Width() - kHorizontalPaddingDip * 2.0f);
    const float list_top = vp.top + kBodyTopGapDip - scroll_offset_y_;
    const float row_y = list_top + static_cast<float>(index) * (kModeRowHeightDip + kModeRowGapDip);
    return RectF::FromXYWH(kHorizontalPaddingDip, row_y, w, kModeRowHeightDip);
}

RectF KeepAwakeSubView::GetScreenToggleRowRectLocal() const noexcept {
    const RectF last_row = GetModeRowRectLocal(kKeepAwakeModes.size() - 1);
    return RectF::FromXYWH(
        last_row.left,
        last_row.bottom + kSectionGapDip * 2.0f,
        last_row.Width(),
        kScreenRowHeightDip);
}

RectF KeepAwakeSubView::GetScreenToggleSwitchRectLocal() const noexcept {
    const RectF row_rc = GetScreenToggleRowRectLocal();
    constexpr float kW = qs_style::kSwitchWidthDip;
    constexpr float kH = qs_style::kSwitchHeightDip;
    return RectF::FromXYWH(
        row_rc.right - kW,
        row_rc.top + (row_rc.Height() - kH) * 0.5f,
        kW,
        kH);
}

KeepAwakeSubView::HitZone KeepAwakeSubView::HitTestLocal(PointF local_pt) const noexcept {
    if (ExpandToggleHitRect(GetHeaderToggleSwitchRectLocal()).Contains(local_pt)) {
        return HitZone::HeaderToggleSwitch;
    }
    const RectF vp = GetBodyViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return HitZone::None;
    }
    for (size_t i = 0; i < kKeepAwakeModes.size(); ++i) {
        if (GetModeRowRectLocal(i).Contains(local_pt)) {
            return static_cast<HitZone>(static_cast<uint8_t>(HitZone::ModeRow0) + i);
        }
    }
    if (ExpandToggleHitRect(GetScreenToggleSwitchRectLocal()).Contains(local_pt)) {
        return HitZone::KeepScreenOnSwitch;
    }
    return HitZone::None;
}

bool KeepAwakeSubView::IsModeRowActive(size_t index) const noexcept {
    if (index >= kKeepAwakeModes.size()) {
        return false;
    }
    const auto& spec = kKeepAwakeModes[index];
    if (spec.mode != snapshot_.mode) {
        return false;
    }
    if (spec.mode == KeepAwakeMode::Interval) {
        return snapshot_.total_minutes == spec.interval_minutes;
    }
    return true;
}

std::optional<size_t> KeepAwakeSubView::GetActiveModeRowIndex() const noexcept {
    for (size_t i = 0; i < kKeepAwakeModes.size(); ++i) {
        if (IsModeRowActive(i)) {
            return i;
        }
    }
    return std::nullopt;
}

void KeepAwakeSubView::ToggleMaster() {
    if (ctx_.keepAwakeService != nullptr) {
        if (snapshot_.IsActive()) {
            ctx_.keepAwakeService->SetOff();
        } else {
            ctx_.keepAwakeService->SetIndefinite();
        }
        OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
    } else {
        snapshot_.mode = snapshot_.IsActive() ? KeepAwakeMode::Off : KeepAwakeMode::Indefinite;
        snapshot_.total_minutes = 0;
        snapshot_.remaining_minutes = 0;
        Invalidate();
    }
}

void KeepAwakeSubView::ToggleKeepScreenOn() {
    const bool next_state = !snapshot_.keep_screen_on;
    if (ctx_.keepAwakeService != nullptr) {
        ctx_.keepAwakeService->SetKeepScreenOn(next_state);
        OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
    } else {
        snapshot_.keep_screen_on = next_state;
        Invalidate();
    }
}

void KeepAwakeSubView::ApplyModeRow(size_t index) {
    if (index >= kKeepAwakeModes.size()) {
        return;
    }
    const auto& spec = kKeepAwakeModes[index];
    if (ctx_.keepAwakeService != nullptr) {
        switch (spec.mode) {
            case KeepAwakeMode::Off:
                ctx_.keepAwakeService->SetOff();
                break;
            case KeepAwakeMode::Indefinite:
                ctx_.keepAwakeService->SetIndefinite();
                break;
            case KeepAwakeMode::Interval:
                ctx_.keepAwakeService->SetIntervalMinutes(spec.interval_minutes);
                break;
        }
        OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
    } else {
        snapshot_.mode = spec.mode;
        snapshot_.total_minutes = spec.interval_minutes;
        snapshot_.remaining_minutes = spec.interval_minutes;
        Invalidate();
    }
}

SizeF KeepAwakeSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 368.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void KeepAwakeSubView::Arrange(const RectF& final_rect_dip) {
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

void KeepAwakeSubView::OnPaint(const PaintContext& ctx) {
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

    // ------------------------------------------------------------------------
    // 1. Header: Back button (child) + Title + Master Pill Toggle + 1px Divider
    // ------------------------------------------------------------------------
    const RectF header_sw_rc = GetHeaderToggleSwitchRectLocal();
    const bool header_sw_hov = (hovered_zone_ == HitZone::HeaderToggleSwitch);
    const bool header_sw_prs = (pressed_zone_ == HitZone::HeaderToggleSwitch);

    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                TrZhEnC(L"保持唤醒", L"Keep awake"),
                TextFormatRole::Body,
                (std::max)(80.0f, header_sw_rc.left - 10.0f - title_x),
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, header_sw_rc, snapshot_.IsActive(), true, is_dark_theme, header_sw_hov, header_sw_prs, op);
    if (IsKbFocusRingVisible() && kb_focus_zone_ == HitZone::HeaderToggleSwitch) {
        qs_style::DrawKeyboardFocusRing(
            ctx.dc, ctx.brushes, header_sw_rc.Inflate(3.0f, 3.0f), header_sw_rc.Height() * 0.5f + 3.0f, op);
    }

    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }

    // ------------------------------------------------------------------------
    // Body Viewport (clipped cleanly for overflow resilience; zero PushLayer)
    // ------------------------------------------------------------------------
    const RectF vp = GetBodyViewportRectLocal();
    core::PushPixelSnappedClip(ctx.dc, vp, ctx.scale_factor);

    // ------------------------------------------------------------------------
    // 2. Mode List (4 compact 42 DIP frameless radio rows, Wi-Fi list style)
    // ------------------------------------------------------------------------
    for (size_t i = 0; i < kKeepAwakeModes.size(); ++i) {
        const auto& spec = kKeepAwakeModes[i];
        const RectF row_rc = GetModeRowRectLocal(i);
        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const HitZone zone = static_cast<HitZone>(static_cast<uint8_t>(HitZone::ModeRow0) + i);
        const bool is_active = IsModeRowActive(i);
        const bool is_hov = (hovered_zone_ == zone);
        const bool is_prs = (pressed_zone_ == zone);

        qs_style::PaintFramelessRowBackground(
            ctx.dc, ctx.brushes, row_rc, is_active, is_hov, is_prs, op, 6.0f);
        if (is_active) {
            qs_style::PaintRowAccentIndicator(ctx.dc, ctx.brushes, row_rc, op);
        }
        if (IsKbFocusRingVisible() && kb_focus_zone_ == zone) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
        }

        // Row leading glyph
        const RectF glyph_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top, 22.0f, row_rc.Height());
        ID2D1SolidColorBrush* glyph_br = (is_active && accent_brush != nullptr) ? accent_brush : text_secondary;
        if (glyph_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, spec.glyph, glyph_rc, glyph_br, 15.0f);
        }

        // Trailing CheckMark on active row
        float right_limit = row_rc.right - 12.0f;
        if (is_active && accent_brush != nullptr) {
            const RectF check_rc = RectF::FromXYWH(row_rc.right - 32.0f, row_rc.top, 22.0f, row_rc.Height());
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, check_rc, accent_brush, 14.0f);
            right_limit = check_rc.left - 6.0f;
        }

        // Optional live remaining badge on active Interval row
        if (is_active && spec.mode == KeepAwakeMode::Interval && snapshot_.IsActive()) {
            std::wstring rem_text;
            if (snapshot_.remaining_minutes == 0) {
                rem_text = is_en ? L"<1 min left" : ZhUiStr(L"剩余 <1 分钟");
            } else {
                rem_text = is_en
                    ? std::format(L"{} min left", snapshot_.remaining_minutes)
                    : ZhUiStr(std::format(L"剩余 {} 分钟", snapshot_.remaining_minutes));
            }

            float badge_w = is_en ? 72.0f : 78.0f;
            auto rem_layout = ctx.brushes->GetOrCreateTextLayout(
                rem_text,
                TextFormatRole::Caption,
                120.0f,
                20.0f,
                false);
            if (rem_layout) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(rem_layout->GetMetrics(&tm))) {
                    badge_w = std::clamp(tm.widthIncludingTrailingWhitespace + 14.0f, 52.0f, 116.0f);
                }
            }

            const RectF badge_rc = RectF::FromXYWH(
                right_limit - badge_w,
                row_rc.top + (row_rc.Height() - 20.0f) * 0.5f,
                badge_w,
                20.0f);
            const ColorRgba badge_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                .WithAlpha((is_dark_theme ? 0.24f : 0.16f) * op);
            if (auto* bb = ctx.brushes->GetOrCreateSolidBrush(badge_col)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom),
                        10.0f,
                        10.0f),
                    bb);
            }
            if (accent_brush != nullptr) {
                if (auto bl = ctx.brushes->CreateTextLayout(
                        rem_text,
                        TextFormatRole::Caption,
                        badge_rc.Width(),
                        badge_rc.Height(),
                        true)) {
                    bl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(badge_rc.left, badge_rc.top), bl.Get(), accent_brush);
                }
            }
            right_limit = badge_rc.left - 8.0f;
        }

        // Row label (regular Body weight even when active)
        const float label_x = glyph_rc.right + 8.0f;
        const float label_w = (std::max)(40.0f, right_limit - label_x);
        if (text_primary != nullptr) {
            if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                    TrZhEnC(spec.label_zh, spec.label_en),
                    TextFormatRole::Body,
                    label_w,
                    row_rc.Height(),
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(label_x, row_rc.top), ll.Get(), text_primary);
            }
        }
    }

    // ------------------------------------------------------------------------
    // 3. Keep Screen On Row (Divider + Monochrome Icon + Label + Pill Toggle)
    // ------------------------------------------------------------------------
    const RectF screen_rc = GetScreenToggleRowRectLocal();
    if (divider_brush != nullptr) {
        const float sep_y = LayoutEngine::SnapDipToPixel(screen_rc.top - kSectionGapDip, ctx.dpi);
        if (sep_y >= vp.top - 2.0f && sep_y <= vp.bottom + 2.0f) {
            ctx.dc->DrawLine(
                D2D1::Point2F(screen_rc.left + 6.0f, sep_y),
                D2D1::Point2F(screen_rc.right - 6.0f, sep_y),
                divider_brush,
                1.0f);
        }
    }

    if (screen_rc.bottom >= vp.top - 2.0f && screen_rc.top <= vp.bottom + 2.0f) {
        const RectF icon_rc = RectF::FromXYWH(
            screen_rc.left + 12.0f,
            screen_rc.top,
            22.0f,
            screen_rc.Height());
        if (text_secondary != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::SecondScreen, icon_rc, text_secondary, 15.0f);
        }

        const RectF sw_rc = GetScreenToggleSwitchRectLocal();
        const bool sw_hov = (hovered_zone_ == HitZone::KeepScreenOnSwitch);
        const bool sw_prs = (pressed_zone_ == HitZone::KeepScreenOnSwitch);
        qs_style::DrawToggleSwitch(
            ctx.dc, ctx.brushes, sw_rc, snapshot_.keep_screen_on, true, is_dark_theme, sw_hov, sw_prs, op);
        if (IsKbFocusRingVisible() && kb_focus_zone_ == HitZone::KeepScreenOnSwitch) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, screen_rc, 6.0f, op);
        }

        const float text_x = icon_rc.right + 8.0f;
        const float text_w = (std::max)(40.0f, sw_rc.left - 10.0f - text_x);
        if (text_primary != nullptr) {
            if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                    TrZhEnC(L"保持屏幕常亮", L"Keep screen on"),
                    TextFormatRole::Body,
                    text_w,
                    screen_rc.Height(),
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, screen_rc.top), tl.Get(), text_primary);
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

CursorType KeepAwakeSubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    return (HitTestLocal(local_pos_dip) != HitZone::None)
        ? CursorType::Hand
        : Widget::GetCursorAt(local_pos_dip);
}

void KeepAwakeSubView::OnMouseMove(MouseEvent& event) {
    const HitZone hit = HitTestLocal(event.local_pos_dip);
    if (hit != hovered_zone_) {
        hovered_zone_ = hit;
        Invalidate();
    }
}

void KeepAwakeSubView::OnMouseLeave(MouseEvent& /*event*/) {
    if (hovered_zone_ != HitZone::None) {
        hovered_zone_ = HitZone::None;
        Invalidate();
    }
}

void KeepAwakeSubView::OnMouseDown(MouseEvent& event) {
    if (event.button != MouseButton::Left) {
        return;
    }
    const HitZone hit = HitTestLocal(event.local_pos_dip);
    if (hit != HitZone::None) {
        pressed_zone_ = hit;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void KeepAwakeSubView::OnMouseUp(MouseEvent& event) {
    if (event.button != MouseButton::Left || pressed_zone_ == HitZone::None) {
        return;
    }
    const HitZone armed = pressed_zone_;
    pressed_zone_ = HitZone::None;
    ReleaseMouseCapture();

    const HitZone released = HitTestLocal(event.local_pos_dip);
    hovered_zone_ = released;

    if (released == armed) {
        if (armed == HitZone::HeaderToggleSwitch) {
            ToggleMaster();
        } else if (armed == HitZone::KeepScreenOnSwitch) {
            ToggleKeepScreenOn();
        } else {
            const size_t idx = static_cast<size_t>(
                static_cast<uint8_t>(armed) - static_cast<uint8_t>(HitZone::ModeRow0));
            ApplyModeRow(idx);
        }
    } else {
        Invalidate();
    }
    event.handled = true;
}

void KeepAwakeSubView::OnMouseCaptureLost() {
    if (pressed_zone_ != HitZone::None) {
        pressed_zone_ = HitZone::None;
        Invalidate();
    }
}

void KeepAwakeSubView::OnMouseWheel(MouseEvent& event) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            18.0f, GetBodyViewportRectLocal().Height());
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

void KeepAwakeSubView::OnSubViewHidden() {
    hovered_zone_ = HitZone::None;
    pressed_zone_ = HitZone::None;
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
}

void KeepAwakeSubView::OnFocusGained() {
    if (kb_focus_zone_ == HitZone::None) {
        kb_focus_zone_ = HitZone::HeaderToggleSwitch;
    }
    Invalidate();
}

void KeepAwakeSubView::OnFocusLost() {
    Invalidate();
}

bool KeepAwakeSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void KeepAwakeSubView::ScrollZoneIntoView(HitZone zone) {
    if (zone == HitZone::None || zone == HitZone::HeaderToggleSwitch) {
        return;
    }
    const RectF vp = GetBodyViewportRectLocal();
    const RectF rc = (zone == HitZone::KeepScreenOnSwitch)
        ? GetScreenToggleRowRectLocal()
        : GetModeRowRectLocal(static_cast<size_t>(
              static_cast<uint8_t>(zone) - static_cast<uint8_t>(HitZone::ModeRow0)));
    if (rc.bottom > vp.bottom) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ + (rc.bottom - vp.bottom), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    } else if (rc.top < vp.top) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - rc.top), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
}

void KeepAwakeSubView::FocusZone(HitZone zone, bool from_kb) {
    if (zone == HitZone::None) {
        return;
    }
    kb_focus_zone_ = zone;
    ScrollZoneIntoView(zone);
    RequestFocus(from_kb);
    Invalidate();
}

void KeepAwakeSubView::OnKeyDown(KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool back_usable = (back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled());
    static constexpr std::array<HitZone, 6> kNavOrder = {
        HitZone::HeaderToggleSwitch,
        HitZone::ModeRow0,
        HitZone::ModeRow1,
        HitZone::ModeRow2,
        HitZone::ModeRow3,
        HitZone::KeepScreenOnSwitch,
    };

    if (event.virtual_key == VK_TAB) {
        struct Stop {
            Widget* widget{nullptr};
            HitZone zone{HitZone::None};
        };
        std::vector<Stop> stops;
        if (back_usable) stops.push_back({back_btn_.get()});
        stops.push_back({nullptr, HitZone::HeaderToggleSwitch});
        HitZone mode_zone = HitZone::ModeRow0;
        if (static_cast<uint8_t>(kb_focus_zone_) >= static_cast<uint8_t>(HitZone::ModeRow0)) {
            mode_zone = kb_focus_zone_;
        } else if (const auto active_row = GetActiveModeRowIndex(); active_row.has_value()) {
            mode_zone = static_cast<HitZone>(static_cast<uint8_t>(HitZone::ModeRow0) + *active_row);
        }
        stops.push_back({nullptr, mode_zone});
        stops.push_back({nullptr, HitZone::KeepScreenOnSwitch});

        const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
        size_t next_pos = forward ? 0 : (stops.size() - 1);
        for (size_t i = 0; i < stops.size(); ++i) {
            const bool match = (stops[i].widget != nullptr)
                ? (cur_focus == stops[i].widget)
                : (cur_focus == this &&
                   ((stops[i].zone == kb_focus_zone_) ||
                    (static_cast<uint8_t>(stops[i].zone) >= static_cast<uint8_t>(HitZone::ModeRow0) &&
                     static_cast<uint8_t>(kb_focus_zone_) >= static_cast<uint8_t>(HitZone::ModeRow0))));
            if (match) {
                next_pos = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                break;
            }
        }
        if (stops[next_pos].widget != nullptr) {
            stops[next_pos].widget->RequestFocus(true);
        } else {
            FocusZone(stops[next_pos].zone, true);
        }
        event.handled = true;
        return;
    }

    if (cur_focus == back_btn_.get()) {
        if (event.virtual_key == VK_RIGHT) {
            FocusZone(HitZone::HeaderToggleSwitch, true);
        } else if (event.virtual_key == VK_DOWN) {
            FocusZone(HitZone::ModeRow0, true);
        }
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
            event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
        if (kb_focus_zone_ == HitZone::HeaderToggleSwitch && event.virtual_key == VK_LEFT && back_usable) {
            back_btn_->RequestFocus(true);
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
        const bool was_kb = (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
        if (event.virtual_key == VK_HOME) {
            FocusZone(kNavOrder.front(), true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_END) {
            FocusZone(kNavOrder.back(), true);
            event.handled = true;
            return;
        }
        size_t cur = 0;
        bool found = false;
        for (size_t i = 0; i < kNavOrder.size(); ++i) {
            if (kb_focus_zone_ == kNavOrder[i]) {
                cur = i;
                found = true;
                break;
            }
        }
        if (!was_kb || !found) {
            FocusZone((event.virtual_key == VK_UP) ? kNavOrder.back() : kNavOrder.front(), true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP && cur == 0 && back_usable) {
            back_btn_->RequestFocus(true);
            event.handled = true;
            return;
        }
        const size_t next = (event.virtual_key == VK_UP)
            ? ((cur + kNavOrder.size() - 1u) % kNavOrder.size())
            : ((cur + 1u) % kNavOrder.size());
        FocusZone(kNavOrder[next], true);
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        if (kb_focus_zone_ == HitZone::HeaderToggleSwitch) {
            ToggleMaster();
        } else if (kb_focus_zone_ == HitZone::KeepScreenOnSwitch) {
            ToggleKeepScreenOn();
        } else if (static_cast<uint8_t>(kb_focus_zone_) >= static_cast<uint8_t>(HitZone::ModeRow0)) {
            const size_t idx = static_cast<size_t>(
                static_cast<uint8_t>(kb_focus_zone_) - static_cast<uint8_t>(HitZone::ModeRow0));
            ApplyModeRow(idx);
        }
        event.handled = true;
    }
}

} // namespace liteshell::modules
