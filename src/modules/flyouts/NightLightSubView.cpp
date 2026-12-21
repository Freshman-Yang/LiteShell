#include "os/pch.h"
#include "NightLightSubView.h"
#include "QuickSettingsStyle.h"

namespace liteshell::modules {

namespace {

struct NightLightPresetSpec {
    int32_t strength_percent;
    const wchar_t* label_zh;
    const wchar_t* label_en;
};

constexpr std::array<NightLightPresetSpec, 3> kNightLightPresets = {{
    {35, L"柔和", L"Mild"},
    {55, L"舒适", L"Warm"},
    {85, L"深暖", L"Deep"},
}};

constexpr float kWheelItemHeightDip = 28.0f;
constexpr float kToggleHitPadDip = 6.0f;

[[nodiscard]] constexpr RectF ExpandToggleHitRect(const RectF& rc) noexcept {
    return RectF{
        rc.left - kToggleHitPadDip,
        rc.top - kToggleHitPadDip,
        rc.right + kToggleHitPadDip,
        rc.bottom + kToggleHitPadDip};
}

[[nodiscard]] constexpr int32_t NormalizeHour(int32_t h) noexcept {
    return ((h % 24) + 24) % 24;
}

} // namespace

NightLightSubView::NightLightSubView() {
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

    strength_slider_ = std::make_shared<SliderControl>(0.0f, 100.0f, 55.0f);
    strength_slider_->SetVisualStyle(ui::SliderVisualStyle::Capsule);
    strength_slider_->SetCapsuleSurfaceElevated(false);
    strength_slider_->SetLeadingIcon(FluentIconGlyph::NightLight, false);
    strength_slider_->SetWheelStep(5.0f);
    strength_slider_->SetShowInlineValueText(true);
    strength_slider_->SetInlineValueOnlyOnInteract(true);
    strength_slider_->SetOnValueChanged([this](SliderControl*, float value, bool from_user_input) {
        if (!from_user_input) {
            return;
        }
        const int32_t pct = std::clamp(static_cast<int32_t>(std::lround(value)), 0, 100);
        const bool was_enabled = snapshot_.enabled;
        snapshot_.strength_percent = pct;
        snapshot_.temperature_kelvin = NightLightService::StrengthPercentToKelvin(pct);
        if (!was_enabled) {
            snapshot_.enabled = true;
        }
        if (ctx_.nightLightService != nullptr) {
            ctx_.nightLightService->SetStrengthPercent(pct);
            if (!was_enabled) {
                ctx_.nightLightService->SetEnabled(true, false);
            }
        }
        Invalidate();
    });

    AddChild(back_btn_);
    AddChild(strength_slider_);
}

void NightLightSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.nightLightService != nullptr) {
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    }
}

void NightLightSubView::SetSliderStyle(ui::SliderVisualStyle style) {
    slider_style_ = style;
    if (strength_slider_) {
        const bool is_standard = (style == ui::SliderVisualStyle::Standard);
        strength_slider_->SetVisualStyle(style);
        strength_slider_->SetCapsuleSurfaceElevated(false);
        strength_slider_->SetShowInlineValueText(!is_standard);
        strength_slider_->SetInlineValueOnlyOnInteract(true);
        strength_slider_->SetShowValueBubble(is_standard);
    }
    Invalidate();
}

void NightLightSubView::OnSubViewShown() {
    CloseSchedulePicker();
    hovered_zone_ = HitZone::None;
    if (pressed_zone_ != HitZone::None) {
        pressed_zone_ = HitZone::None;
        ReleaseMouseCapture();
    }
    if (ctx_.nightLightService != nullptr) {
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    } else {
        Invalidate();
    }
}

void NightLightSubView::OnSubViewHidden() {
    CloseSchedulePicker();
    hovered_zone_ = HitZone::None;
    if (pressed_zone_ != HitZone::None) {
        pressed_zone_ = HitZone::None;
        ReleaseMouseCapture();
    }
}

void NightLightSubView::OnNightLightStateChanged(const NightLightSnapshot& snapshot) {
    snapshot_ = snapshot;
    if (strength_slider_ && !strength_slider_->IsDraggingThumb()) {
        strength_slider_->SetValue(
            static_cast<float>(std::clamp(snapshot_.strength_percent, 0, 100)),
            false,
            false);
    }
    Invalidate();
}

RectF NightLightSubView::GetHeaderToggleSwitchRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    constexpr float kW = qs_style::kSwitchWidthDip;
    constexpr float kH = qs_style::kSwitchHeightDip;
    return RectF::FromXYWH(
        local.Width() - kHorizontalPaddingDip - kW,
        (kHeaderHeightDip - kH) * 0.5f,
        kW,
        kH);
}

RectF NightLightSubView::GetSliderCardRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float w = (std::max)(80.0f, local.Width() - kHorizontalPaddingDip * 2.0f);
    return RectF::FromXYWH(
        kHorizontalPaddingDip,
        kHeaderHeightDip + kSectionGapDip,
        w,
        kSliderCardHeightDip);
}

RectF NightLightSubView::GetPresetPillRectLocal(size_t index) const noexcept {
    if (index >= kNightLightPresets.size()) {
        return {};
    }
    const RectF slider_card = GetSliderCardRectLocal();
    const float top = slider_card.bottom + kSectionGapDip;
    const float total_gap = kPresetPillGapDip * static_cast<float>(kNightLightPresets.size() - 1);
    const float pill_w = (std::max)(
        40.0f,
        (slider_card.Width() - total_gap) / static_cast<float>(kNightLightPresets.size()));
    const float left = slider_card.left + static_cast<float>(index) * (pill_w + kPresetPillGapDip);
    return RectF::FromXYWH(left, top, pill_w, kPresetPillHeightDip);
}

RectF NightLightSubView::GetScheduleRowRectLocal() const noexcept {
    const RectF slider_card = GetSliderCardRectLocal();
    const RectF preset_rc = GetPresetPillRectLocal(0);
    return RectF::FromXYWH(
        slider_card.left,
        preset_rc.bottom + 20.0f,
        slider_card.Width(),
        kScheduleRowHeightDip);
}

RectF NightLightSubView::GetScheduleToggleSwitchRectLocal() const noexcept {
    const RectF row_rc = GetScheduleRowRectLocal();
    constexpr float kW = qs_style::kSwitchWidthDip;
    constexpr float kH = qs_style::kSwitchHeightDip;
    return RectF::FromXYWH(
        row_rc.right - kW,
        row_rc.top + (row_rc.Height() - kH) * 0.5f,
        kW,
        kH);
}

