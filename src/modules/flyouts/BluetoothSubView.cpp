#include "os/pch.h"
#include "BluetoothSubView.h"
#include "QuickSettingsStyle.h"

namespace liteshell::modules {

// ============================================================================
// PairingModalOverlayWidget: Top-Most In-Card Scrim & Pairing Dialog Overlay
// ============================================================================

class BluetoothSubView::PairingModalOverlayWidget final : public Widget {
public:
    explicit PairingModalOverlayWidget(BluetoothSubView* owner)
        : owner_(owner) {
        SetFocusable(true);
        SetHitTestVisible(true);
    }

    [[nodiscard]] RectF ComputeDialogRectLocal() const noexcept {
        const RectF local = GetLocalBounds();
        const float dlg_w = (std::min)(312.0f, (std::max)(220.0f, local.Width() - 32.0f));
        const BluetoothPairingMode mode =
            (owner_ != nullptr) ? owner_->snapshot_.pairing_prompt.mode : BluetoothPairingMode::None;
        const float dlg_h = (mode == BluetoothPairingMode::ProvidePin) ? 186.0f : 198.0f;
        const float dlg_x = (local.Width() - dlg_w) * 0.5f;
        const float dlg_y = (std::max)(12.0f, (local.Height() - dlg_h) * 0.5f);
        return RectF::FromXYWH(dlg_x, dlg_y, dlg_w, dlg_h);
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr || !owner_->HasActivePairingModal()) {
            return;
        }

        const RectF local = GetLocalBounds();
        const float op = ctx.accumulated_opacity;
        const BluetoothPairingPrompt& prompt = owner_->snapshot_.pairing_prompt;

        // 1. Full-card dimmed scrim
        if (auto* scrim_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.48f * op})) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(local.left, local.top, local.right, local.bottom),
                    8.0f,
                    8.0f),
                scrim_br);
        }

        // 2. Centered elevated dialog container
        const RectF dlg = ComputeDialogRectLocal();
        const D2D1_ROUNDED_RECT dlg_rr = D2D1::RoundedRect(
            D2D1::RectF(dlg.left, dlg.top, dlg.right, dlg.bottom),
            8.0f,
            8.0f);

        ColorRgba dlg_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated);
        dlg_bg.a = (std::max)(0.97f, dlg_bg.a) * op;
        if (auto* dlg_br = ctx.brushes->GetOrCreateSolidBrush(dlg_bg)) {
            ctx.dc->FillRoundedRectangle(dlg_rr, dlg_br);
        }

        ColorRgba dlg_bd = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        dlg_bd.a *= op;
        if (auto* bd_br = ctx.brushes->GetOrCreateSolidBrush(dlg_bd)) {
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(dlg.left + 0.5f, dlg.top + 0.5f, dlg.right - 0.5f, dlg.bottom - 0.5f),
                    8.0f,
                    8.0f),
                bd_br,
                1.0f);
        }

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
        ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::Accent);

        const float inner_left = dlg.left + 16.0f;
        const float inner_w = (std::max)(80.0f, dlg.Width() - 32.0f);

        // 3. Modal Title + Device Name
        if (accent_brush != nullptr) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::Bluetooth,
                RectF::FromXYWH(inner_left, dlg.top + 14.0f, 18.0f, 22.0f),
                accent_brush,
                15.0f);
        }
        if (text_primary != nullptr) {
            const std::wstring_view title_str = TrZhEn(L"蓝牙配对请求", L"Bluetooth Pairing");
            if (auto tl = ctx.brushes->CreateTextLayout(
                    title_str, TextFormatRole::BodyStrong, (std::max)(60.0f, inner_w - 24.0f), 22.0f, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left + 22.0f, dlg.top + 14.0f), tl.Get(), text_primary);
            }
        }

        const std::wstring_view dev_label = prompt.device_name.empty()
            ? TrZhEn(L"蓝牙设备", L"Bluetooth Device")
            : std::wstring_view(prompt.device_name);
        if (text_secondary != nullptr) {
            if (auto dl = ctx.brushes->CreateTextLayout(dev_label, TextFormatRole::Caption, inner_w, 18.0f, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, dlg.top + 36.0f), dl.Get(), text_secondary);
            }
        }

        // 4. Mode-specific instruction & PIN box
        std::wstring_view inst_str;
        switch (prompt.mode) {
            case BluetoothPairingMode::ConfirmPinMatch:
                inst_str = TrZhEn(
                    L"请确认设备显示的 PIN 码一致：",
                    L"Confirm this PIN matches your device:");
                break;
            case BluetoothPairingMode::DisplayPin:
                inst_str = TrZhEn(
                    L"请在蓝牙设备上输入以下 PIN 码并按回车：",
                    L"Type this PIN on the device and press Enter:");
                break;
            case BluetoothPairingMode::ProvidePin:
                inst_str = TrZhEn(
                    L"请输入设备的配对 PIN 码：",
                    L"Enter the PIN for this device:");
                break;
            case BluetoothPairingMode::None:
            default:
                break;
        }

        if (!inst_str.empty() && text_secondary != nullptr) {
            if (auto il = ctx.brushes->CreateTextLayout(inst_str, TextFormatRole::Caption, inner_w, 32.0f, false)) {
                il->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                il->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, dlg.top + 58.0f), il.Get(), text_secondary);
            }
        }

        if (prompt.mode == BluetoothPairingMode::ConfirmPinMatch ||
            prompt.mode == BluetoothPairingMode::DisplayPin) {
            const RectF pin_rc = RectF::FromXYWH(inner_left, dlg.top + 94.0f, inner_w, 44.0f);
            const D2D1_ROUNDED_RECT pin_rr = D2D1::RoundedRect(
                D2D1::RectF(pin_rc.left, pin_rc.top, pin_rc.right, pin_rc.bottom),
                6.0f,
                6.0f);
            if (auto* surf_br = mod_brush(ThemeBrushRole::BgSurface, 0.92f)) {
                ctx.dc->FillRoundedRectangle(pin_rr, surf_br);
            }
            if (auto* pin_bd = mod_brush(ThemeBrushRole::BorderSubtle, 0.85f)) {
                ctx.dc->DrawRoundedRectangle(pin_rr, pin_bd, 1.0f);
            }
            if (!prompt.pin_text.empty() && text_primary != nullptr) {
                if (auto pl = ctx.brushes->CreateTextLayout(
                        prompt.pin_text, TextFormatRole::Title, pin_rc.Width() - 12.0f, pin_rc.Height(), false)) {
                    pl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(pin_rc.left + 6.0f, pin_rc.top), pl.Get(), text_primary);
                }
            }
        }
    }

    void OnMouseMove(MouseEvent& event) override { event.handled = true; }
    void OnMouseDown(MouseEvent& event) override { event.handled = true; }
    void OnMouseUp(MouseEvent& event) override { event.handled = true; }
    void OnMouseDoubleClick(MouseEvent& event) override { event.handled = true; }
    void OnMouseWheel(MouseEvent& event) override { event.handled = true; }

    void OnKeyDown(KeyEvent& event) override {
        if (owner_ == nullptr || !owner_->HasActivePairingModal()) {
            return;
        }
        if (event.virtual_key == VK_ESCAPE) {
            owner_->SubmitPairingCancel();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN) {
            const BluetoothPairingMode mode = owner_->snapshot_.pairing_prompt.mode;
            if (mode == BluetoothPairingMode::ConfirmPinMatch ||
                mode == BluetoothPairingMode::ProvidePin) {
                owner_->SubmitPairingAccept();
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_BACK) {
            event.handled = true;
        }
    }

private:
    BluetoothSubView* owner_ = nullptr;
};

// ============================================================================
// BluetoothSubView Implementation
// ============================================================================

