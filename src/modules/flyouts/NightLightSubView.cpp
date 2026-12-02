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

RectF NightLightSubView::GetMainCardRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float w = (std::max)(80.0f, local.Width() - kHorizontalPaddingDip * 2.0f);
    return RectF::FromXYWH(
        kHorizontalPaddingDip,
        kHeaderHeightDip + kSectionGapDip,
        w,
        kMainCardHeightDip);
}

RectF NightLightSubView::GetSliderCardRectLocal() const noexcept {
    const RectF main_rc = GetMainCardRectLocal();
    return RectF::FromXYWH(
        main_rc.left,
        main_rc.bottom + kSectionGapDip,
        main_rc.Width(),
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

NightLightSubView::HitZone NightLightSubView::HitTestLocal(PointF local_pt) const noexcept {
    if (GetMainCardRectLocal().Contains(local_pt)) {
        return HitZone::MainToggleCard;
    }
    for (size_t i = 0; i < kNightLightPresets.size(); ++i) {
        if (GetPresetPillRectLocal(i).Contains(local_pt)) {
            return static_cast<HitZone>(static_cast<uint8_t>(HitZone::Preset0) + i);
        }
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

SizeF NightLightSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 368.0f;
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
    // 1. Header: Back button (child) + Title + 1px Divider
    // ------------------------------------------------------------------------
    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"夜间模式", L"Night light"),
                TextFormatRole::Body,
                (std::max)(80.0f, local.Width() - title_x - kHorizontalPaddingDip),
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }

    // ------------------------------------------------------------------------
    // 2. Main Switch Row (Wi-Fi style frameless, no resting box)
    // ------------------------------------------------------------------------
    const RectF main_rc = GetMainCardRectLocal();
    const bool main_hovered = (hovered_zone_ == HitZone::MainToggleCard);
    const bool main_pressed = (pressed_zone_ == HitZone::MainToggleCard);

    qs_style::PaintFramelessRowBackground(
        ctx.dc, ctx.brushes, main_rc, false, main_hovered, main_pressed, op, 6.0f);

    // Left circular icon badge (32x32 DIP)
    const RectF icon_badge_rc = RectF::FromXYWH(
        main_rc.left + 12.0f,
        main_rc.top + (main_rc.Height() - 32.0f) * 0.5f,
        32.0f,
        32.0f);
    const ColorRgba badge_bg = snapshot_.enabled
        ? ctx.brushes->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(op)
        : (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, 0.10f * op}
                         : ColorRgba{0.0f, 0.0f, 0.0f, 0.06f * op});
    if (auto* badge_br = ctx.brushes->GetOrCreateSolidBrush(badge_bg)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(icon_badge_rc.left, icon_badge_rc.top, icon_badge_rc.right, icon_badge_rc.bottom),
                16.0f,
                16.0f),
            badge_br);
    }
    ID2D1SolidColorBrush* icon_fg = snapshot_.enabled ? accent_text_brush : text_primary;
    if (icon_fg != nullptr) {
        ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::NightLight, icon_badge_rc, icon_fg, 16.0f);
    }

    // Right unified pill toggle switch (40x20 DIP, Fill-only)
    constexpr float kSwitchW = qs_style::kSwitchWidthDip;
    constexpr float kSwitchH = qs_style::kSwitchHeightDip;
    const RectF sw_rc = RectF::FromXYWH(
        main_rc.right - 12.0f - kSwitchW,
        main_rc.top + (main_rc.Height() - kSwitchH) * 0.5f,
        kSwitchW,
        kSwitchH);
    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, sw_rc, snapshot_.enabled, true, is_dark_theme, main_hovered, main_pressed, op);

    // Clean single-line centered title (Kelvin readout lives solely in the Strength card below)
    const float main_text_x = icon_badge_rc.right + 10.0f;
    const float main_text_w = (std::max)(40.0f, sw_rc.left - 10.0f - main_text_x);
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->CreateTextLayout(
                TrZhEnC(L"夜间模式", L"Night light"),
                TextFormatRole::Body,
                main_text_w,
                main_rc.Height(),
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(main_text_x, main_rc.top), tl.Get(), text_primary);
        }
    }

    const int32_t display_kelvin = (snapshot_.temperature_kelvin > 0)
        ? snapshot_.temperature_kelvin
        : NightLightService::StrengthPercentToKelvin(snapshot_.strength_percent);

    // ------------------------------------------------------------------------
    // 3. Strength Slider Section (Frameless + Child SliderControl)
    // ------------------------------------------------------------------------
    const RectF slider_card = GetSliderCardRectLocal();
    if (divider_brush != nullptr) {
        const float sep_y = LayoutEngine::SnapDipToPixel(slider_card.top - kSectionGapDip * 0.5f, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(slider_card.left + 4.0f, sep_y), D2D1::Point2F(slider_card.right - 4.0f, sep_y), divider_brush, 1.0f);
    }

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
        const bool is_hov = (hovered_zone_ == zone);
        const bool is_prs = (pressed_zone_ == zone);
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
}

CursorType NightLightSubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    return (HitTestLocal(local_pos_dip) != HitZone::None)
        ? CursorType::Hand
        : Widget::GetCursorAt(local_pos_dip);
}

void NightLightSubView::OnMouseMove(MouseEvent& event) {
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
    const HitZone hit = HitTestLocal(event.local_pos_dip);
    if (hit != HitZone::None) {
        pressed_zone_ = hit;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void NightLightSubView::OnMouseUp(MouseEvent& event) {
    if (event.button != MouseButton::Left || pressed_zone_ == HitZone::None) {
        return;
    }
    const HitZone armed = pressed_zone_;
    pressed_zone_ = HitZone::None;
    ReleaseMouseCapture();

    const HitZone released = HitTestLocal(event.local_pos_dip);
    hovered_zone_ = released;

    if (released == armed) {
        if (armed == HitZone::MainToggleCard) {
            ApplyToggle();
        } else {
            const size_t idx = static_cast<size_t>(
                static_cast<uint8_t>(armed) - static_cast<uint8_t>(HitZone::Preset0));
            ApplyPreset(idx);
        }
    } else {
        Invalidate();
    }
    event.handled = true;
}

void NightLightSubView::OnMouseCaptureLost() {
    if (pressed_zone_ != HitZone::None) {
        pressed_zone_ = HitZone::None;
        Invalidate();
    }
}

void NightLightSubView::OnKeyDown(KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN) {
        ApplyToggle();
        event.handled = true;
    }
}

} // namespace liteshell::modules