RectF NightLightSubView::GetScheduleTimeButtonRectLocal() const noexcept {
    const RectF row_rc = GetScheduleRowRectLocal();
    const RectF sw_rc = GetScheduleToggleSwitchRectLocal();
    constexpr float kBtnW = 122.0f;
    constexpr float kBtnH = 30.0f;
    return RectF::FromXYWH(
        sw_rc.left - 12.0f - kBtnW,
        row_rc.top + (row_rc.Height() - kBtnH) * 0.5f,
        kBtnW,
        kBtnH);
}

NightLightSubView::PickerLayout NightLightSubView::ComputePickerLayout(const RectF& local) const noexcept {
    PickerLayout out{};
    const float card_w = (std::min)(304.0f, (std::max)(268.0f, local.Width() - 32.0f));
    const float card_h = 286.0f;
    out.card_rc = RectF::FromXYWH(
        std::round((local.Width() - card_w) * 0.5f),
        std::round((local.Height() - card_h) * 0.5f),
        card_w,
        card_h);

    const float pad_x = 20.0f;
    const float ix = out.card_rc.left + pad_x;
    const float ir = out.card_rc.right - pad_x;
    const float iw = (std::max)(120.0f, ir - ix);

    out.title_rc = RectF::FromXYWH(ix, out.card_rc.top + 14.0f, iw, 24.0f);

    const float dash_w = 20.0f;
    const float col_w = std::floor((iw - dash_w) * 0.5f);
    const float col0_x = ix;
    const float col1_x = ix + col_w + dash_w;

    out.col_label_rects[0] = RectF::FromXYWH(col0_x, out.card_rc.top + 44.0f, col_w, 16.0f);
    out.col_label_rects[1] = RectF::FromXYWH(col1_x, out.card_rc.top + 44.0f, col_w, 16.0f);

    const float wheel_y = out.card_rc.top + 64.0f;
    const float wheel_h = kWheelItemHeightDip * 5.0f;
    out.wheel_rects[0] = RectF::FromXYWH(col0_x, wheel_y, col_w, wheel_h);
    out.wheel_rects[1] = RectF::FromXYWH(col1_x, wheel_y, col_w, wheel_h);
    out.dash_rc = RectF::FromXYWH(col0_x + col_w, wheel_y, dash_w, wheel_h);

    out.status_rc = RectF::FromXYWH(ix, wheel_y + wheel_h + 8.0f, iw, 18.0f);

    const float btn_h = 32.0f;
    const float btn_y = out.card_rc.bottom - 16.0f - btn_h;
    const float confirm_w = 92.0f;
    const float cancel_w = 80.0f;
    out.confirm_btn_rc = RectF::FromXYWH(ir - confirm_w, btn_y, confirm_w, btn_h);
    out.cancel_btn_rc = RectF::FromXYWH(out.confirm_btn_rc.left - 10.0f - cancel_w, btn_y, cancel_w, btn_h);
    return out;
}

int32_t NightLightSubView::GetPickerSpan() const noexcept {
    return (NormalizeHour(picker_end_hour_) - NormalizeHour(picker_start_hour_) + 24) % 24;
}

bool NightLightSubView::IsPickerSpanValid() const noexcept {
    return GetPickerSpan() >= 1;
}

void NightLightSubView::StepPickerHour(int col, int delta) noexcept {
    if (col == 0) {
        picker_start_hour_ = NormalizeHour(picker_start_hour_ + delta);
    } else {
        picker_end_hour_ = NormalizeHour(picker_end_hour_ + delta);
    }
}

NightLightSubView::HitZone NightLightSubView::HitTestLocal(PointF local_pt) const noexcept {
    if (picker_open_) {
        const PickerLayout pl = ComputePickerLayout(GetLocalBounds());
        if (pl.cancel_btn_rc.Contains(local_pt)) {
            return HitZone::PickerCancelBtn;
        }
        if (pl.confirm_btn_rc.Contains(local_pt)) {
            return IsPickerSpanValid() ? HitZone::PickerConfirmBtn : HitZone::None;
        }
        if (pl.wheel_rects[0].Contains(local_pt)) {
            return HitZone::PickerWheel0;
        }
        if (pl.wheel_rects[1].Contains(local_pt)) {
            return HitZone::PickerWheel1;
        }
        if (!pl.card_rc.Contains(local_pt)) {
            return HitZone::PickerBackdrop;
        }
        return HitZone::None;
    }

    if (ExpandToggleHitRect(GetHeaderToggleSwitchRectLocal()).Contains(local_pt)) {
        return HitZone::HeaderToggleSwitch;
    }
    for (size_t i = 0; i < kNightLightPresets.size(); ++i) {
        if (GetPresetPillRectLocal(i).Contains(local_pt)) {
            return static_cast<HitZone>(static_cast<uint8_t>(HitZone::Preset0) + i);
        }
    }
    if (snapshot_.schedule_enabled && GetScheduleTimeButtonRectLocal().Contains(local_pt)) {
        return HitZone::ScheduleTimeButton;
    }
    if (ExpandToggleHitRect(GetScheduleToggleSwitchRectLocal()).Contains(local_pt)) {
        return HitZone::ScheduleToggleSwitch;
    }
    return HitZone::None;
}

void NightLightSubView::ApplyToggle() {
    if (ctx_.nightLightService != nullptr) {
        ctx_.nightLightService->ToggleEnabled(true);
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    } else {
        snapshot_.enabled = !snapshot_.enabled;
        Invalidate();
    }
}

void NightLightSubView::ApplyPreset(size_t index) {
    if (index >= kNightLightPresets.size()) {
        return;
    }
    const int32_t preset_strength = kNightLightPresets[index].strength_percent;
    snapshot_.strength_percent = preset_strength;
    snapshot_.temperature_kelvin = NightLightService::StrengthPercentToKelvin(preset_strength);
    snapshot_.enabled = true;

    if (strength_slider_) {
        strength_slider_->SetValue(static_cast<float>(preset_strength), false, false);
    }

    if (ctx_.nightLightService != nullptr) {
        ctx_.nightLightService->SetStrengthPercent(preset_strength);
        ctx_.nightLightService->SetEnabled(true, true);
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    } else {
        Invalidate();
    }
}

void NightLightSubView::ToggleSchedule() {
    const bool next_enabled = !snapshot_.schedule_enabled;
    if (ctx_.nightLightService != nullptr) {
        ctx_.nightLightService->SetScheduleEnabled(next_enabled);
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    } else {
        snapshot_.schedule_enabled = next_enabled;
        Invalidate();
    }
}

void NightLightSubView::OpenSchedulePicker() {
    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
    picker_start_hour_ = NormalizeHour(snapshot_.schedule_start_hour);
    picker_end_hour_ = NormalizeHour(snapshot_.schedule_end_hour);
    picker_focused_col_ = 0;
    picker_kb_focus_zone_ = HitZone::PickerWheel0;
    picker_dragging_col_ = -1;
    picker_drag_moved_ = false;
    picker_start_drag_offset_dip_ = 0.0f;
    picker_end_drag_offset_dip_ = 0.0f;
    picker_wheel_accum_ = 0.0f;
    hovered_zone_ = HitZone::None;
    pressed_zone_ = HitZone::None;
    picker_open_ = true;
    RequestFocus(preserve_kb);
    Invalidate();
}