BluetoothSubView::BluetoothSubView() {
    SetId("BluetoothSubView");
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(6.0f);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        confirming_unpair_id_.clear();
        if (on_back_requested_) {
            on_back_requested_();
        }
    });

    refresh_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    refresh_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    refresh_btn_->SetIconGlyph(FluentIconGlyph::Refresh, 14.0f);
    refresh_btn_->SetCornerRadius(6.0f);
    refresh_btn_->SetTooltipText(TrZhEnC(L"刷新蓝牙设备", L"Refresh Bluetooth devices"));
    refresh_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        confirming_unpair_id_.clear();
        if (ctx_.bluetoothService != nullptr) {
            snapshot_.status_message.clear();
            snapshot_.scanning = true;
            if (refresh_btn_) {
                refresh_btn_->SetEnabled(false);
            }
            SyncRefreshSpinAnimation();
            Invalidate();
            ctx_.bluetoothService->RestartDiscoveryScanAsync();
        }
    });

    devices_printers_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"设备和打印机", L"Devices and Printers"),
        ButtonVisualStyle::Subtle);
    devices_printers_btn_->SetContentLayout(ButtonContentLayout::IconAndTextHorizontal);
    devices_printers_btn_->SetIconGlyph(FluentIconGlyph::Devices, 14.0f);
    devices_printers_btn_->SetIconTextGap(6.0f);
    devices_printers_btn_->SetTextFormatRole(TextFormatRole::Caption);
    devices_printers_btn_->SetCornerRadius(6.0f);
    devices_printers_btn_->SetPadding(ThicknessF{8.0f, 4.0f});
    devices_printers_btn_->MutableLayoutConstraint().min_height_dip = 28.0f;
    devices_printers_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        confirming_unpair_id_.clear();
        os::LaunchRequest req{};
        req.target = L"explorer.exe";
        req.arguments = L"shell:::{A8A91A66-3A7D-4424-8D24-04E180695C7A}";
        req.kind = os::LaunchTargetKind::Win32App;
        ProcessLauncher::LaunchAsync(std::move(req));
        if (on_external_settings_) {
            on_external_settings_();
        }
    });

    pairing_modal_ = std::make_shared<PairingModalOverlayWidget>(this);
    pairing_modal_->SetVisible(false);

    pin_edit_ = std::make_shared<InlineEditBox>(L"", TrZhEnC(L"PIN (如 0000)", L"PIN (e.g. 0000)"));
    pin_edit_->SetPasswordMode(false);
    pin_edit_->SetMaxLength(32);
    pin_edit_->SetShowClearButton(true);
    pin_edit_->SetVisible(false);
    pin_edit_->SetOnTextChanged([this](InlineEditBox*, const std::wstring& txt) {
        if (modal_accept_btn_ && snapshot_.pairing_prompt.mode == BluetoothPairingMode::ProvidePin) {
            modal_accept_btn_->SetEnabled(!txt.empty());
        }
    });
    pin_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        SubmitPairingAccept();
    });
    pin_edit_->SetOnCancel([this](InlineEditBox*) {
        SubmitPairingCancel();
    });

    modal_accept_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"配对", L"Pair"),
        ButtonVisualStyle::Accent);
    modal_accept_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    modal_accept_btn_->SetTextFormatRole(TextFormatRole::Caption);
    modal_accept_btn_->SetCornerRadius(6.0f);
    modal_accept_btn_->SetPadding(ThicknessF{10.0f, 3.0f});
    modal_accept_btn_->MutableLayoutConstraint().min_height_dip = 28.0f;
    modal_accept_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SubmitPairingAccept();
    });

    modal_cancel_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"取消", L"Cancel"),
        ButtonVisualStyle::Standard);
    modal_cancel_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    modal_cancel_btn_->SetTextFormatRole(TextFormatRole::Caption);
    modal_cancel_btn_->SetCornerRadius(6.0f);
    modal_cancel_btn_->SetPadding(ThicknessF{10.0f, 3.0f});
    modal_cancel_btn_->MutableLayoutConstraint().min_height_dip = 28.0f;
    modal_cancel_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SubmitPairingCancel();
    });

    pairing_modal_->AddChild(pin_edit_);
    pairing_modal_->AddChild(modal_accept_btn_);
    pairing_modal_->AddChild(modal_cancel_btn_);

    AddChild(back_btn_);
    AddChild(refresh_btn_);
    AddChild(devices_printers_btn_);
    AddChild(pairing_modal_); // Last child so modal scrim & controls paint and hit-test on top
}

BluetoothSubView::~BluetoothSubView() {
    if (WidgetHost* host = GetHost()) {
        host->GetAnimations().CancelByOwnerTag(reinterpret_cast<uint64_t>(this), false);
    }
}

void BluetoothSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.bluetoothService != nullptr) {
        UpdateSnapshot(ctx_.bluetoothService->GetSnapshot());
    }
}

void BluetoothSubView::OnSubViewShown() {
    subview_active_ = true;
    scroll_offset_y_ = 0.0f;
    scrollbar_.Reset();
    hovered_action_.reset();
    pressed_action_.reset();
    hovered_index_.reset();
    pressed_index_.reset();
    selected_device_id_.clear();
    confirming_unpair_id_.clear();
    switch_hovered_ = false;
    switch_pressed_ = false;

    if (ctx_.bluetoothService != nullptr) {
        if (!ctx_.bluetoothService->IsRunning()) {
            (void)ctx_.bluetoothService->Start();
        }
        UpdateSnapshot(ctx_.bluetoothService->GetSnapshot());
        ctx_.bluetoothService->SetDiscoveryActive(true);
    }
    SyncRefreshSpinAnimation();
}

void BluetoothSubView::OnSubViewHidden() {
    subview_active_ = false;
    StopRefreshSpinAnimation();

    hovered_action_.reset();
    pressed_action_.reset();
    hovered_index_.reset();
    pressed_index_.reset();
    selected_device_id_.clear();
    confirming_unpair_id_.clear();
    switch_hovered_ = false;
    switch_pressed_ = false;

    if (pin_edit_) {
        pin_edit_->CancelActiveImeComposition();
        pin_edit_->SetText(L"", false);
    }

    if (ctx_.bluetoothService != nullptr) {
        if (HasActivePairingModal() || snapshot_.pairing_in_progress) {
            ctx_.bluetoothService->CancelActivePairing();
        }
        ctx_.bluetoothService->SetDiscoveryActive(false);
    }

    active_modal_request_id_ = 0;
    snapshot_.pairing_prompt = {};
    snapshot_.pairing_in_progress = false;
    snapshot_.scanning = false;
    SetFocusable(true);
    if (back_btn_) {
        back_btn_->SetEnabled(true);
    }
    if (devices_printers_btn_) {
        devices_printers_btn_->SetEnabled(true);
    }
    if (pairing_modal_) {
        pairing_modal_->SetVisible(false);
    }
    Invalidate();
}