void NightLightSubView::CloseSchedulePicker() {
    if (!picker_open_ && picker_dragging_col_ < 0) {
        return;
    }
    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
    if (picker_dragging_col_ >= 0 || pressed_zone_ != HitZone::None) {
        ReleaseMouseCapture();
    }
    picker_open_ = false;
    picker_dragging_col_ = -1;
    picker_drag_moved_ = false;
    picker_start_drag_offset_dip_ = 0.0f;
    picker_end_drag_offset_dip_ = 0.0f;
    picker_wheel_accum_ = 0.0f;
    hovered_zone_ = HitZone::None;
    pressed_zone_ = HitZone::None;
    if (snapshot_.schedule_enabled) {
        kb_focus_zone_ = HitZone::ScheduleTimeButton;
    }
    if (IsEffectivelyVisible()) {
        RequestFocus(preserve_kb);
    }
    Invalidate();
}

void NightLightSubView::CommitSchedulePicker() {
    if (!IsPickerSpanValid()) {
        return;
    }
    const int32_t s = picker_start_hour_;
    const int32_t e = picker_end_hour_;
    CloseSchedulePicker();
    if (ctx_.nightLightService != nullptr) {
        ctx_.nightLightService->SetScheduleHours(s, e);
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    } else {
        snapshot_.schedule_start_hour = s;
        snapshot_.schedule_end_hour = e;
        Invalidate();
    }
}

SizeF NightLightSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 408.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void NightLightSubView::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);

    if (back_btn_) {
        back_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }

    if (strength_slider_) {
        const RectF card_rc = GetSliderCardRectLocal();
        constexpr float kCardPadX = 2.0f;
        const float slider_w = (std::max)(80.0f, card_rc.Width() - kCardPadX * 2.0f);
        strength_slider_->Arrange(RectF::FromXYWH(
            card_rc.left + kCardPadX,
            card_rc.top + 38.0f,
            slider_w,
            SliderControl::kCapsuleHeightDip));
    }
}

Widget* NightLightSubView::HitTest(PointF window_pos_dip) {
    if (picker_open_) {
        if (!IsVisible() || GetOpacity() <= 0.0f) {
            return nullptr;
        }
        const PointF local_pt = WindowToLocal(window_pos_dip);
        return ContainsLocalPoint(local_pt) ? this : nullptr;
    }
    return Widget::HitTest(window_pos_dip);
}