void BluetoothSubView::UpdateSnapshot(const BluetoothSnapshot& snapshot) {
    snapshot_ = snapshot;
    const bool modal_active = HasActivePairingModal();

    if (devices_printers_btn_) {
        devices_printers_btn_->SetText(TrZhEnC(L"设备和打印机", L"Devices and Printers"));
        devices_printers_btn_->SetEnabled(!modal_active);
    }
    if (back_btn_) {
        back_btn_->SetEnabled(!modal_active);
    }
    if (refresh_btn_) {
        refresh_btn_->SetTooltipText(TrZhEnC(L"刷新蓝牙设备", L"Refresh Bluetooth devices"));
        refresh_btn_->SetEnabled(
            !(modal_active || !snapshot_.supported || !snapshot_.enabled ||
              snapshot_.radio_busy || snapshot_.scanning ||
              snapshot_.pairing_in_progress || !snapshot_.busy_device_id.empty()));
    }
    if (pin_edit_) {
        pin_edit_->SetPlaceholderText(TrZhEnC(L"PIN (如 0000)", L"PIN (e.g. 0000)"));
    }
    if (modal_accept_btn_) {
        modal_accept_btn_->SetText(TrZhEnC(L"配对", L"Pair"));
    }
    if (modal_cancel_btn_) {
        modal_cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
    }
    SetFocusable(!modal_active);

    if (!selected_device_id_.empty()) {
        auto it = std::find_if(
            snapshot_.devices.begin(),
            snapshot_.devices.end(),
            [this](const BluetoothDeviceEntry& d) { return d.id == selected_device_id_; });
        if (it == snapshot_.devices.end() || !it->is_paired || it->is_connected ||
            !snapshot_.enabled || !snapshot_.supported) {
            selected_device_id_.clear();
        }
    }

    if (!confirming_unpair_id_.empty()) {
        auto it = std::find_if(
            snapshot_.devices.begin(),
            snapshot_.devices.end(),
            [this](const BluetoothDeviceEntry& d) { return d.id == confirming_unpair_id_; });
        const bool still_valid =
            !modal_active && snapshot_.enabled && snapshot_.supported &&
            it != snapshot_.devices.end() && it->is_paired &&
            (it->is_connected || it->id == selected_device_id_);
        if (!still_valid) {
            confirming_unpair_id_.clear();
        }
    }

    if (modal_active) {
        hovered_action_.reset();
        pressed_action_.reset();
        hovered_index_.reset();
        pressed_index_.reset();
        switch_hovered_ = false;
        switch_pressed_ = false;
    }

    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());

    const bool is_new_modal_request =
        modal_active && (snapshot_.pairing_prompt.request_id != active_modal_request_id_);
    const bool modal_just_closed = (!modal_active && active_modal_request_id_ != 0);

    if (is_new_modal_request) {
        active_modal_request_id_ = snapshot_.pairing_prompt.request_id;
        if (pin_edit_) {
            pin_edit_->CancelActiveImeComposition();
            pin_edit_->SetText(L"", false);
        }
    } else if (modal_just_closed) {
        active_modal_request_id_ = 0;
        if (pin_edit_) {
            pin_edit_->CancelActiveImeComposition();
            pin_edit_->SetText(L"", false);
        }
    }

    ArrangeFooterButton();
    ArrangePairingModalControls();
    SyncRefreshSpinAnimation();

    if (modal_active && IsEffectivelyVisible()) {
        Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
        const bool focus_in_modal =
            (cur_focus != nullptr) &&
            (cur_focus == pairing_modal_.get() ||
             cur_focus == pin_edit_.get() ||
             cur_focus == modal_accept_btn_.get() ||
             cur_focus == modal_cancel_btn_.get());
        if (is_new_modal_request || !focus_in_modal) {
            if (snapshot_.pairing_prompt.mode == BluetoothPairingMode::ProvidePin &&
                pin_edit_ && pin_edit_->IsVisible()) {
                pin_edit_->RequestFocus();
            } else if (pairing_modal_ && pairing_modal_->IsVisible()) {
                pairing_modal_->RequestFocus();
            }
        }
    } else if (modal_just_closed && IsEffectivelyVisible()) {
        RequestFocus();
    }

    Invalidate();
}

void BluetoothSubView::SyncRefreshSpinAnimation() {
    const bool should_spin =
        snapshot_.supported &&
        snapshot_.enabled &&
        snapshot_.scanning &&
        !HasActivePairingModal() &&
        (subview_active_ || IsEffectivelyVisible());

    if (!should_spin) {
        StopRefreshSpinAnimation();
        return;
    }

    if (!refresh_spin_active_) {
        refresh_spin_active_ = true;
        refresh_spin_deg_ = 0.0f;
        if (refresh_btn_) {
            refresh_btn_->ClearIconGlyph();
            refresh_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
        }
    }

    WidgetHost* host = GetHost();
    if (host == nullptr) {
        return;
    }

    if (!host->GetAnimations().IsRunning(refresh_spin_anim_handle_)) {
        StartRefreshSpinRevolution();
    }
}

void BluetoothSubView::StartRefreshSpinRevolution() {
    WidgetHost* host = GetHost();
    if (host == nullptr) {
        return;
    }

    const uint64_t owner_tag = reinterpret_cast<uint64_t>(this);
    host->GetAnimations().CancelByOwnerTag(owner_tag, false);
    refresh_spin_anim_handle_ = host->GetAnimations().StartFloat(
        0.0f,
        360.0f,
        900.0f,
        EasingType::Linear,
        [this](float deg) {
            refresh_spin_deg_ = deg;
            if (refresh_btn_ && !refresh_btn_->GetBounds().IsEmpty()) {
                InvalidateLocalRect(refresh_btn_->GetBounds().Inflate(4.0f, 4.0f));
            } else {
                Invalidate();
            }
        },
        [this](bool completed_naturally) {
            refresh_spin_anim_handle_ = kInvalidAnimationHandle;
            if (completed_naturally &&
                snapshot_.supported &&
                snapshot_.enabled &&
                snapshot_.scanning &&
                !HasActivePairingModal() &&
                (subview_active_ || IsEffectivelyVisible())) {
                StartRefreshSpinRevolution();
            } else {
                StopRefreshSpinAnimation();
            }
        },
        0.0f,
        owner_tag);
}

void BluetoothSubView::StopRefreshSpinAnimation() {
    if (WidgetHost* host = GetHost()) {
        host->GetAnimations().CancelByOwnerTag(reinterpret_cast<uint64_t>(this), false);
    }
    refresh_spin_anim_handle_ = kInvalidAnimationHandle;
    if (refresh_spin_active_ || refresh_spin_deg_ != 0.0f) {
        refresh_spin_active_ = false;
        refresh_spin_deg_ = 0.0f;
        if (refresh_btn_) {
            refresh_btn_->SetIconGlyph(FluentIconGlyph::Refresh, 14.0f);
            refresh_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
        }
        Invalidate();
    }
}

bool BluetoothSubView::CanToggleRadioSwitch() const noexcept {
    return snapshot_.supported &&
           !snapshot_.radio_busy &&
           !snapshot_.pairing_in_progress &&
           snapshot_.busy_device_id.empty() &&
           !HasActivePairingModal();
}

bool BluetoothSubView::IsDeviceInteractionBusy() const noexcept {
    return snapshot_.radio_busy ||
           snapshot_.pairing_in_progress ||
           !snapshot_.busy_device_id.empty();
}

FluentIconGlyph BluetoothSubView::SelectCategoryGlyph(BluetoothDeviceCategory cat) noexcept {
    switch (cat) {
        case BluetoothDeviceCategory::Audio:
            return FluentIconGlyph::Headphone;
        case BluetoothDeviceCategory::Keyboard:
        case BluetoothDeviceCategory::Input:
            return FluentIconGlyph::Keyboard;
        case BluetoothDeviceCategory::Mouse:
            return FluentIconGlyph::Mouse;
        case BluetoothDeviceCategory::Phone:
            return FluentIconGlyph::CellPhone;
        case BluetoothDeviceCategory::Computer:
            return FluentIconGlyph::ThisPC;
        case BluetoothDeviceCategory::Other:
        default:
            return FluentIconGlyph::Bluetooth;
    }
}

FluentIconGlyph BluetoothSubView::SelectPeripheralBatteryGlyph(uint8_t battery_percent) noexcept {
    const uint8_t clamped = (std::min)(uint8_t{100}, battery_percent);
    const uint32_t level = (static_cast<uint32_t>(clamped) + 5u) / 10u; // 0..10 (11 levels)
    if (level >= 10u) {
        return FluentIconGlyph::Battery10; // 0xE83F
    }
    // Segoe Fluent Icons / MDL2 Assets Battery0..Battery9 are contiguous 0xE850..0xE859
    return static_cast<FluentIconGlyph>(
        static_cast<wchar_t>(FluentIconGlyph::Battery0) + static_cast<wchar_t>(level));
}

RectF BluetoothSubView::GetToggleSwitchRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float w = 40.0f;
    const float h = 20.0f;
    return RectF::FromXYWH(
        local.Width() - kHorizontalPaddingDip - w,
        (kHeaderHeightDip - h) * 0.5f,
        w,
        h);
}

RectF BluetoothSubView::GetHeaderStatusRectLocal() const noexcept {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const float title_x = kHorizontalPaddingDip + 34.0f;
    const float st_x = title_x + (is_en ? 72.0f : 38.0f);
    const float refresh_left =
        (refresh_btn_ && !refresh_btn_->GetBounds().IsEmpty())
            ? refresh_btn_->GetBounds().left
            : (GetToggleSwitchRectLocal().left - 38.0f);
    const float st_w = (std::max)(40.0f, refresh_left - 6.0f - st_x);
    return RectF::FromXYWH(st_x, 0.0f, st_w, kHeaderHeightDip);
}

RectF BluetoothSubView::GetListViewportRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float top = kHeaderHeightDip + 6.0f;
    const float bottom = (std::max)(top + 40.0f, local.Height() - kFooterHeightDip - 4.0f);
    return RectF{
        kHorizontalPaddingDip,
        top,
        (std::max)(kHorizontalPaddingDip + 80.0f, local.Width() - kHorizontalPaddingDip),
        bottom,
    };
}

float BluetoothSubView::GetRowHeightForEntry(const BluetoothDeviceEntry& dev) const noexcept {
    if (dev.is_connected ||
        (dev.is_paired && !selected_device_id_.empty() && dev.id == selected_device_id_)) {
        return kExpandedRowHeightDip;
    }
    return kCollapsedRowHeightDip;
}

float BluetoothSubView::GetTotalListContentHeight() const noexcept {
    if (snapshot_.devices.empty()) {
        return 0.0f;
    }
    float total = 0.0f;
    for (size_t i = 0; i < snapshot_.devices.size(); ++i) {
        total += GetRowHeightForEntry(snapshot_.devices[i]);
        if (i + 1 < snapshot_.devices.size()) {
            total += kRowGapDip;
        }
    }
    return total;
}

float BluetoothSubView::GetMaxScrollY() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    return (std::max)(0.0f, GetTotalListContentHeight() - vp.Height());
}

void BluetoothSubView::ComputeCardActionRects(
    const RectF& row_rc,
    bool is_en,
    RectF& out_primary_rc,
    RectF& out_unpair_rc) noexcept {
    const float inner_right = row_rc.right - 10.0f;
    const float btn_y = row_rc.top + 59.0f;
    const float btn_h = 28.0f;
    const float unpair_w = is_en ? 80.0f : 84.0f;
    const float primary_w = is_en ? 88.0f : 82.0f;

    out_unpair_rc = RectF::FromXYWH(inner_right - unpair_w, btn_y, unpair_w, btn_h);
    out_primary_rc = RectF::FromXYWH(out_unpair_rc.left - 8.0f - primary_w, btn_y, primary_w, btn_h);
}

std::optional<BluetoothSubView::InlineActionHit> BluetoothSubView::HitTestInlineActionButton(
    PointF local_pt) const noexcept {
    if (!snapshot_.enabled || !snapshot_.supported || snapshot_.devices.empty() || HasActivePairingModal()) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.devices.size(); ++i) {
        const BluetoothDeviceEntry& dev = snapshot_.devices[i];
        const float row_h = GetRowHeightForEntry(dev);
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        cursor_y += row_h + kRowGapDip;

        const bool is_expanded =
            dev.is_connected ||
            (dev.is_paired && !selected_device_id_.empty() && dev.id == selected_device_id_);
        if (!is_expanded || !row_rc.Contains(local_pt)) {
            continue;
        }

        const bool show_primary_action = dev.is_connected || dev.CanManualConnect();
        RectF primary_rc{};
        RectF unpair_rc{};
        ComputeCardActionRects(row_rc, is_en, primary_rc, unpair_rc);
        if (show_primary_action && primary_rc.Contains(local_pt)) {
            return InlineActionHit{i, InlineActionKind::Primary};
        }
        if (unpair_rc.Contains(local_pt)) {
            return InlineActionHit{i, InlineActionKind::Unpair};
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<size_t> BluetoothSubView::HitTestDeviceRow(PointF local_pt) const noexcept {
    if (!snapshot_.enabled || snapshot_.devices.empty() || HasActivePairingModal()) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.devices.size(); ++i) {
        const float row_h = GetRowHeightForEntry(snapshot_.devices[i]);
        if (local_pt.y >= cursor_y && local_pt.y <= cursor_y + row_h) {
            return i;
        }
        cursor_y += row_h + kRowGapDip;
    }
    return std::nullopt;
}

SizeF BluetoothSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 368.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void BluetoothSubView::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());

    if (back_btn_) {
        back_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }

    const RectF sw_rc = GetToggleSwitchRectLocal();
    if (refresh_btn_) {
        refresh_btn_->Arrange(RectF::FromXYWH(
            sw_rc.left - 38.0f,
            (kHeaderHeightDip - 30.0f) * 0.5f,
            30.0f,
            30.0f));
    }

    ArrangeFooterButton();
    ArrangePairingModalControls();
    SyncRefreshSpinAnimation();
}

void BluetoothSubView::ArrangeFooterButton() {
    if (!devices_printers_btn_) {
        return;
    }
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const float btn_w = is_en ? 162.0f : 116.0f;
    const float btn_h = 30.0f;
    const float footer_top = local.Height() - kFooterHeightDip;
    devices_printers_btn_->Arrange(RectF::FromXYWH(
        (std::max)(4.0f, local.Width() - kHorizontalPaddingDip + 4.0f - btn_w),
        footer_top + (kFooterHeightDip - btn_h) * 0.5f,
        btn_w,
        btn_h));
}

void BluetoothSubView::ArrangePairingModalControls() {
    if (!pairing_modal_ || !pin_edit_ || !modal_accept_btn_ || !modal_cancel_btn_) {
        return;
    }

    const RectF local = GetLocalBounds();
    pairing_modal_->SetBounds(local);

    if (!HasActivePairingModal()) {
        pairing_modal_->SetVisible(false);
        pin_edit_->SetVisible(false);
        modal_accept_btn_->SetVisible(false);
        modal_cancel_btn_->SetVisible(false);
        return;
    }

    const BluetoothPairingMode mode = snapshot_.pairing_prompt.mode;

    pairing_modal_->SetVisible(true);
    const RectF dlg = pairing_modal_->ComputeDialogRectLocal();
    const float inner_left = dlg.left + 16.0f;
    const float inner_right = dlg.right - 16.0f;
    const float inner_w = (std::max)(80.0f, inner_right - inner_left);

    const float btn_w = 84.0f;
    const float btn_h = 30.0f;
    const float btn_y = dlg.bottom - 16.0f - btn_h;

    modal_cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
    modal_cancel_btn_->SetVisible(true);
    modal_cancel_btn_->SetEnabled(true);
    modal_cancel_btn_->Arrange(RectF::FromXYWH(inner_right - btn_w, btn_y, btn_w, btn_h));

    if (mode == BluetoothPairingMode::ProvidePin) {
        pin_edit_->SetPlaceholderText(TrZhEnC(L"PIN (如 0000)", L"PIN (e.g. 0000)"));
        pin_edit_->SetVisible(true);
        pin_edit_->SetEnabled(true);
        pin_edit_->Arrange(RectF::FromXYWH(inner_left, dlg.top + 92.0f, inner_w, 34.0f));

        modal_accept_btn_->SetText(TrZhEnC(L"配对", L"Pair"));
        modal_accept_btn_->SetVisible(true);
        modal_accept_btn_->SetEnabled(!pin_edit_->GetText().empty());
        modal_accept_btn_->Arrange(RectF::FromXYWH(inner_right - btn_w * 2.0f - 8.0f, btn_y, btn_w, btn_h));
    } else if (mode == BluetoothPairingMode::ConfirmPinMatch) {
        pin_edit_->SetVisible(false);

        modal_accept_btn_->SetText(TrZhEnC(L"配对", L"Pair"));
        modal_accept_btn_->SetVisible(true);
        modal_accept_btn_->SetEnabled(true);
        modal_accept_btn_->Arrange(RectF::FromXYWH(inner_right - btn_w * 2.0f - 8.0f, btn_y, btn_w, btn_h));
    } else {
        // DisplayPin: single Cancel button
        pin_edit_->SetVisible(false);
        modal_accept_btn_->SetVisible(false);
    }
}

void BluetoothSubView::EnsureExpandedRowVisible() {
    if (selected_device_id_.empty()) {
        return;
    }
    const RectF vp = GetListViewportRectLocal();
    float content_y = 0.0f;
    for (const auto& dev : snapshot_.devices) {
        const float h = GetRowHeightForEntry(dev);
        if (dev.id == selected_device_id_) {
            const float row_top_vis = vp.top - scroll_offset_y_ + content_y;
            const float row_bot_vis = row_top_vis + h;
            if (row_bot_vis > vp.bottom) {
                scroll_offset_y_ += (row_bot_vis - vp.bottom);
            } else if (row_top_vis < vp.top) {
                scroll_offset_y_ -= (vp.top - row_top_vis);
            }
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
            return;
        }
        content_y += h + kRowGapDip;
    }
}