void NightLightSubView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    const float op = ctx.accumulated_opacity;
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

    auto bento_card_color = [&](bool hovered, bool pressed) noexcept -> ColorRgba {
        return qs_style::ResolveCardFill(is_dark_theme, hovered, pressed, op);
    };

    ID2D1SolidColorBrush* text_primary = mod_brush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* text_secondary = mod_brush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::AccentTextFill);
    ID2D1SolidColorBrush* accent_text_brush = mod_brush(ThemeBrushRole::AccentText);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // ------------------------------------------------------------------------
    // 1. Header: Back button (child) + Title + Master Pill Toggle + 1px Divider
    // ------------------------------------------------------------------------
    const RectF header_sw_rc = GetHeaderToggleSwitchRectLocal();
    const bool header_sw_hov = !picker_open_ && (hovered_zone_ == HitZone::HeaderToggleSwitch);
    const bool header_sw_prs = !picker_open_ && (pressed_zone_ == HitZone::HeaderToggleSwitch);

    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"夜间模式", L"Night light"),
                TextFormatRole::Body,
                (std::max)(80.0f, header_sw_rc.left - 10.0f - title_x),
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, header_sw_rc, snapshot_.enabled, true, is_dark_theme, header_sw_hov, header_sw_prs, op);
    if (!picker_open_ && IsKbFocusRingVisible() && kb_focus_zone_ == HitZone::HeaderToggleSwitch) {
        qs_style::DrawKeyboardFocusRing(
            ctx.dc, ctx.brushes, header_sw_rc.Inflate(3.0f, 3.0f), header_sw_rc.Height() * 0.5f + 3.0f, op);
    }

    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }

    const int32_t display_kelvin = (snapshot_.temperature_kelvin > 0)
        ? snapshot_.temperature_kelvin
        : NightLightService::StrengthPercentToKelvin(snapshot_.strength_percent);

    // ------------------------------------------------------------------------
    // 2. Strength Slider Section (Frameless + Child SliderControl)
    // ------------------------------------------------------------------------
    const RectF slider_card = GetSliderCardRectLocal();

    constexpr float kCardPadX = 2.0f;
    const float cap_y = slider_card.top + 10.0f;
    const float cap_h = 20.0f;
    const float kelvin_badge_w = 52.0f;
    const float cap_w = (std::max)(40.0f, slider_card.Width() - kCardPadX * 2.0f - kelvin_badge_w - 8.0f);

    if (text_secondary != nullptr) {
        if (auto cl = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"色温强度", L"Warmth strength"),
                TextFormatRole::Caption,
                cap_w,
                cap_h,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(slider_card.left + kCardPadX, cap_y), cl.Get(), text_secondary);
        }
    }

    // Right-aligned Kelvin badge pill
    const RectF k_badge_rc = RectF::FromXYWH(
        slider_card.right - kCardPadX - kelvin_badge_w,
        cap_y,
        kelvin_badge_w,
        cap_h);
    const ColorRgba k_pill_bg = snapshot_.enabled
        ? ctx.brushes->GetBrushColor(ThemeBrushRole::Accent).WithAlpha((is_dark_theme ? 0.22f : 0.14f) * op)
        : (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, 0.08f * op}
                         : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f * op});
    if (auto* kp_br = ctx.brushes->GetOrCreateSolidBrush(k_pill_bg)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(k_badge_rc.left, k_badge_rc.top, k_badge_rc.right, k_badge_rc.bottom),
                10.0f,
                10.0f),
            kp_br);
    }
    const std::wstring kelvin_str = std::format(L"{}K", display_kelvin);
    ID2D1SolidColorBrush* k_txt_br = snapshot_.enabled ? accent_brush : text_secondary;
    if (k_txt_br != nullptr) {
        if (auto kl = ctx.brushes->CreateTextLayout(
                kelvin_str,
                TextFormatRole::Caption,
                k_badge_rc.Width(),
                k_badge_rc.Height(),
                false)) {
            kl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(D2D1::Point2F(k_badge_rc.left, k_badge_rc.top), kl.Get(), k_txt_br);
        }
    }

    // ------------------------------------------------------------------------
    // 4. Quick Preset Pills Row (3 equal-width 34 DIP Bento pills, Fill-only)
    // ------------------------------------------------------------------------
    for (size_t i = 0; i < kNightLightPresets.size(); ++i) {
        const auto& preset = kNightLightPresets[i];
        const RectF pill_rc = GetPresetPillRectLocal(i);
        const HitZone zone = static_cast<HitZone>(static_cast<uint8_t>(HitZone::Preset0) + i);
        const bool is_hov = !picker_open_ && (hovered_zone_ == zone);
        const bool is_prs = !picker_open_ && (pressed_zone_ == zone);
        const bool matches_strength = (std::abs(snapshot_.strength_percent - preset.strength_percent) <= 2);
        const bool is_selected = snapshot_.enabled && matches_strength;

        ColorRgba pill_bg{};
        if (is_selected) {
            pill_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
            if (is_prs) {
                pill_bg = LerpColor(pill_bg, ColorRgba{0.0f, 0.0f, 0.0f, 1.0f}, 0.14f);
            } else if (is_hov) {
                pill_bg = LerpColor(pill_bg, ColorRgba{1.0f, 1.0f, 1.0f, 1.0f}, 0.10f);
            }
            pill_bg.a *= op;
        } else if (matches_strength) {
            const float tint_a = is_prs ? 0.12f : (is_hov ? 0.22f : 0.16f);
            pill_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(tint_a * op);
        } else {
            pill_bg = bento_card_color(is_hov, is_prs);
        }

        if (auto* pb = ctx.brushes->GetOrCreateSolidBrush(pill_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                    kPresetRadiusDip,
                    kPresetRadiusDip),
                pb);
        }
        if (!picker_open_ && IsKbFocusRingVisible() && kb_focus_zone_ == zone) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, pill_rc, kPresetRadiusDip, op);
        }

        ID2D1SolidColorBrush* pill_fg = is_selected
            ? accent_text_brush
            : (matches_strength ? accent_brush : text_primary);
        if (pill_fg != nullptr) {
            if (auto pl = ctx.brushes->CreateTextLayout(
                    TrZhEnC(preset.label_zh, preset.label_en),
                    TextFormatRole::Body,
                    pill_rc.Width() - 8.0f,
                    pill_rc.Height(),
                    true)) {
                pl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(pill_rc.left + 4.0f, pill_rc.top),
                    pl.Get(),
                    pill_fg);
            }
        }
    }

    // ------------------------------------------------------------------------
    // 4. Schedule Row (Divider + Monochrome Icon + Label + Inline Time Pill + Switch)
    // ------------------------------------------------------------------------
    const RectF sched_rc = GetScheduleRowRectLocal();
    if (divider_brush != nullptr) {
        const float sep_y = LayoutEngine::SnapDipToPixel(sched_rc.top - 10.0f, ctx.dpi);
        ctx.dc->DrawLine(
            D2D1::Point2F(sched_rc.left + 4.0f, sep_y),
            D2D1::Point2F(sched_rc.right - 4.0f, sep_y),
            divider_brush,
            1.0f);
    }

    const RectF sched_icon_rc = RectF::FromXYWH(
        sched_rc.left + 2.0f,
        sched_rc.top,
        20.0f,
        sched_rc.Height());
    if (text_secondary != nullptr) {
        ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Clock, sched_icon_rc, text_secondary, 15.0f);
    }

    const RectF sched_sw_rc = GetScheduleToggleSwitchRectLocal();
    const bool sched_sw_hov = !picker_open_ && (hovered_zone_ == HitZone::ScheduleToggleSwitch);
    const bool sched_sw_prs = !picker_open_ && (pressed_zone_ == HitZone::ScheduleToggleSwitch);
    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, sched_sw_rc, snapshot_.schedule_enabled, true, is_dark_theme, sched_sw_hov, sched_sw_prs, op);
    if (!picker_open_ && IsKbFocusRingVisible() && kb_focus_zone_ == HitZone::ScheduleToggleSwitch) {
        qs_style::DrawKeyboardFocusRing(
            ctx.dc, ctx.brushes, sched_sw_rc.Inflate(3.0f, 3.0f), sched_sw_rc.Height() * 0.5f + 3.0f, op);
    }

    float sched_text_right = sched_sw_rc.left - 10.0f;
    if (snapshot_.schedule_enabled) {
        const RectF time_btn_rc = GetScheduleTimeButtonRectLocal();
        sched_text_right = time_btn_rc.left - 8.0f;
        const bool time_hov = !picker_open_ && (hovered_zone_ == HitZone::ScheduleTimeButton);
        const bool time_prs = !picker_open_ && (pressed_zone_ == HitZone::ScheduleTimeButton);

        const ColorRgba time_bg = bento_card_color(time_hov, time_prs);
        if (auto* tb_br = ctx.brushes->GetOrCreateSolidBrush(time_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(time_btn_rc.left, time_btn_rc.top, time_btn_rc.right, time_btn_rc.bottom),
                    8.0f,
                    8.0f),
                tb_br);
        }
        if (!picker_open_ && IsKbFocusRingVisible() && kb_focus_zone_ == HitZone::ScheduleTimeButton) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, time_btn_rc, 8.0f, op);
        }

        const int32_t s = NormalizeHour(snapshot_.schedule_start_hour);
        const int32_t e = NormalizeHour(snapshot_.schedule_end_hour);
        const std::wstring range_text = std::format(L"{:02d}:00 – {:02d}:00", s, e);

        constexpr float kChevAreaW = 18.0f;
        if (text_primary != nullptr) {
            if (auto rl = ctx.brushes->CreateTextLayout(
                    range_text,
                    TextFormatRole::Caption,
                    (std::max)(40.0f, time_btn_rc.Width() - kChevAreaW - 6.0f),
                    time_btn_rc.Height(),
                    true)) {
                rl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(time_btn_rc.left + 6.0f, time_btn_rc.top),
                    rl.Get(),
                    text_primary);
            }
        }
        if (text_secondary != nullptr) {
            const RectF chev_rc = RectF::FromXYWH(
                time_btn_rc.right - kChevAreaW - 2.0f,
                time_btn_rc.top,
                kChevAreaW,
                time_btn_rc.Height());
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::ChevronDown, chev_rc, text_secondary, 9.5f);
        }
    }

    const float sched_text_x = sched_icon_rc.right + 8.0f;
    const float sched_text_w = (std::max)(40.0f, sched_text_right - sched_text_x);
    if (text_primary != nullptr) {
        if (auto sl = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"定时开启", L"Schedule"),
                TextFormatRole::Body,
                sched_text_w,
                sched_rc.Height(),
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(sched_text_x, sched_rc.top), sl.Get(), text_primary);
        }
    }
}