void BluetoothSubView::SubmitPairingAccept() {
    if (!HasActivePairingModal() || ctx_.bluetoothService == nullptr) {
        return;
    }
    const BluetoothPairingPrompt prompt = snapshot_.pairing_prompt;
    if (prompt.mode == BluetoothPairingMode::ConfirmPinMatch) {
        ctx_.bluetoothService->SubmitPairingResponse(prompt.request_id, true);
    } else if (prompt.mode == BluetoothPairingMode::ProvidePin) {
        const std::wstring pin = pin_edit_ ? pin_edit_->GetText() : std::wstring{};
        if (pin.empty()) {
            if (pin_edit_ && pin_edit_->IsVisible()) {
                pin_edit_->RequestFocus();
            }
            return;
        }
        ctx_.bluetoothService->SubmitPairingResponse(prompt.request_id, true, pin);
    }
}

void BluetoothSubView::SubmitPairingCancel() {
    if (!HasActivePairingModal() || ctx_.bluetoothService == nullptr) {
        return;
    }
    const BluetoothPairingPrompt prompt = snapshot_.pairing_prompt;
    if (pin_edit_) {
        pin_edit_->CancelActiveImeComposition();
    }
    if (prompt.mode == BluetoothPairingMode::DisplayPin) {
        ctx_.bluetoothService->CancelActivePairing();
    } else {
        ctx_.bluetoothService->SubmitPairingResponse(prompt.request_id, false);
    }
}

void BluetoothSubView::OnPaint(const PaintContext& ctx) {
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
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::Accent);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // 1. Header Title & Middle Status Text
    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->CreateTextLayout(
                Tr(StringId::QuickSettingsBluetooth), TextFormatRole::Body, 90.0f, kHeaderHeightDip, true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    std::wstring hdr_status = snapshot_.status_message;
    if (hdr_status.empty()) {
        if (snapshot_.radio_busy) {
            hdr_status = TrZhEnC(L"正在切换...", L"Switching...");
        } else if (snapshot_.scanning && snapshot_.enabled) {
            hdr_status = TrZhEnC(L"正在搜索...", L"Searching...");
        }
    }
    if (!hdr_status.empty() && text_secondary != nullptr) {
        const RectF st_rc = GetHeaderStatusRectLocal();
        if (auto sl = ctx.brushes->CreateTextLayout(
                hdr_status, TextFormatRole::Caption, st_rc.Width(), kHeaderHeightDip, true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(st_rc.left, st_rc.top), sl.Get(), text_secondary);
        }
    }

    // Unified Fill-only Pill Toggle Switch in Header
    const RectF sw_rc = GetToggleSwitchRectLocal();
    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, sw_rc, snapshot_.enabled, CanToggleRadioSwitch(),
        is_dark_theme, switch_hovered_, switch_pressed_, op);

    // Header & Footer 1px Dividers
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);

        const float ftr_y = LayoutEngine::SnapDipToPixel(local.Height() - kFooterHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, ftr_y), D2D1::Point2F(local.right, ftr_y), divider_brush, 1.0f);
    }

    // 2. Device List Body or Centered Empty State
    const RectF vp = GetListViewportRectLocal();
    if (!snapshot_.supported || !snapshot_.enabled || snapshot_.devices.empty()) {
        std::wstring_view msg;
        if (!snapshot_.supported) {
            msg = TrZhEn(L"未检测到蓝牙适配器", L"No Bluetooth adapter detected");
        } else if (!snapshot_.enabled) {
            msg = TrZhEn(L"蓝牙已关闭", L"Bluetooth is turned off");
        } else {
            msg = snapshot_.scanning
                ? TrZhEn(L"正在搜索蓝牙设备...", L"Searching for Bluetooth devices...")
                : TrZhEn(L"未发现蓝牙设备", L"No Bluetooth devices found");
        }
        if (text_secondary != nullptr) {
            if (auto el = ctx.brushes->CreateTextLayout(msg, TextFormatRole::Body, vp.Width(), 36.0f, true)) {
                el->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(vp.left, vp.top + vp.Height() * 0.38f), el.Get(), text_secondary);
            }
        }
        return;
    }

    core::PushPixelSnappedClip(ctx.dc, vp, ctx.scale_factor);

    const bool busy = IsDeviceInteractionBusy();
    const float base_font = (ctx.brushes->GetTextFormat(TextFormatRole::Body) != nullptr)
        ? ctx.brushes->GetTextFormat(TextFormatRole::Body)->GetFontSize()
        : 14.0f;
    auto* btn_caption_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"",
        (std::max)(10.0f, base_font - 2.0f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* list_title_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"",
        base_font + 1.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* list_sub_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"",
        (std::max)(10.5f, base_font - 1.5f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    auto draw_inline_card_button = [&](const RectF& btn_rc,
                                       std::wstring_view label,
                                       ButtonVisualStyle style,
                                       bool enabled,
                                       bool btn_hov,
                                       bool btn_prs) {
        const D2D1_ROUNDED_RECT btn_rr = D2D1::RoundedRect(
            D2D1::RectF(btn_rc.left, btn_rc.top, btn_rc.right, btn_rc.bottom),
            qs_style::kButtonRadiusDip,
            qs_style::kButtonRadiusDip);

        ColorRgba bg_col{0.0f, 0.0f, 0.0f, 0.0f};
        ColorRgba fg_col = ctx.brushes->GetBrushColor(
            enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled);

        if (!enabled) {
            bg_col = is_dark_theme
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.05f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.035f};
        } else if (style == ButtonVisualStyle::Accent) {
            bg_col = btn_prs
                ? ctx.brushes->GetBrushColor(ThemeBrushRole::AccentDark)
                : (btn_hov
                       ? LerpColor(
                             ctx.brushes->GetBrushColor(ThemeBrushRole::Accent),
                             ctx.brushes->GetBrushColor(ThemeBrushRole::AccentLight),
                             0.45f)
                       : ctx.brushes->GetBrushColor(ThemeBrushRole::Accent));
            fg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText);
        } else if (style == ButtonVisualStyle::Danger) {
            bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Danger)
                         .WithAlpha(btn_prs ? 0.88f : (btn_hov ? 0.96f : 0.84f));
            fg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::White);
        } else {
            // Standard style: Fill-only tonal separation (zero DrawRoundedRectangle in list loop)
            bg_col = qs_style::ResolveCircleOffFill(is_dark_theme, btn_hov, btn_prs, 1.0f);
        }

        bg_col.a *= op;
        fg_col.a *= op;

        if (bg_col.a > 0.005f) {
            if (auto* b = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
                ctx.dc->FillRoundedRectangle(btn_rr, b);
            }
        }
        if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg_col)) {
            const float y_off = (btn_prs && enabled) ? 0.5f : 0.0f;
            if (auto bl = ctx.brushes->CreateTextLayout(
                    label, btn_caption_fmt, (std::max)(20.0f, btn_rc.Width() - 8.0f), btn_rc.Height(), true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(btn_rc.left + 4.0f, btn_rc.top + y_off),
                    bl.Get(),
                    fg_br,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    };

    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.devices.size(); ++i) {
        const BluetoothDeviceEntry& dev = snapshot_.devices[i];
        const float row_h = GetRowHeightForEntry(dev);
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        cursor_y += row_h + kRowGapDip;

        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const bool is_paired_disconnected = (dev.is_paired && !dev.is_connected);
        const bool is_expanded =
            dev.is_connected ||
            (is_paired_disconnected && !selected_device_id_.empty() && dev.id == selected_device_id_);
        const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == i);

        // 2a. Wi-Fi style frameless device row (transparent at rest, soft surface on connected/expanded)
        if (dev.is_connected) {
            qs_style::PaintFramelessRowBackground(
                ctx.dc, ctx.brushes, row_rc, true, is_hovered, is_pressed, op, 6.0f, 0.65f);
            const RectF header_band = RectF::FromXYWH(row_rc.left, row_rc.top, row_rc.Width(), kCollapsedRowHeightDip);
            qs_style::PaintRowAccentIndicator(ctx.dc, ctx.brushes, header_band, op);
        } else if (is_paired_disconnected) {
            qs_style::PaintFramelessRowBackground(
                ctx.dc, ctx.brushes, row_rc, is_expanded, is_hovered, is_pressed, op, 6.0f, 0.85f);
        } else {
            qs_style::PaintFramelessRowBackground(
                ctx.dc, ctx.brushes, row_rc, false, is_hovered, is_pressed, op, 6.0f);
        }

        // Left category glyph (18 DIP): Accent (connected) / TextPrimary (paired) / TextSecondary (available)
        const RectF icon_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top, 28.0f, kCollapsedRowHeightDip);
        ID2D1SolidColorBrush* icon_br = text_secondary;
        if (dev.is_connected && accent_brush != nullptr) {
            icon_br = accent_brush;
        } else if (dev.is_paired) {
            icon_br = text_primary;
        }
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc, SelectCategoryGlyph(dev.category), icon_rc, icon_br, 18.0f);
        }

        // Right-side Top Header Indicator:
        // - Connected: Peripheral Battery Badge ONLY when dev.is_connected && dev.battery_percent.has_value()
        // - Paired Disconnected: ChevronUp / ChevronDown (12 DIP in TextSecondary at row_rc.right - 26.0f)
        // - Unpaired Available: Always-visible subtle "配对" / "Pair" pill when !busy
        float right_reserved_dip = 12.0f;
        if (dev.is_connected && dev.battery_percent.has_value()) {
            const uint8_t pct = (std::min)(uint8_t{100}, *dev.battery_percent);
            const std::wstring pct_str = std::format(L"{}%", pct);
            ID2D1SolidColorBrush* bat_br = (pct <= 15)
                ? mod_brush(ThemeBrushRole::Warning)
                : text_secondary;

            float measured_pct_w = 26.0f;
            if (bat_br != nullptr) {
                if (auto bat_layout = ctx.brushes->CreateTextLayout(
                        pct_str, TextFormatRole::Caption, 40.0f, kCollapsedRowHeightDip, false)) {
                    bat_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(bat_layout->GetMetrics(&tm))) {
                        measured_pct_w = (std::max)(14.0f, std::ceil(tm.width));
                    }
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(row_rc.right - 10.0f - 40.0f, row_rc.top),
                        bat_layout.Get(),
                        bat_br);
                }
                const float bat_icon_x = row_rc.right - 10.0f - measured_pct_w - 4.0f - 16.0f;
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    SelectPeripheralBatteryGlyph(pct),
                    RectF::FromXYWH(bat_icon_x, row_rc.top, 16.0f, kCollapsedRowHeightDip),
                    bat_br,
                    14.0f);
            }
            right_reserved_dip = 10.0f + measured_pct_w + 4.0f + 16.0f + 8.0f;
        } else if (is_paired_disconnected) {
            if (text_secondary != nullptr) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    is_expanded ? FluentIconGlyph::ChevronUp : FluentIconGlyph::ChevronDown,
                    RectF::FromXYWH(row_rc.right - 26.0f, row_rc.top, 16.0f, kCollapsedRowHeightDip),
                    text_secondary,
                    12.0f);
            }
            right_reserved_dip = 32.0f;
        } else if (!dev.is_paired && !busy) {
            const std::wstring_view pair_label = TrZhEn(L"配对", L"Pair");
            const RectF pill_rc = RectF::FromXYWH(
                row_rc.right - 56.0f,
                row_rc.top + (kCollapsedRowHeightDip - 24.0f) * 0.5f,
                46.0f,
                24.0f);
            const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom), 7.0f, 7.0f);
            if (auto* pill_br = ctx.brushes->GetOrCreateSolidBrush(
                    qs_style::ResolveCardFill(is_dark_theme, is_hovered, is_pressed, op))) {
                ctx.dc->FillRoundedRectangle(pill_rr, pill_br);
            }
            ID2D1SolidColorBrush* pill_fg = is_hovered ? text_primary : text_secondary;
            if (pill_fg != nullptr) {
                if (auto pl = ctx.brushes->CreateTextLayout(
                        pair_label, TextFormatRole::Caption, pill_rc.Width(), pill_rc.Height(), false)) {
                    pl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(pill_rc.left, pill_rc.top), pl.Get(), pill_fg);
                }
            }
            right_reserved_dip = 64.0f;
        }

        // Device Name (strictly regular weight in list rows, comfortable breathing room)
        const float text_x = row_rc.left + 46.0f;
        const float text_w = (std::max)(60.0f, row_rc.right - right_reserved_dip - text_x);
        const std::wstring_view display_name = dev.name.empty()
            ? TrZhEn(L"未知设备", L"Unknown device")
            : std::wstring_view(dev.name);

        if (text_primary != nullptr) {
            auto nl = list_title_fmt != nullptr
                ? ctx.brushes->CreateTextLayout(display_name, list_title_fmt, text_w, 22.0f, true)
                : ctx.brushes->CreateTextLayout(display_name, TextFormatRole::Body, text_w, 22.0f, true);
            if (nl) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 7.0f), nl.Get(), text_primary);
            }
        }

        // Subtitle (busy action text -> Connected -> Paired -> Available)
        std::wstring_view sub_str;
        const bool is_this_dev_busy =
            (!snapshot_.busy_device_id.empty() &&
             snapshot_.busy_device_id == dev.id &&
             !snapshot_.busy_action_text.empty());
        if (is_this_dev_busy) {
            sub_str = snapshot_.busy_action_text;
        } else if (dev.is_connected) {
            sub_str = TrZhEn(L"已连接", L"Connected");
        } else if (dev.is_paired) {
            sub_str = TrZhEn(L"已配对", L"Paired");
        } else {
            sub_str = TrZhEn(L"可配对", L"Available");
        }

        ID2D1SolidColorBrush* sub_br =
            (!is_this_dev_busy && dev.is_connected && accent_brush != nullptr)
                ? accent_brush
                : text_secondary;
        if (sub_br != nullptr) {
            auto sl = list_sub_fmt != nullptr
                ? ctx.brushes->CreateTextLayout(sub_str, list_sub_fmt, text_w, 18.0f, true)
                : ctx.brushes->CreateTextLayout(sub_str, TextFormatRole::Caption, text_w, 18.0f, true);
            if (sl) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 31.0f), sl.Get(), sub_br);
            }
        }

        // 2b. Expanded Inline Action Strip (permanently shown on Connected cards; toggle-shown on Paired cards)
        if (is_expanded) {
            const float sep_y = LayoutEngine::SnapDipToPixel(row_rc.top + 54.0f, ctx.dpi);
            ID2D1SolidColorBrush* sep_br = dev.is_connected
                ? mod_brush(ThemeBrushRole::Accent, 0.18f)
                : mod_brush(ThemeBrushRole::BorderSubtle, 0.55f);
            if (sep_br != nullptr) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(row_rc.left + 12.0f, sep_y),
                    D2D1::Point2F(row_rc.right - 12.0f, sep_y),
                    sep_br,
                    1.0f);
            }

            RectF primary_rc{};
            RectF unpair_rc{};
            ComputeCardActionRects(row_rc, is_en, primary_rc, unpair_rc);

            const bool pri_hov =
                !busy && hovered_action_.has_value() &&
                hovered_action_->row_index == i && hovered_action_->kind == InlineActionKind::Primary;
            const bool pri_prs =
                !busy && pressed_action_.has_value() &&
                pressed_action_->row_index == i && pressed_action_->kind == InlineActionKind::Primary;

            const bool unp_hov =
                !busy && hovered_action_.has_value() &&
                hovered_action_->row_index == i && hovered_action_->kind == InlineActionKind::Unpair;
            const bool unp_prs =
                !busy && pressed_action_.has_value() &&
                pressed_action_->row_index == i && pressed_action_->kind == InlineActionKind::Unpair;

            const std::wstring_view primary_label = dev.is_connected
                ? TrZhEn(L"断开连接", L"Disconnect")
                : TrZhEn(L"连接", L"Connect");
            const ButtonVisualStyle primary_style = dev.is_connected
                ? ButtonVisualStyle::Standard
                : ButtonVisualStyle::Accent;

            const bool is_confirming_this = (!confirming_unpair_id_.empty() && confirming_unpair_id_ == dev.id);
            const std::wstring_view unpair_label = is_confirming_this
                ? TrZhEn(L"确认删除?", L"Confirm?")
                : TrZhEn(L"取消配对", L"Unpair");
            const ButtonVisualStyle unpair_style = is_confirming_this
                ? ButtonVisualStyle::Danger
                : ButtonVisualStyle::Standard;

            const bool show_primary_action = dev.is_connected || dev.CanManualConnect();
            if (show_primary_action) {
                draw_inline_card_button(primary_rc, primary_label, primary_style, !busy, pri_hov, pri_prs);
            }
            draw_inline_card_button(unpair_rc, unpair_label, unpair_style, !busy, unp_hov, unp_prs);
        }
    }

    ctx.dc->PopAxisAlignedClip();

    // Unified Modern Scrollbar
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 1.0f) {
        scrollbar_.Paint(
            ctx,
            GetScrollbarTrackRectLocal(),
            GetTotalListContentHeight(),
            vp.Height(),
            scroll_offset_y_,
            GetLocalBounds().Width(),
            ui::ScrollbarStyle::kFlyoutRightInsetDip);
    }
}