void NightLightSubView::OnPaintOverlay(const PaintContext& ctx) {
    if (!picker_open_ || !ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    const float op = ctx.accumulated_opacity;
    const ColorRgba text_pri_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark = (text_pri_raw.r > 0.5f);

    // Translucent scrim (DWM clips outer flyout corners)
    if (auto* scrim = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.46f * op})) {
        ctx.dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()), scrim);
    }

    const PickerLayout pl = ComputePickerLayout(local);
    const ColorRgba card_bg = is_dark
        ? ColorRgba{0.155f, 0.155f, 0.175f, 0.985f * op}
        : ColorRgba{0.985f, 0.985f, 0.992f, 0.985f * op};
    if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pl.card_rc.left, pl.card_rc.top, pl.card_rc.right, pl.card_rc.bottom), 8.0f, 8.0f),
            cbr);
    }

    auto mod_brush = [&](ThemeBrushRole role) -> ID2D1SolidColorBrush* {
        if (op >= 0.999f) {
            return ctx.brushes->GetBrush(role);
        }
        ColorRgba c = ctx.brushes->GetBrushColor(role);
        c.a *= op;
        return ctx.brushes->GetOrCreateSolidBrush(c);
    };

    ID2D1SolidColorBrush* text_pri = mod_brush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* text_sec = mod_brush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* accent_txt = mod_brush(ThemeBrushRole::AccentText);
    const ColorRgba accent = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);

    // Title
    if (text_pri != nullptr) {
        if (auto layout = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"开启时间", L"Schedule hours"),
                TextFormatRole::Subtitle,
                pl.title_rc.Width(),
                pl.title_rc.Height(),
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(pl.title_rc.left, pl.title_rc.top), layout.Get(), text_pri);
        }
    }

    const std::array<std::wstring_view, 2> col_labels = {
        TrZhEnC(L"开始", L"Start"),
        TrZhEnC(L"结束", L"End"),
    };
    const std::array<int32_t, 2> col_hours = {picker_start_hour_, picker_end_hour_};
    const std::array<float, 2> col_offsets = {picker_start_drag_offset_dip_, picker_end_drag_offset_dip_};
    const ColorRgba pri_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);

    for (int col = 0; col < 2; ++col) {
        if (text_sec != nullptr) {
            if (auto lbl = ctx.brushes->CreateTextLayout(
                    col_labels[col],
                    TextFormatRole::Caption,
                    pl.col_label_rects[col].Width(),
                    pl.col_label_rects[col].Height(),
                    true)) {
                lbl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                lbl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(pl.col_label_rects[col].left, pl.col_label_rects[col].top),
                    lbl.Get(),
                    text_sec);
            }
        }

        const RectF& wrc = pl.wheel_rects[col];
        const HitZone wheel_zone = (col == 0) ? HitZone::PickerWheel0 : HitZone::PickerWheel1;
        const bool is_col_hov = (hovered_zone_ == wheel_zone) || (picker_dragging_col_ == col);
        const bool is_col_kb_focus = IsKbFocusRingVisible() && (picker_kb_focus_zone_ == wheel_zone);

        const ColorRgba drum_bg = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, (is_col_hov ? 0.055f : 0.036f) * op}
            : ColorRgba{0.0f, 0.0f, 0.0f, (is_col_hov ? 0.048f : 0.030f) * op};
        if (auto* dbr = ctx.brushes->GetOrCreateSolidBrush(drum_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(wrc.left, wrc.top, wrc.right, wrc.bottom), 6.0f, 6.0f),
                dbr);
        }

        const float band_top = wrc.Center().y - kWheelItemHeightDip * 0.5f;
        const RectF band_rc = RectF::FromXYWH(wrc.left + 6.0f, band_top, wrc.Width() - 12.0f, kWheelItemHeightDip);
        const ColorRgba band_bg = is_col_kb_focus
            ? accent.WithAlpha((is_dark ? 0.22f : 0.14f) * op)
            : (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.09f * op}
                       : ColorRgba{0.0f, 0.0f, 0.0f, 0.065f * op});
        if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(band_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(band_rc.left, band_rc.top, band_rc.right, band_rc.bottom), 5.0f, 5.0f),
                bbr);
        }
        if (is_col_kb_focus) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, wrc, 6.0f, op);
        }

        core::PushPixelSnappedClip(ctx.dc, wrc, ctx.scale_factor);
        const float center_y = wrc.Center().y;
        for (int off = -3; off <= 3; ++off) {
            const int32_t h = NormalizeHour(col_hours[col] + off);
            const float item_center_y = center_y + static_cast<float>(off) * kWheelItemHeightDip + col_offsets[col];
            const float dist = std::abs((item_center_y - center_y) / kWheelItemHeightDip);
            if (dist >= 2.55f) {
                continue;
            }
            float alpha = 1.0f;
            if (dist < 0.35f) {
                alpha = 1.0f;
            } else if (dist < 1.35f) {
                alpha = 0.56f - (dist - 0.35f) * 0.14f;
            } else {
                alpha = (std::max)(0.0f, 0.28f * (1.0f - (dist - 1.35f) / 1.2f));
            }
            const bool is_center = (dist < 0.45f);
            if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(pri_col.WithAlpha(alpha * op))) {
                const std::wstring label = std::format(L"{:02d}:00", h);
                if (auto tlayout = ctx.brushes->CreateTextLayout(
                        label,
                        is_center ? TextFormatRole::BodyStrong : TextFormatRole::Body,
                        wrc.Width(),
                        kWheelItemHeightDip,
                        true)) {
                    tlayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    tlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(wrc.left, item_center_y - kWheelItemHeightDip * 0.5f),
                        tlayout.Get(),
                        fg_br);
                }
            }
        }
        ctx.dc->PopAxisAlignedClip();
    }

    // Center dash separator
    if (text_sec != nullptr) {
        if (auto dlayout = ctx.brushes->CreateTextLayout(
                L"–", TextFormatRole::Subtitle, pl.dash_rc.Width(), pl.dash_rc.Height(), true)) {
            dlayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(D2D1::Point2F(pl.dash_rc.left, pl.dash_rc.top), dlayout.Get(), text_sec);
        }
    }

    // Live duration line
    const int32_t span = GetPickerSpan();
    const bool valid = (span >= 1);
    std::wstring status_text;
    const Language lang = I18n::GetLanguage();
    if (!valid) {
        status_text = std::wstring(TrZhEnC(L"开始与结束时间不能相同", L"Start and end times can't be the same"));
    } else {
        const bool overnight = (picker_end_hour_ < picker_start_hour_);
        if (lang == Language::EnUS) {
            status_text = overnight
                ? std::format(L"{}h · overnight", span)
                : std::format(L"{} hours", span);
        } else {
            status_text = overnight
                ? std::format(L"{} 小时 · 跨午夜", span)
                : std::format(L"{} 小时", span);
            if (lang == Language::ZhTW) {
                status_text = I18n::ToTraditionalUiString(std::move(status_text));
            }
        }
    }
    ID2D1SolidColorBrush* status_br = valid ? text_sec : mod_brush(ThemeBrushRole::Warning);
    if (status_br != nullptr) {
        if (auto slayout = ctx.brushes->CreateTextLayout(
                status_text,
                TextFormatRole::Caption,
                pl.status_rc.Width(),
                pl.status_rc.Height(),
                true)) {
            slayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            slayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(D2D1::Point2F(pl.status_rc.left, pl.status_rc.top), slayout.Get(), status_br);
        }
    }

    // Cancel button
    const bool cancel_hov = (hovered_zone_ == HitZone::PickerCancelBtn);
    const bool cancel_prs = (pressed_zone_ == HitZone::PickerCancelBtn);
    const ColorRgba cancel_bg = is_dark
        ? ColorRgba{1.0f, 1.0f, 1.0f, (cancel_prs ? 0.14f : (cancel_hov ? 0.11f : 0.07f)) * op}
        : ColorRgba{0.0f, 0.0f, 0.0f, (cancel_prs ? 0.10f : (cancel_hov ? 0.07f : 0.045f)) * op};
    if (auto* cbg = ctx.brushes->GetOrCreateSolidBrush(cancel_bg)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(pl.cancel_btn_rc.left, pl.cancel_btn_rc.top, pl.cancel_btn_rc.right, pl.cancel_btn_rc.bottom),
                6.0f,
                6.0f),
            cbg);
    }
    if (IsKbFocusRingVisible() && picker_kb_focus_zone_ == HitZone::PickerCancelBtn) {
        qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, pl.cancel_btn_rc, 6.0f, op);
    }
    if (text_pri != nullptr) {
        if (auto cl = ctx.brushes->CreateTextLayout(
                Tr(StringId::RunDialogCancel),
                TextFormatRole::Body,
                pl.cancel_btn_rc.Width(),
                pl.cancel_btn_rc.Height(),
                true)) {
            cl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(D2D1::Point2F(pl.cancel_btn_rc.left, pl.cancel_btn_rc.top), cl.Get(), text_pri);
        }
    }

    // Confirm button
    const bool confirm_hov = valid && (hovered_zone_ == HitZone::PickerConfirmBtn);
    const bool confirm_prs = valid && (pressed_zone_ == HitZone::PickerConfirmBtn);
    const ColorRgba confirm_bg = valid
        ? qs_style::ResolveActiveFill(accent, confirm_hov, confirm_prs, op)
        : accent.WithAlpha(0.35f * op);
    if (auto* ok_bg = ctx.brushes->GetOrCreateSolidBrush(confirm_bg)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(pl.confirm_btn_rc.left, pl.confirm_btn_rc.top, pl.confirm_btn_rc.right, pl.confirm_btn_rc.bottom),
                6.0f,
                6.0f),
            ok_bg);
    }
    if (valid && IsKbFocusRingVisible() && picker_kb_focus_zone_ == HitZone::PickerConfirmBtn) {
        qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, pl.confirm_btn_rc, 6.0f, op);
    }
    ID2D1SolidColorBrush* ok_fg = valid
        ? accent_txt
        : ctx.brushes->GetOrCreateSolidBrush(
              ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText).WithAlpha(0.55f * op));
    if (ok_fg != nullptr) {
        const RectF check_rc = RectF::FromXYWH(
            pl.confirm_btn_rc.left + 12.0f,
            pl.confirm_btn_rc.top,
            16.0f,
            pl.confirm_btn_rc.Height());
        ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, check_rc, ok_fg, 12.0f);

        if (auto ol = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"确定", L"Save"),
                TextFormatRole::Body,
                pl.confirm_btn_rc.Width() - 34.0f,
                pl.confirm_btn_rc.Height(),
                true)) {
            ol->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(pl.confirm_btn_rc.left + 26.0f, pl.confirm_btn_rc.top),
                ol.Get(),
                ok_fg);
        }
    }
}