void BluetoothSubView::OnPaintOverlay(const PaintContext& ctx) {
    if (!ctx.IsValid() || !refresh_spin_active_ || !refresh_btn_ || !refresh_btn_->IsVisible() ||
        HasActivePairingModal()) {
        return;
    }

    const RectF btn_rc = refresh_btn_->GetBounds();
    if (btn_rc.IsEmpty()) {
        return;
    }

    ColorRgba col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
    col.a *= ctx.accumulated_opacity;
    ID2D1SolidColorBrush* spin_br = ctx.brushes->GetOrCreateSolidBrush(col);
    if (spin_br == nullptr) {
        return;
    }

    const PointF center = btn_rc.Center();
    const RectF icon_rc = RectF::FromXYWH(center.x - 7.0f, center.y - 7.0f, 14.0f, 14.0f);

    D2D1_MATRIX_3X2_F old_xf{};
    ctx.dc->GetTransform(&old_xf);
    const D2D1_MATRIX_3X2_F rot_xf =
        D2D1::Matrix3x2F::Rotation(refresh_spin_deg_, D2D1::Point2F(center.x, center.y)) *
        old_xf;
    ctx.dc->SetTransform(rot_xf);

    ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Refresh, icon_rc, spin_br, 14.0f);

    ctx.dc->SetTransform(old_xf);
}

CursorType BluetoothSubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (HasActivePairingModal()) {
        return CursorType::Arrow;
    }
    if (CanToggleRadioSwitch() && GetToggleSwitchRectLocal().Contains(local_pos_dip)) {
        return CursorType::Hand;
    }
    const bool busy = IsDeviceInteractionBusy();
    if (const auto act_hit = HitTestInlineActionButton(local_pos_dip); act_hit.has_value()) {
        return busy ? CursorType::Arrow : CursorType::Hand;
    }
    if (const auto row_hit = HitTestDeviceRow(local_pos_dip); row_hit.has_value() &&
        *row_hit < snapshot_.devices.size()) {
        const BluetoothDeviceEntry& dev = snapshot_.devices[*row_hit];
        if ((dev.is_paired && !dev.is_connected) || (!dev.is_paired && !busy)) {
            return CursorType::Hand;
        }
    }
    return CursorType::Arrow;
}

std::wstring BluetoothSubView::GetTooltipTextAt(PointF local_pos_dip) const {
    if (!HasActivePairingModal() && !snapshot_.status_message.empty()) {
        const RectF st_rc = GetHeaderStatusRectLocal();
        if (st_rc.Contains(local_pos_dip)) {
            bool truncated = false;
            if (const WidgetHost* host = GetHost(); host != nullptr && host->GetBrushes() != nullptr) {
                if (auto tl = host->GetBrushes()->CreateTextLayout(
                        snapshot_.status_message,
                        TextFormatRole::Caption,
                        4096.0f,
                        kHeaderHeightDip,
                        false)) {
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tl->GetMetrics(&tm))) {
                        truncated = (tm.widthIncludingTrailingWhitespace > st_rc.Width() - 1.5f);
                    }
                }
            } else {
                truncated = (static_cast<float>(snapshot_.status_message.size()) * 7.5f > st_rc.Width());
            }
            if (truncated) {
                return snapshot_.status_message;
            }
        }
    }
    return Widget::GetTooltipTextAt(local_pos_dip);
}

RectF BluetoothSubView::GetScrollbarTrackRectLocal() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        GetLocalBounds().Width(), vp.top + 2.0f, vp.bottom - 2.0f);
}

void BluetoothSubView::RefreshHoverState(PointF local_pt) {
    const bool sb_hov_changed =
        scrollbar_.UpdateHover(GetMaxScrollY() > 1.0f, GetScrollbarTrackRectLocal(), local_pt);
    const bool sw_hov = CanToggleRadioSwitch() && GetToggleSwitchRectLocal().Contains(local_pt);
    const bool busy = IsDeviceInteractionBusy();
    const auto raw_act_hit = scrollbar_.hovered ? std::nullopt : HitTestInlineActionButton(local_pt);
    const std::optional<InlineActionHit> act_hov = (!busy && raw_act_hit.has_value())
        ? raw_act_hit
        : std::nullopt;

    std::optional<size_t> row_hov;
    if (!scrollbar_.hovered && !raw_act_hit.has_value()) {
        if (const auto hit = HitTestDeviceRow(local_pt); hit.has_value() && *hit < snapshot_.devices.size()) {
            const BluetoothDeviceEntry& dev = snapshot_.devices[*hit];
            if ((dev.is_paired && !dev.is_connected) || (!dev.is_paired && !busy)) {
                row_hov = hit;
            }
        }
    }

    if (sb_hov_changed || sw_hov != switch_hovered_ || act_hov != hovered_action_ || row_hov != hovered_index_) {
        switch_hovered_ = sw_hov;
        hovered_action_ = act_hov;
        hovered_index_ = row_hov;
        Invalidate();
    }
}

void BluetoothSubView::OnMouseMove(MouseEvent& event) {
    if (HasActivePairingModal()) {
        event.handled = true;
        return;
    }
    const RectF vp = GetListViewportRectLocal();
    bool sb_changed = false;
    if (scrollbar_.HandleMouseMove(
            GetScrollbarTrackRectLocal(),
            GetTotalListContentHeight(),
            vp.Height(),
            event.local_pos_dip,
            scroll_offset_y_,
            &sb_changed)) {
        if (sb_changed) {
            Invalidate();
        }
        event.handled = true;
        return;
    }
    RefreshHoverState(event.local_pos_dip);
}

void BluetoothSubView::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (scrollbar_.hovered || switch_hovered_ || switch_pressed_ ||
        hovered_action_.has_value() || pressed_action_.has_value() ||
        hovered_index_.has_value() || pressed_index_.has_value()) {
        scrollbar_.hovered = false;
        switch_hovered_ = false;
        switch_pressed_ = false;
        hovered_action_.reset();
        pressed_action_.reset();
        hovered_index_.reset();
        pressed_index_.reset();
        Invalidate();
    }
}

void BluetoothSubView::OnMouseCaptureLost() {
    if (scrollbar_.dragging || switch_pressed_ || pressed_action_.has_value() || pressed_index_.has_value()) {
        scrollbar_.dragging = false;
        switch_pressed_ = false;
        pressed_action_.reset();
        pressed_index_.reset();
        Invalidate();
    }
}

void BluetoothSubView::OnMouseDown(MouseEvent& event) {
    if (HasActivePairingModal()) {
        event.handled = true;
        return;
    }
    if (event.button != MouseButton::Left) {
        if (!confirming_unpair_id_.empty()) {
            confirming_unpair_id_.clear();
            Invalidate();
        }
        return;
    }

    if (GetMaxScrollY() > 1.0f) {
        const RectF vp = GetListViewportRectLocal();
        if (scrollbar_.HandleMouseDown(
                GetScrollbarTrackRectLocal(),
                GetTotalListContentHeight(),
                vp.Height(),
                event.local_pos_dip,
                scroll_offset_y_)) {
            confirming_unpair_id_.clear();
            pressed_action_.reset();
            pressed_index_.reset();
            CaptureMouse();
            Invalidate();
            event.handled = true;
            return;
        }
    }

    if (GetToggleSwitchRectLocal().Contains(event.local_pos_dip)) {
        confirming_unpair_id_.clear();
        if (CanToggleRadioSwitch()) {
            switch_pressed_ = true;
            CaptureMouse();
        }
        Invalidate();
        event.handled = true;
        return;
    }

    const bool busy = IsDeviceInteractionBusy();
    if (const auto act_hit = HitTestInlineActionButton(event.local_pos_dip); act_hit.has_value()) {
        if (!confirming_unpair_id_.empty() && act_hit->row_index < snapshot_.devices.size()) {
            const std::wstring& hit_id = snapshot_.devices[act_hit->row_index].id;
            if (act_hit->kind != InlineActionKind::Unpair || hit_id != confirming_unpair_id_) {
                confirming_unpair_id_.clear();
            }
        }
        if (!busy) {
            pressed_action_ = act_hit;
            CaptureMouse();
        }
        Invalidate();
        event.handled = true;
        return;
    }

    bool dirty = false;
    if (!confirming_unpair_id_.empty()) {
        confirming_unpair_id_.clear();
        dirty = true;
    }

    const auto hit = HitTestDeviceRow(event.local_pos_dip);
    if (hit.has_value() && *hit < snapshot_.devices.size()) {
        const BluetoothDeviceEntry& dev = snapshot_.devices[*hit];
        if ((dev.is_paired && !dev.is_connected) || (!dev.is_paired && !busy)) {
            pressed_index_ = hit;
            CaptureMouse();
            dirty = true;
        }
        if (dirty) {
            Invalidate();
        }
        event.handled = true;
        return;
    }

    if (dirty) {
        Invalidate();
    }
}