CursorType NightLightSubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    const HitZone hit = HitTestLocal(local_pos_dip);
    if (hit == HitZone::None || hit == HitZone::PickerBackdrop) {
        return Widget::GetCursorAt(local_pos_dip);
    }
    return CursorType::Hand;
}

void NightLightSubView::OnMouseMove(MouseEvent& event) {
    if (picker_open_ && picker_dragging_col_ >= 0) {
        float dy = event.local_pos_dip.y - picker_drag_start_y_;
        if (std::abs(event.local_pos_dip.y - picker_drag_origin_y_) > 4.0f) {
            picker_drag_moved_ = true;
        }
        while (dy <= -kWheelItemHeightDip) {
            StepPickerHour(picker_dragging_col_, 1);
            picker_drag_start_y_ -= kWheelItemHeightDip;
            dy = event.local_pos_dip.y - picker_drag_start_y_;
            picker_drag_moved_ = true;
        }
        while (dy >= kWheelItemHeightDip) {
            StepPickerHour(picker_dragging_col_, -1);
            picker_drag_start_y_ += kWheelItemHeightDip;
            dy = event.local_pos_dip.y - picker_drag_start_y_;
            picker_drag_moved_ = true;
        }
        if (picker_dragging_col_ == 0) {
            picker_start_drag_offset_dip_ = dy;
        } else {
            picker_end_drag_offset_dip_ = dy;
        }
        Invalidate();
        event.handled = true;
        return;
    }

    const HitZone hit = HitTestLocal(event.local_pos_dip);
    if (hit != hovered_zone_) {
        hovered_zone_ = hit;
        Invalidate();
    }
}

void NightLightSubView::OnMouseLeave(MouseEvent& /*event*/) {
    if (hovered_zone_ != HitZone::None) {
        hovered_zone_ = HitZone::None;
        Invalidate();
    }
}