void BluetoothSubView::OnMouseUp(MouseEvent& event) {
    if (HasActivePairingModal()) {
        event.handled = true;
        return;
    }
    if (event.button != MouseButton::Left) {
        return;
    }

    if (scrollbar_.HandleMouseUp(GetMaxScrollY() > 1.0f, GetScrollbarTrackRectLocal(), event.local_pos_dip)) {
        ReleaseMouseCapture();
        RefreshHoverState(event.local_pos_dip);
        Invalidate();
        event.handled = true;
        return;
    }

    if (switch_pressed_) {
        switch_pressed_ = false;
        ReleaseMouseCapture();
        if (CanToggleRadioSwitch() &&
            GetToggleSwitchRectLocal().Contains(event.local_pos_dip) &&
            ctx_.bluetoothService != nullptr) {
            ctx_.bluetoothService->ToggleEnabledAsync();
        }
        RefreshHoverState(event.local_pos_dip);
        Invalidate();
        event.handled = true;
        return;
    }

    if (pressed_action_.has_value()) {
        const InlineActionHit pressed = *pressed_action_;
        pressed_action_.reset();
        ReleaseMouseCapture();

        const auto released = HitTestInlineActionButton(event.local_pos_dip);
        const bool busy = IsDeviceInteractionBusy();
        if (!busy &&
            released.has_value() &&
            *released == pressed &&
            pressed.row_index < snapshot_.devices.size() &&
            ctx_.bluetoothService != nullptr) {
            const BluetoothDeviceEntry& dev = snapshot_.devices[pressed.row_index];
            if (dev.is_paired) {
                if (pressed.kind == InlineActionKind::Primary) {
                    confirming_unpair_id_.clear();
                    if (dev.is_connected) {
                        ctx_.bluetoothService->DisconnectDeviceAsync(dev.id);
                    } else if (dev.CanManualConnect()) {
                        ctx_.bluetoothService->ConnectDeviceAsync(dev.id);
                    }
                } else if (pressed.kind == InlineActionKind::Unpair) {
                    if (confirming_unpair_id_ != dev.id) {
                        confirming_unpair_id_ = dev.id;
                    } else {
                        const std::wstring target_id = dev.id;
                        confirming_unpair_id_.clear();
                        if (selected_device_id_ == target_id) {
                            selected_device_id_.clear();
                        }
                        ctx_.bluetoothService->UnpairDeviceAsync(target_id);
                        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
                    }
                }
            }
        }
        RefreshHoverState(event.local_pos_dip);
        Invalidate();
        event.handled = true;
        return;
    }

    if (pressed_index_.has_value()) {
        const size_t idx = *pressed_index_;
        pressed_index_.reset();
        ReleaseMouseCapture();

        const auto act_at_up = HitTestInlineActionButton(event.local_pos_dip);
        const auto released = act_at_up.has_value()
            ? std::nullopt
            : HitTestDeviceRow(event.local_pos_dip);
        const bool busy = IsDeviceInteractionBusy();

        if (released.has_value() && *released == idx && idx < snapshot_.devices.size()) {
            const BluetoothDeviceEntry& dev = snapshot_.devices[idx];
            confirming_unpair_id_.clear();
            if (!dev.is_paired) {
                if (!busy && ctx_.bluetoothService != nullptr) {
                    selected_device_id_.clear();
                    ctx_.bluetoothService->PairDeviceAsync(dev.id);
                }
            } else if (!dev.is_connected) {
                if (selected_device_id_ == dev.id) {
                    selected_device_id_.clear();
                } else {
                    selected_device_id_ = dev.id;
                }
                scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
                EnsureExpandedRowVisible();
            }
        }
        RefreshHoverState(event.local_pos_dip);
        Invalidate();
        event.handled = true;
    }
}

void BluetoothSubView::OnMouseWheel(MouseEvent& event) {
    if (HasActivePairingModal()) {
        event.handled = true;
        return;
    }
    bool dirty = false;
    if (!confirming_unpair_id_.empty()) {
        confirming_unpair_id_.clear();
        dirty = true;
    }
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        const float next = std::clamp(scroll_offset_y_ - event.wheel_delta * 38.0f, 0.0f, max_scroll);
        if (std::abs(next - scroll_offset_y_) > 0.1f) {
            scroll_offset_y_ = next;
            RefreshHoverState(event.local_pos_dip);
            dirty = true;
        }
        event.handled = true;
    }
    if (dirty) {
        Invalidate();
    }
}

void BluetoothSubView::OnKeyDown(KeyEvent& event) {
    if (HasActivePairingModal()) {
        if (pairing_modal_) {
            pairing_modal_->OnKeyDown(event);
        }
        return;
    }

    if (event.virtual_key == VK_ESCAPE) {
        if (!confirming_unpair_id_.empty()) {
            confirming_unpair_id_.clear();
            Invalidate();
            event.handled = true;
            return;
        }
        if (snapshot_.pairing_in_progress && ctx_.bluetoothService != nullptr) {
            ctx_.bluetoothService->CancelActivePairing();
            event.handled = true;
            return;
        }
        if (!selected_device_id_.empty()) {
            selected_device_id_.clear();
            Invalidate();
            event.handled = true;
            return;
        }
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if (!snapshot_.enabled || !snapshot_.supported || snapshot_.devices.empty()) {
        return;
    }

    const size_t count = snapshot_.devices.size();
    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
        size_t next = 0;
        if (hovered_index_.has_value() && *hovered_index_ < count) {
            next = (event.virtual_key == VK_UP)
                       ? ((*hovered_index_ + count - 1) % count)
                       : ((*hovered_index_ + 1) % count);
        }
        hovered_index_ = next;
        const RectF vp = GetListViewportRectLocal();
        float row_top = vp.top - scroll_offset_y_;
        float row_h = kCollapsedRowHeightDip;
        for (size_t i = 0; i <= next && i < count; ++i) {
            row_h = GetRowHeightForEntry(snapshot_.devices[i]);
            if (i < next) {
                row_top += row_h + kRowGapDip;
            }
        }
        if (row_top + row_h > vp.bottom) {
            scroll_offset_y_ = std::clamp(scroll_offset_y_ + (row_top + row_h - vp.bottom), 0.0f, GetMaxScrollY());
        } else if (row_top < vp.top) {
            scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - row_top), 0.0f, GetMaxScrollY());
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) &&
        hovered_index_.has_value() && *hovered_index_ < count) {
        const BluetoothDeviceEntry& dev = snapshot_.devices[*hovered_index_];
        confirming_unpair_id_.clear();
        const bool busy = IsDeviceInteractionBusy();
        if (!dev.is_paired) {
            if (!busy && ctx_.bluetoothService != nullptr) {
                selected_device_id_.clear();
                ctx_.bluetoothService->PairDeviceAsync(dev.id);
            }
        } else if (dev.is_connected) {
            if (!busy && ctx_.bluetoothService != nullptr) {
                ctx_.bluetoothService->DisconnectDeviceAsync(dev.id);
            }
        } else if (selected_device_id_ == dev.id) {
            if (!busy && ctx_.bluetoothService != nullptr) {
                ctx_.bluetoothService->ConnectDeviceAsync(dev.id);
            }
        } else {
            selected_device_id_ = dev.id;
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
            EnsureExpandedRowVisible();
        }
        Invalidate();
        event.handled = true;
    }
}

} // namespace liteshell::modules