void NightLightSubView::OnMouseDown(MouseEvent& event) {
    if (event.button != MouseButton::Left) {
        return;
    }

    if (picker_open_) {
        const PickerLayout pl = ComputePickerLayout(GetLocalBounds());
        for (int col = 0; col < 2; ++col) {
            if (pl.wheel_rects[col].Contains(event.local_pos_dip)) {
                picker_focused_col_ = col;
                picker_dragging_col_ = col;
                picker_drag_start_y_ = event.local_pos_dip.y;
                picker_drag_origin_y_ = event.local_pos_dip.y;
                picker_drag_moved_ = false;
                picker_start_drag_offset_dip_ = 0.0f;
                picker_end_drag_offset_dip_ = 0.0f;
                pressed_zone_ = (col == 0) ? HitZone::PickerWheel0 : HitZone::PickerWheel1;
                CaptureMouse();
                Invalidate();
                event.handled = true;
                return;
            }
        }
    }

    const HitZone hit = HitTestLocal(event.local_pos_dip);
    if (hit != HitZone::None) {
        pressed_zone_ = hit;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void NightLightSubView::OnMouseUp(MouseEvent& event) {
    if (event.button != MouseButton::Left) {
        return;
    }

    if (picker_dragging_col_ >= 0) {
        const int col = picker_dragging_col_;
        const bool moved = picker_drag_moved_;
        picker_dragging_col_ = -1;
        picker_start_drag_offset_dip_ = 0.0f;
        picker_end_drag_offset_dip_ = 0.0f;
        pressed_zone_ = HitZone::None;
        ReleaseMouseCapture();

        if (!moved && picker_open_) {
            const PickerLayout pl = ComputePickerLayout(GetLocalBounds());
            const RectF& wrc = pl.wheel_rects[col];
            if (wrc.Contains(event.local_pos_dip)) {
                const int offset = static_cast<int>(
                    std::lround((event.local_pos_dip.y - wrc.Center().y) / kWheelItemHeightDip));
                if (offset != 0) {
                    StepPickerHour(col, std::clamp(offset, -2, 2));
                }
            }
        }
        hovered_zone_ = HitTestLocal(event.local_pos_dip);
        Invalidate();
        event.handled = true;
        return;
    }

    if (pressed_zone_ == HitZone::None) {
        return;
    }

    const HitZone armed = pressed_zone_;
    pressed_zone_ = HitZone::None;
    ReleaseMouseCapture();

    const HitZone released = HitTestLocal(event.local_pos_dip);
    hovered_zone_ = released;

    if (released == armed) {
        switch (armed) {
            case HitZone::HeaderToggleSwitch:
                ApplyToggle();
                break;
            case HitZone::Preset0:
            case HitZone::Preset1:
            case HitZone::Preset2: {
                const size_t idx = static_cast<size_t>(
                    static_cast<uint8_t>(armed) - static_cast<uint8_t>(HitZone::Preset0));
                ApplyPreset(idx);
                break;
            }
            case HitZone::ScheduleToggleSwitch:
                ToggleSchedule();
                break;
            case HitZone::ScheduleTimeButton:
                OpenSchedulePicker();
                break;
            case HitZone::PickerBackdrop:
            case HitZone::PickerCancelBtn:
                CloseSchedulePicker();
                break;
            case HitZone::PickerConfirmBtn:
                CommitSchedulePicker();
                break;
            default:
                Invalidate();
                break;
        }
    } else {
        Invalidate();
    }
    event.handled = true;
}

void NightLightSubView::OnMouseCaptureLost() {
    bool dirty = false;
    if (picker_dragging_col_ >= 0) {
        picker_dragging_col_ = -1;
        picker_start_drag_offset_dip_ = 0.0f;
        picker_end_drag_offset_dip_ = 0.0f;
        dirty = true;
    }
    if (pressed_zone_ != HitZone::None) {
        pressed_zone_ = HitZone::None;
        dirty = true;
    }
    if (dirty) {
        Invalidate();
    }
}

void NightLightSubView::OnMouseWheel(MouseEvent& event) {
    if (!picker_open_) {
        return;
    }
    if (event.is_horizontal_wheel) {
        event.handled = true;
        return;
    }
    const PickerLayout pl = ComputePickerLayout(GetLocalBounds());
    int target_col = picker_focused_col_;
    if (pl.wheel_rects[0].Contains(event.local_pos_dip)) {
        target_col = 0;
    } else if (pl.wheel_rects[1].Contains(event.local_pos_dip)) {
        target_col = 1;
    }
    bool changed = false;
    if (target_col != picker_focused_col_) {
        picker_focused_col_ = target_col;
        picker_wheel_accum_ = 0.0f;
        changed = true;
    }

    picker_wheel_accum_ += -event.wheel_delta;
    while (picker_wheel_accum_ >= 0.5f) {
        StepPickerHour(target_col, 1);
        picker_wheel_accum_ -= 1.0f;
        changed = true;
    }
    while (picker_wheel_accum_ <= -0.5f) {
        StepPickerHour(target_col, -1);
        picker_wheel_accum_ += 1.0f;
        changed = true;
    }
    if (changed) {
        Invalidate();
    }
    event.handled = true;
}

void NightLightSubView::OnFocusGained() {
    EnsureValidKbFocus();
    Invalidate();
}

void NightLightSubView::OnFocusLost() {
    Invalidate();
}

bool NightLightSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void NightLightSubView::EnsureValidKbFocus() noexcept {
    if (kb_focus_zone_ == HitZone::ScheduleTimeButton && !snapshot_.schedule_enabled) {
        kb_focus_zone_ = HitZone::ScheduleToggleSwitch;
    }
    if (kb_focus_zone_ == HitZone::None ||
        static_cast<uint8_t>(kb_focus_zone_) >= static_cast<uint8_t>(HitZone::PickerBackdrop)) {
        kb_focus_zone_ = HitZone::HeaderToggleSwitch;
    }
}

void NightLightSubView::FocusZone(HitZone zone, bool from_kb) {
    kb_focus_zone_ = zone;
    EnsureValidKbFocus();
    RequestFocus(from_kb);
    Invalidate();
}

void NightLightSubView::OnKeyDown(KeyEvent& event) {
    auto mark_kb = [this]() {
        if (auto* host = GetHost()) {
            host->SetFocusFromKeyboard(true);
        }
    };

    if (picker_open_) {
        if (event.virtual_key == VK_ESCAPE) {
            mark_kb();
            CloseSchedulePicker();
            event.handled = true;
            return;
        }
        std::vector<HitZone> picker_stops = {
            HitZone::PickerWheel0,
            HitZone::PickerWheel1,
            HitZone::PickerCancelBtn,
        };
        if (IsPickerSpanValid()) {
            picker_stops.push_back(HitZone::PickerConfirmBtn);
        }
        if (event.virtual_key == VK_TAB) {
            mark_kb();
            const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
            size_t next_pos = forward ? 0 : (picker_stops.size() - 1);
            for (size_t i = 0; i < picker_stops.size(); ++i) {
                if (picker_stops[i] == picker_kb_focus_zone_) {
                    next_pos = forward ? ((i + 1) % picker_stops.size())
                                       : ((i + picker_stops.size() - 1) % picker_stops.size());
                    break;
                }
            }
            picker_kb_focus_zone_ = picker_stops[next_pos];
            if (picker_kb_focus_zone_ == HitZone::PickerWheel0) picker_focused_col_ = 0;
            else if (picker_kb_focus_zone_ == HitZone::PickerWheel1) picker_focused_col_ = 1;
            RequestFocus(true);
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            mark_kb();
            if (picker_kb_focus_zone_ == HitZone::PickerWheel0 || picker_kb_focus_zone_ == HitZone::PickerWheel1) {
                picker_focused_col_ = (picker_kb_focus_zone_ == HitZone::PickerWheel0) ? 1 : 0;
                picker_kb_focus_zone_ = (picker_focused_col_ == 0) ? HitZone::PickerWheel0 : HitZone::PickerWheel1;
            } else if (picker_kb_focus_zone_ == HitZone::PickerCancelBtn && IsPickerSpanValid()) {
                picker_kb_focus_zone_ = HitZone::PickerConfirmBtn;
            } else if (picker_kb_focus_zone_ == HitZone::PickerConfirmBtn) {
                picker_kb_focus_zone_ = HitZone::PickerCancelBtn;
            }
            RequestFocus(true);
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            mark_kb();
            if (picker_kb_focus_zone_ == HitZone::PickerWheel0 || picker_kb_focus_zone_ == HitZone::PickerWheel1) {
                const int col = (picker_kb_focus_zone_ == HitZone::PickerWheel0) ? 0 : 1;
                picker_focused_col_ = col;
                StepPickerHour(col, (event.virtual_key == VK_UP) ? -1 : 1);
            } else if (event.virtual_key == VK_UP) {
                picker_kb_focus_zone_ = (picker_kb_focus_zone_ == HitZone::PickerCancelBtn)
                    ? HitZone::PickerWheel0 : HitZone::PickerWheel1;
                picker_focused_col_ = (picker_kb_focus_zone_ == HitZone::PickerWheel0) ? 0 : 1;
            }
            RequestFocus(true);
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
            mark_kb();
            if (picker_kb_focus_zone_ == HitZone::PickerCancelBtn) {
                CloseSchedulePicker();
            } else if (picker_kb_focus_zone_ == HitZone::PickerConfirmBtn || event.virtual_key == VK_RETURN) {
                if (IsPickerSpanValid()) {
                    CommitSchedulePicker();
                }
            }
            event.handled = true;
            return;
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool back_usable = (back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled());
    const bool slider_usable = (strength_slider_ && strength_slider_->IsVisible() && strength_slider_->IsEnabled());

    if (event.virtual_key == VK_TAB) {
        struct Stop {
            Widget* widget{nullptr};
            HitZone zone{HitZone::None};
        };
        std::vector<Stop> stops;
        if (back_usable) stops.push_back({back_btn_.get()});
        stops.push_back({nullptr, HitZone::HeaderToggleSwitch});
        if (slider_usable) stops.push_back({strength_slider_.get()});
        stops.push_back({nullptr, HitZone::Preset0});
        stops.push_back({nullptr, HitZone::Preset1});
        stops.push_back({nullptr, HitZone::Preset2});
        if (snapshot_.schedule_enabled) stops.push_back({nullptr, HitZone::ScheduleTimeButton});
        stops.push_back({nullptr, HitZone::ScheduleToggleSwitch});

        const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
        size_t next_pos = forward ? 0 : (stops.size() - 1);
        for (size_t i = 0; i < stops.size(); ++i) {
            const bool match = (stops[i].widget != nullptr)
                ? (cur_focus == stops[i].widget)
                : (cur_focus == this && kb_focus_zone_ == stops[i].zone);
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
            if (slider_usable) strength_slider_->RequestFocus(true);
            else FocusZone(HitZone::Preset0, true);
        }
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
            event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            event.handled = true;
        }
        return;
    }

    // Do not hijack keys when strength_slider_ holds focus!
    if (cur_focus != nullptr && cur_focus != this) {
        return;
    }

    EnsureValidKbFocus();

    if (event.virtual_key == VK_HOME) {
        FocusZone(HitZone::HeaderToggleSwitch, true);
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_END) {
        FocusZone(HitZone::ScheduleToggleSwitch, true);
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
        event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
        const bool was_kb = (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
        if (!was_kb) {
            FocusZone(kb_focus_zone_, true);
            event.handled = true;
            return;
        }
        switch (kb_focus_zone_) {
            case HitZone::HeaderToggleSwitch:
                if (event.virtual_key == VK_LEFT && back_usable) back_btn_->RequestFocus(true);
                else if (event.virtual_key == VK_DOWN) {
                    if (slider_usable) strength_slider_->RequestFocus(true);
                    else FocusZone(HitZone::Preset0, true);
                }
                break;
            case HitZone::Preset0:
            case HitZone::Preset1:
            case HitZone::Preset2: {
                const int idx = static_cast<int>(kb_focus_zone_) - static_cast<int>(HitZone::Preset0);
                if (event.virtual_key == VK_LEFT && idx > 0) {
                    FocusZone(static_cast<HitZone>(static_cast<int>(HitZone::Preset0) + idx - 1), true);
                } else if (event.virtual_key == VK_RIGHT && idx < 2) {
                    FocusZone(static_cast<HitZone>(static_cast<int>(HitZone::Preset0) + idx + 1), true);
                } else if (event.virtual_key == VK_UP) {
                    if (slider_usable) strength_slider_->RequestFocus(true);
                    else FocusZone(HitZone::HeaderToggleSwitch, true);
                } else if (event.virtual_key == VK_DOWN) {
                    FocusZone(snapshot_.schedule_enabled ? HitZone::ScheduleTimeButton : HitZone::ScheduleToggleSwitch, true);
                }
                break;
            }
            case HitZone::ScheduleTimeButton:
                if (event.virtual_key == VK_RIGHT) {
                    FocusZone(HitZone::ScheduleToggleSwitch, true);
                } else if (event.virtual_key == VK_UP) {
                    FocusZone(HitZone::Preset1, true);
                }
                break;
            case HitZone::ScheduleToggleSwitch:
                if (event.virtual_key == VK_LEFT && snapshot_.schedule_enabled) {
                    FocusZone(HitZone::ScheduleTimeButton, true);
                } else if (event.virtual_key == VK_UP) {
                    FocusZone(HitZone::Preset2, true);
                }
                break;
            default:
                break;
        }
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN) && cur_focus == this) {
        mark_kb();
        switch (kb_focus_zone_) {
            case HitZone::HeaderToggleSwitch:
                ApplyToggle();
                break;
            case HitZone::Preset0:
                ApplyPreset(0);
                break;
            case HitZone::Preset1:
                ApplyPreset(1);
                break;
            case HitZone::Preset2:
                ApplyPreset(2);
                break;
            case HitZone::ScheduleTimeButton:
                if (snapshot_.schedule_enabled) {
                    OpenSchedulePicker();
                }
                break;
            case HitZone::ScheduleToggleSwitch:
                ToggleSchedule();
                break;
            default:
                break;
        }
        event.handled = true;
    }
}

} // namespace liteshell::modules
