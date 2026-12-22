#include "os/pch.h"
#include "BluetoothSubView.h"
#include "QuickSettingsStyle.h"
#include "core/bus/EventBus.h"
#include "os/system/GlobalMemoryGuard.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

namespace {

constexpr uint64_t kCopiedFeedbackDurationMs = 1500ull;

} // namespace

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
        ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::AccentTextFill);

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
        if (event.virtual_key == VK_TAB) {
            std::vector<Widget*> stops;
            if (owner_->pin_edit_ && owner_->pin_edit_->IsVisible() && owner_->pin_edit_->IsEnabled()) {
                stops.push_back(owner_->pin_edit_.get());
            }
            if (owner_->modal_accept_btn_ && owner_->modal_accept_btn_->IsVisible() && owner_->modal_accept_btn_->IsEnabled()) {
                stops.push_back(owner_->modal_accept_btn_.get());
            }
            if (owner_->modal_cancel_btn_ && owner_->modal_cancel_btn_->IsVisible() && owner_->modal_cancel_btn_->IsEnabled()) {
                stops.push_back(owner_->modal_cancel_btn_.get());
            }
            if (!stops.empty()) {
                Widget* cur = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
                const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
                size_t next_idx = forward ? 0 : (stops.size() - 1);
                for (size_t i = 0; i < stops.size(); ++i) {
                    if (stops[i] == cur) {
                        next_idx = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                        break;
                    }
                }
                stops[next_idx]->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_ESCAPE) {
            owner_->SubmitPairingCancel();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN) {
            Widget* cur = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
            if (cur == owner_->modal_cancel_btn_.get()) {
                owner_->SubmitPairingCancel();
                event.handled = true;
                return;
            }
            const BluetoothPairingMode mode = owner_->snapshot_.pairing_prompt.mode;
            if (mode == BluetoothPairingMode::ConfirmPinMatch ||
                mode == BluetoothPairingMode::ProvidePin) {
                owner_->SubmitPairingAccept();
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_BACK ||
            event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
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
        if (view_mode_ == ViewMode::DeviceDetails) {
            SwitchViewMode(ViewMode::DeviceList, true);
            return;
        }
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

    file_transfer_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"蓝牙传文件", L"File transfer"),
        ButtonVisualStyle::Subtle);
    file_transfer_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    file_transfer_btn_->SetTextFormatRole(TextFormatRole::Caption);
    file_transfer_btn_->SetCornerRadius(6.0f);
    file_transfer_btn_->SetPadding(ThicknessF{8.0f, 4.0f});
    file_transfer_btn_->MutableLayoutConstraint().min_height_dip = 28.0f;
    file_transfer_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        confirming_unpair_id_.clear();
        os::LaunchRequest req{};
        req.target = L"fsquirt.exe";
        req.kind = os::LaunchTargetKind::Win32App;
        ProcessLauncher::LaunchAsync(std::move(req));
        if (on_external_settings_) {
            on_external_settings_();
        }
    });

    hardware_devices_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"硬件与设备", L"Hardware & devices"),
        ButtonVisualStyle::Subtle);
    hardware_devices_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    hardware_devices_btn_->SetTextFormatRole(TextFormatRole::Caption);
    hardware_devices_btn_->SetCornerRadius(6.0f);
    hardware_devices_btn_->SetPadding(ThicknessF{8.0f, 4.0f});
    hardware_devices_btn_->MutableLayoutConstraint().min_height_dip = 28.0f;
    hardware_devices_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        confirming_unpair_id_.clear();
        if (ctx_.eventBus != nullptr) {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.settingsTab = events::SettingsTargetTab::Display;
            if (WidgetHost* host = GetHost(); host != nullptr && host->GetHwnd() != nullptr) {
                ev.anchorMonitor = ::MonitorFromWindow(host->GetHwnd(), MONITOR_DEFAULTTONEAREST);
            }
            ctx_.eventBus->Publish(ev);
        }
        if (on_external_settings_) {
            on_external_settings_();
        }
    });

    copy_all_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"复制全部", L"Copy all"),
        ButtonVisualStyle::Subtle);
    copy_all_btn_->SetContentLayout(ButtonContentLayout::IconAndTextHorizontal);
    copy_all_btn_->SetIconGlyph(FluentIconGlyph::Copy, 13.0f);
    copy_all_btn_->SetIconTextGap(6.0f);
    copy_all_btn_->SetTextFormatRole(TextFormatRole::Caption);
    copy_all_btn_->SetCornerRadius(6.0f);
    copy_all_btn_->SetPadding(ThicknessF{8.0f, 4.0f});
    copy_all_btn_->MutableLayoutConstraint().min_height_dip = 28.0f;
    copy_all_btn_->SetVisible(false);
    copy_all_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        CopyAllDeviceDetails();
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
    AddChild(file_transfer_btn_);
    AddChild(hardware_devices_btn_);
    AddChild(copy_all_btn_);
    AddChild(pairing_modal_); // Last child so modal scrim & controls paint and hit-test on top
}

BluetoothSubView::~BluetoothSubView() {
    if (WidgetHost* host = GetHost()) {
        if (refresh_spin_anim_handle_ != kInvalidAnimationHandle) {
            host->GetAnimations().Cancel(refresh_spin_anim_handle_);
            refresh_spin_anim_handle_ = kInvalidAnimationHandle;
        }
        if (copied_anim_handle_ != kInvalidAnimationHandle) {
            host->GetAnimations().Cancel(copied_anim_handle_);
            copied_anim_handle_ = kInvalidAnimationHandle;
        }
        host->GetAnimations().CancelByOwnerTag(reinterpret_cast<uint64_t>(this), false);
    }
}

void BluetoothSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.bluetoothService != nullptr) {
        UpdateSnapshot(ctx_.bluetoothService->GetSnapshot());
    } else {
        UpdateModeChrome();
    }
}

void BluetoothSubView::OnSubViewShown() {
    subview_active_ = true;
    view_mode_ = ViewMode::DeviceList;
    details_device_id_.clear();
    ClearCopiedFeedback(false);
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    scrollbar_.Reset();
    hovered_action_.reset();
    pressed_action_.reset();
    hovered_index_.reset();
    pressed_index_.reset();
    right_pressed_index_.reset();
    selected_device_id_.clear();
    confirming_unpair_id_.clear();
    switch_hovered_ = false;
    switch_pressed_ = false;

    UpdateModeChrome();
    ArrangeFooterButton();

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
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    scrollbar_.Reset();
    StopRefreshSpinAnimation();
    ClearCopiedFeedback(false);

    view_mode_ = ViewMode::DeviceList;
    details_device_id_.clear();
    hovered_action_.reset();
    pressed_action_.reset();
    hovered_index_.reset();
    pressed_index_.reset();
    right_pressed_index_.reset();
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
    UpdateModeChrome();
    ArrangeFooterButton();
    if (pairing_modal_) {
        pairing_modal_->SetVisible(false);
    }
    Invalidate();
}

void BluetoothSubView::UpdateSnapshot(const BluetoothSnapshot& snapshot) {
    snapshot_ = snapshot;
    const bool modal_active = HasActivePairingModal();

    if (view_mode_ == ViewMode::DeviceDetails) {
        if (!snapshot_.supported || !snapshot_.enabled || FindDetailsDevice() == nullptr) {
            view_mode_ = ViewMode::DeviceList;
            details_device_id_.clear();
            ClearCopiedFeedback(false);
            scroll_offset_y_ = 0.0f;
            scrollbar_.Reset();
            hovered_index_.reset();
            pressed_index_.reset();
            right_pressed_index_.reset();
        }
    }

    UpdateModeChrome();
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
        right_pressed_index_.reset();
        switch_hovered_ = false;
        switch_pressed_ = false;
    }

    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);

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
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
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
                pin_edit_->RequestFocus(preserve_kb);
            } else if (modal_accept_btn_ && modal_accept_btn_->IsVisible() && modal_accept_btn_->IsEnabled()) {
                modal_accept_btn_->RequestFocus(preserve_kb);
            } else if (modal_cancel_btn_ && modal_cancel_btn_->IsVisible() && modal_cancel_btn_->IsEnabled()) {
                modal_cancel_btn_->RequestFocus(preserve_kb);
            } else if (pairing_modal_ && pairing_modal_->IsVisible()) {
                pairing_modal_->RequestFocus(preserve_kb);
            }
        }
    } else if (modal_just_closed && IsEffectivelyVisible()) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        RequestFocus(preserve_kb);
    }

    Invalidate();
}

void BluetoothSubView::SyncRefreshSpinAnimation() {
    const bool should_spin =
        view_mode_ == ViewMode::DeviceList &&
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
    if (!ui::AnimationScheduler::AreUiAnimationsEnabled()) {
        StopRefreshSpinAnimation();
        return;
    }

    if (refresh_spin_anim_handle_ != kInvalidAnimationHandle) {
        host->GetAnimations().Cancel(refresh_spin_anim_handle_);
        refresh_spin_anim_handle_ = kInvalidAnimationHandle;
    }
    const uint64_t owner_tag = reinterpret_cast<uint64_t>(this);
    const std::weak_ptr<bool> alive_weak = lifetime_token_;
    refresh_spin_anim_handle_ = host->GetAnimations().StartPacedFloat(
        0.0f,
        360.0f,
        900.0f,
        EasingType::Linear,
        6.0f,
        [this, alive_weak](float deg) {
            if (alive_weak.expired()) {
                return;
            }
            refresh_spin_deg_ = deg;
            if (refresh_btn_ && !refresh_btn_->GetBounds().IsEmpty()) {
                InvalidateLocalRect(refresh_btn_->GetBounds().Inflate(4.0f, 4.0f));
            } else {
                Invalidate();
            }
        },
        [this, alive_weak](bool completed_naturally) {
            if (alive_weak.expired()) {
                return;
            }
            refresh_spin_anim_handle_ = kInvalidAnimationHandle;
            if (completed_naturally &&
                view_mode_ == ViewMode::DeviceList &&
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
    if (refresh_spin_anim_handle_ != kInvalidAnimationHandle) {
        if (WidgetHost* host = GetHost()) {
            host->GetAnimations().Cancel(refresh_spin_anim_handle_);
        }
        refresh_spin_anim_handle_ = kInvalidAnimationHandle;
    }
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
    return view_mode_ == ViewMode::DeviceList &&
           snapshot_.supported &&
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

std::wstring BluetoothSubView::ResolveHeaderStatusText() const {
    if (view_mode_ != ViewMode::DeviceList) {
        return {};
    }
    if (!snapshot_.status_message.empty()) {
        return snapshot_.status_message;
    }
    if (snapshot_.radio_busy) {
        return TrZhEnC(L"正在切换...", L"Switching...");
    }
    if (!snapshot_.busy_device_id.empty() && !snapshot_.busy_action_text.empty()) {
        return snapshot_.busy_action_text;
    }
    if (snapshot_.scanning && snapshot_.enabled) {
        return TrZhEnC(L"正在搜索...", L"Searching...");
    }
    if (snapshot_.enabled && snapshot_.discoverable && !snapshot_.local_adapter_name.empty()) {
        return std::wstring(TrZhEn(L"可被发现 \u00B7 ", L"Discoverable \u00B7 ")) +
               snapshot_.local_adapter_name;
    }
    return {};
}

const BluetoothDeviceEntry* BluetoothSubView::FindDetailsDevice() const noexcept {
    if (details_device_id_.empty()) {
        return nullptr;
    }
    for (const auto& dev : snapshot_.devices) {
        if (dev.id == details_device_id_ && dev.is_paired) {
            return &dev;
        }
    }
    return nullptr;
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

FluentIconGlyph BluetoothSubView::SelectPeripheralBatteryGlyph(
    uint8_t battery_percent,
    bool is_charging) noexcept {
    const uint8_t clamped = (std::min)(uint8_t{100}, battery_percent);
    const uint32_t level = (static_cast<uint32_t>(clamped) + 5u) / 10u; // 0..10 (11 levels)
    if (is_charging) {
        return static_cast<FluentIconGlyph>(
            static_cast<wchar_t>(FluentIconGlyph::MobBatteryCharging0) + static_cast<wchar_t>(level));
    }
    if (level >= 10u) {
        return FluentIconGlyph::Battery10; // 0xE83F
    }
    // Segoe Fluent Icons / MDL2 Assets Battery0..Battery9 are contiguous 0xE850..0xE859
    return static_cast<FluentIconGlyph>(
        static_cast<wchar_t>(FluentIconGlyph::Battery0) + static_cast<wchar_t>(level));
}

std::wstring_view BluetoothSubView::ResolveConnectedStatusLabel(
    const BluetoothDeviceEntry& dev) noexcept {
    const bool has_music = HasBluetoothAudioProfile(dev.audio_profiles, BluetoothAudioProfileFlags::Music);
    const bool has_voice = HasBluetoothAudioProfile(dev.audio_profiles, BluetoothAudioProfileFlags::Voice);
    const bool has_le = HasBluetoothAudioProfile(dev.audio_profiles, BluetoothAudioProfileFlags::LeAudio);

    if (has_le) {
        return TrZhEn(L"已连接（LE 音频）", L"Connected (LE Audio)");
    }
    if (has_voice && !has_music) {
        return TrZhEn(L"已连接（仅通话）", L"Connected (Voice only)");
    }
    return TrZhEn(L"已连接", L"Connected");
}

std::wstring_view BluetoothSubView::ResolveAudioProfileDetailLabel(
    const BluetoothDeviceEntry& dev) noexcept {
    const bool has_music = HasBluetoothAudioProfile(dev.audio_profiles, BluetoothAudioProfileFlags::Music);
    const bool has_voice = HasBluetoothAudioProfile(dev.audio_profiles, BluetoothAudioProfileFlags::Voice);
    const bool has_le = HasBluetoothAudioProfile(dev.audio_profiles, BluetoothAudioProfileFlags::LeAudio);

    if (has_le) {
        if (has_voice && has_music) {
            return TrZhEn(L"LE 音频（媒体与通话）", L"LE Audio (Media & Voice)");
        }
        if (has_music) {
            return TrZhEn(L"LE 音频（媒体）", L"LE Audio (Media)");
        }
        if (has_voice) {
            return TrZhEn(L"LE 音频（通话）", L"LE Audio (Voice)");
        }
        return TrZhEn(L"LE 音频", L"LE Audio");
    }
    if (has_voice && has_music) {
        return TrZhEn(L"媒体与通话 (A2DP / HFP)", L"Media & Voice (A2DP / HFP)");
    }
    if (has_music) {
        return TrZhEn(L"媒体音频 (A2DP)", L"Media audio (A2DP)");
    }
    if (has_voice) {
        return TrZhEn(L"通话音频 (HFP)", L"Voice audio (HFP)");
    }
    return {};
}

std::wstring BluetoothSubView::ResolveBatteryRoleShortLabel(
    const BluetoothBatteryReading& reading) {
    switch (reading.role) {
        case BluetoothBatteryRole::Left:
            return TrZhEnC(L"左", L"L");
        case BluetoothBatteryRole::Right:
            return TrZhEnC(L"右", L"R");
        case BluetoothBatteryRole::Case:
            return TrZhEnC(L"仓", L"Case");
        case BluetoothBatteryRole::Primary:
            return TrZhEnC(L"主", L"Main");
        case BluetoothBatteryRole::Internal:
            return TrZhEnC(L"内置", L"Int");
        case BluetoothBatteryRole::Supplementary:
            return TrZhEnC(L"副", L"Aux");
        case BluetoothBatteryRole::Custom:
        default:
            return reading.custom_label.empty() ? TrZhEnC(L"电池", L"Bat") : reading.custom_label;
    }
}

std::wstring BluetoothSubView::ResolveBatteryRoleDetailLabel(
    const BluetoothBatteryReading& reading) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    switch (reading.role) {
        case BluetoothBatteryRole::Left:
            return is_en ? L"Battery (Left)" : L"电量 (左)";
        case BluetoothBatteryRole::Right:
            return is_en ? L"Battery (Right)" : L"电量 (右)";
        case BluetoothBatteryRole::Case:
            return is_en ? L"Battery (Case)" : L"电量 (充电仓)";
        case BluetoothBatteryRole::Primary:
            return is_en ? L"Battery (Main)" : L"电量 (主)";
        case BluetoothBatteryRole::Internal:
            return is_en ? L"Battery (Internal)" : L"电量 (内置)";
        case BluetoothBatteryRole::Supplementary:
            return is_en ? L"Battery (Auxiliary)" : L"电量 (副)";
        case BluetoothBatteryRole::Custom:
        default:
            if (reading.custom_label.empty()) {
                return is_en ? L"Battery" : L"电量";
            }
            return is_en
                ? std::format(L"Battery ({})", reading.custom_label)
                : std::format(L"电量 ({})", reading.custom_label);
    }
}

std::wstring BluetoothSubView::FormatBatteryValueWithCharging(
    const BluetoothBatteryReading& reading) {
    const uint8_t pct = (std::min)(uint8_t{100}, reading.percent);
    if (reading.charging == BluetoothChargingState::Charging) {
        return std::format(L"{}% · {}", pct, TrZhEn(L"充电中", L"Charging"));
    }
    if (reading.charging == BluetoothChargingState::Full) {
        return std::format(L"{}% · {}", pct, TrZhEn(L"已充满", L"Full"));
    }
    return std::format(L"{}%", pct);
}

std::wstring BluetoothSubView::FormatMultiBatterySummary(
    const std::vector<BluetoothBatteryReading>& batteries) {
    std::wstring out;
    for (size_t i = 0; i < batteries.size(); ++i) {
        if (i > 0) {
            out.append(L" · ");
        }
        const auto& b = batteries[i];
        const uint8_t pct = (std::min)(uint8_t{100}, b.percent);
        out.append(ResolveBatteryRoleShortLabel(b));
        out.push_back(L' ');
        out.append(std::format(L"{}%", pct));
        if (b.charging == BluetoothChargingState::Charging) {
            out.append(TrZhEn(L" (充电中)", L" (Charging)"));
        }
    }
    return out;
}

std::wstring_view BluetoothSubView::ResolveCategoryLabel(BluetoothDeviceCategory cat) noexcept {
    switch (cat) {
        case BluetoothDeviceCategory::Audio:
            return TrZhEn(L"音频设备", L"Audio");
        case BluetoothDeviceCategory::Keyboard:
            return TrZhEn(L"键盘", L"Keyboard");
        case BluetoothDeviceCategory::Mouse:
            return TrZhEn(L"鼠标", L"Mouse");
        case BluetoothDeviceCategory::Input:
            return TrZhEn(L"输入设备", L"Input device");
        case BluetoothDeviceCategory::Phone:
            return TrZhEn(L"手机", L"Phone");
        case BluetoothDeviceCategory::Computer:
            return TrZhEn(L"电脑", L"Computer");
        case BluetoothDeviceCategory::Other:
        default:
            return TrZhEn(L"蓝牙设备", L"Bluetooth device");
    }
}

std::wstring_view BluetoothSubView::ResolveTransportModeLabel(const BluetoothDeviceEntry& dev) noexcept {
    if (dev.has_classic && dev.has_ble) {
        return TrZhEn(L"双模 (Classic + BLE)", L"Dual-mode (Classic + BLE)");
    }
    if (dev.is_ble_only || (!dev.has_classic && dev.has_ble)) {
        return TrZhEn(L"低功耗蓝牙 (BLE)", L"Bluetooth Low Energy (BLE)");
    }
    return TrZhEn(L"经典蓝牙", L"Classic Bluetooth");
}

std::wstring BluetoothSubView::FormatBluetoothAddress(uint64_t address) {
    return std::format(
        L"{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
        static_cast<unsigned int>((address >> 40) & 0xFFULL),
        static_cast<unsigned int>((address >> 32) & 0xFFULL),
        static_cast<unsigned int>((address >> 24) & 0xFFULL),
        static_cast<unsigned int>((address >> 16) & 0xFFULL),
        static_cast<unsigned int>((address >> 8) & 0xFFULL),
        static_cast<unsigned int>(address & 0xFFULL));
}

std::vector<BluetoothSubView::DetailPropertyRow> BluetoothSubView::BuildDeviceDetailRows(
    const BluetoothDeviceEntry& dev) const {
    std::vector<DetailPropertyRow> rows;
    rows.reserve(7);

    rows.push_back({
        TrZhEnC(L"设备名称", L"Device name"),
        dev.name.empty() ? TrZhEnC(L"未知设备", L"Unknown device") : dev.name,
    });
    rows.push_back({
        TrZhEnC(L"设备类别", L"Category"),
        std::wstring(ResolveCategoryLabel(dev.category)),
    });
    rows.push_back({
        TrZhEnC(L"连接状态", L"Status"),
        dev.is_connected ? TrZhEnC(L"已连接", L"Connected") : TrZhEnC(L"已配对", L"Paired"),
    });
    if (dev.is_connected) {
        const std::wstring_view audio_prof = ResolveAudioProfileDetailLabel(dev);
        if (!audio_prof.empty()) {
            rows.push_back({
                TrZhEnC(L"音频通道", L"Audio profiles"),
                std::wstring(audio_prof),
            });
        }
    }
    rows.push_back({
        TrZhEnC(L"连接模式", L"Mode"),
        std::wstring(ResolveTransportModeLabel(dev)),
    });
    if (dev.address != 0) {
        rows.push_back({
            TrZhEnC(L"蓝牙地址", L"Bluetooth address"),
            FormatBluetoothAddress(dev.address),
        });
    }
    if (dev.batteries.size() > 1) {
        for (const auto& b : dev.batteries) {
            rows.push_back({
                ResolveBatteryRoleDetailLabel(b),
                FormatBatteryValueWithCharging(b),
            });
        }
    } else if (dev.batteries.size() == 1) {
        rows.push_back({
            TrZhEnC(L"电量", L"Battery"),
            FormatBatteryValueWithCharging(dev.batteries[0]),
        });
    } else if (dev.battery_percent.has_value()) {
        const uint8_t pct = (std::min)(uint8_t{100}, *dev.battery_percent);
        rows.push_back({
            TrZhEnC(L"电量", L"Battery"),
            std::format(L"{}%", pct),
        });
    }
    if (!dev.com_ports.empty()) {
        std::wstring joined;
        for (size_t i = 0; i < dev.com_ports.size(); ++i) {
            if (i > 0) {
                joined.append(L", ");
            }
            joined.append(dev.com_ports[i]);
        }
        rows.push_back({
            TrZhEnC(L"虚拟串口", L"Serial port"),
            std::move(joined),
        });
    }
    return rows;
}

void BluetoothSubView::SwitchViewMode(ViewMode mode, bool restore_focus) {
    view_mode_ = mode;
    if (mode == ViewMode::DeviceList) {
        details_device_id_.clear();
    }
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    scrollbar_.Reset();
    hovered_action_.reset();
    pressed_action_.reset();
    hovered_index_.reset();
    pressed_index_.reset();
    right_pressed_index_.reset();
    confirming_unpair_id_.clear();
    switch_hovered_ = false;
    switch_pressed_ = false;
    ClearCopiedFeedback(false);

    UpdateModeChrome();
    ArrangeFooterButton();
    SyncRefreshSpinAnimation();
    kb_focus_kind_ = (view_mode_ == ViewMode::DeviceDetails) ? KbFocusKind::DetailRow : KbFocusKind::DeviceRow;
    kb_focus_index_ = 0;
    kb_focus_action_ = InlineActionKind::Properties;
    if (restore_focus && IsEffectivelyVisible() && !HasActivePairingModal()) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        RequestFocus(preserve_kb);
    }
    Invalidate();
}

void BluetoothSubView::OpenDeviceDetails(const std::wstring& device_id) {
    if (device_id.empty() || !snapshot_.supported || !snapshot_.enabled) {
        return;
    }
    const bool exists_paired = std::any_of(
        snapshot_.devices.begin(),
        snapshot_.devices.end(),
        [&](const BluetoothDeviceEntry& d) { return d.id == device_id && d.is_paired; });
    if (!exists_paired) {
        return;
    }
    details_device_id_ = device_id;
    SwitchViewMode(ViewMode::DeviceDetails, true);
}

void BluetoothSubView::UpdateModeChrome() {
    const bool modal_active = HasActivePairingModal();
    const bool is_list = (view_mode_ == ViewMode::DeviceList);
    const bool is_details = (view_mode_ == ViewMode::DeviceDetails);

    if (back_btn_) {
        back_btn_->SetEnabled(!modal_active);
    }
    if (refresh_btn_) {
        refresh_btn_->SetVisible(is_list);
        refresh_btn_->SetTooltipText(TrZhEnC(L"刷新蓝牙设备", L"Refresh Bluetooth devices"));
        refresh_btn_->SetEnabled(
            !(modal_active || !is_list || !snapshot_.supported || !snapshot_.enabled ||
              snapshot_.radio_busy || snapshot_.scanning ||
              snapshot_.pairing_in_progress || !snapshot_.busy_device_id.empty()));
    }
    if (file_transfer_btn_) {
        file_transfer_btn_->SetText(TrZhEnC(L"蓝牙传文件", L"File transfer"));
        file_transfer_btn_->SetVisible(is_list);
        file_transfer_btn_->SetEnabled(!modal_active);
    }
    if (hardware_devices_btn_) {
        hardware_devices_btn_->SetText(TrZhEnC(L"硬件与设备", L"Hardware & devices"));
        hardware_devices_btn_->SetVisible(is_list);
        hardware_devices_btn_->SetEnabled(!modal_active);
    }
    if (copy_all_btn_) {
        copy_all_btn_->SetVisible(is_details);
        const bool show_copied = copied_all_ && (::GetTickCount64() < copied_until_tick_ms_);
        if (show_copied) {
            copy_all_btn_->SetText(TrZhEnC(L"已复制", L"Copied"));
            copy_all_btn_->SetIconGlyph(FluentIconGlyph::CheckMark, 13.0f);
        } else {
            copy_all_btn_->SetText(TrZhEnC(L"复制全部", L"Copy all"));
            copy_all_btn_->SetIconGlyph(FluentIconGlyph::Copy, 13.0f);
        }
        const bool can_copy = is_details && !modal_active && (FindDetailsDevice() != nullptr);
        copy_all_btn_->SetEnabled(can_copy);
    }
}

void BluetoothSubView::ShowPairedDeviceContextMenu(const std::wstring& device_id) {
    if (device_id.empty() || HasActivePairingModal()) {
        return;
    }

    WidgetHost* host = GetHost();
    const HWND owner_hwnd = (host != nullptr) ? host->GetHwnd() : nullptr;
    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(host);

    POINT cursor_pt{0, 0};
    ::GetCursorPos(&cursor_pt);

    const std::weak_ptr<bool> alive_weak = lifetime_token_;
    std::vector<ui::PopupMenuItem> items;

    ui::PopupMenuItem props_item{};
    props_item.label = TrZhEnC(L"属性", L"Properties");
    props_item.icon = FluentIconGlyph::Properties;
    props_item.on_invoke = [this, alive_weak, device_id]() {
        if (alive_weak.expired()) {
            return;
        }
        OpenDeviceDetails(device_id);
    };
    items.push_back(std::move(props_item));

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{cursor_pt.x, cursor_pt.y};
    placement.min_width_dip = 124.0f;
    placement.dismiss_other_flyouts = false;
    if (owner_hwnd != nullptr) {
        placement.monitor = ::MonitorFromWindow(owner_hwnd, MONITOR_DEFAULTTONEAREST);
    }

    (void)popup.ShowWithPlacement(
        owner_hwnd,
        placement,
        std::move(items),
        [owner_hwnd, alive_weak]() {
            if (!alive_weak.expired() && owner_hwnd != nullptr && ::IsWindowVisible(owner_hwnd)) {
                ::SetFocus(owner_hwnd);
            }
        });
}

bool BluetoothSubView::CopyTextToClipboard(std::wstring_view text) const noexcept {
    if (text.empty()) {
        return false;
    }
    WidgetHost* host = GetHost();
    const HWND owner_hwnd = (host != nullptr) ? host->GetHwnd() : nullptr;
    ScopedClipboard clip = ScopedClipboard::Open(owner_hwnd);
    if (!clip) {
        return false;
    }
    ::EmptyClipboard();
    ScopedGlobalMem mem(CreateUnicodeTextGlobal(text));
    if (!mem) {
        return false;
    }
    return SetClipboardGlobalData(CF_UNICODETEXT, mem);
}

void BluetoothSubView::CopyAllDeviceDetails() {
    const BluetoothDeviceEntry* dev = FindDetailsDevice();
    if (dev == nullptr) {
        return;
    }
    const auto rows = BuildDeviceDetailRows(*dev);
    if (rows.empty()) {
        return;
    }

    std::wstring all_text;
    for (size_t i = 0; i < rows.size(); ++i) {
        all_text.append(rows[i].label);
        all_text.append(L": ");
        all_text.append(rows[i].value);
        if (i + 1 < rows.size()) {
            all_text.append(L"\r\n");
        }
    }

    if (CopyTextToClipboard(all_text)) {
        copied_row_index_.reset();
        copied_all_ = true;
        copied_until_tick_ms_ = ::GetTickCount64() + kCopiedFeedbackDurationMs;
        UpdateModeChrome();
        ScheduleCopiedFeedbackReset();
        Invalidate();
    }
}

void BluetoothSubView::ScheduleCopiedFeedbackReset() {
    auto* host = GetHost();
    if (host == nullptr) {
        return;
    }
    if (copied_anim_handle_ != kInvalidAnimationHandle) {
        host->GetAnimations().Cancel(copied_anim_handle_);
        copied_anim_handle_ = kInvalidAnimationHandle;
    }
    const std::weak_ptr<bool> alive_weak = lifetime_token_;
    copied_anim_handle_ = host->GetAnimations().StartFloat(
        0.0f,
        1.0f,
        1.0f,
        EasingType::Linear,
        [](float) {},
        [this, alive_weak](bool completed) {
            if (alive_weak.expired()) {
                return;
            }
            copied_anim_handle_ = kInvalidAnimationHandle;
            if (completed) {
                ClearCopiedFeedback(true);
                Invalidate();
            }
        },
        static_cast<float>(kCopiedFeedbackDurationMs),
        reinterpret_cast<uint64_t>(this));
}

void BluetoothSubView::ClearCopiedFeedback(bool update_button) {
    if (copied_anim_handle_ != kInvalidAnimationHandle) {
        if (auto* host = GetHost()) {
            host->GetAnimations().Cancel(copied_anim_handle_);
        }
        copied_anim_handle_ = kInvalidAnimationHandle;
    }
    copied_row_index_.reset();
    copied_all_ = false;
    copied_until_tick_ms_ = 0;
    if (update_button) {
        UpdateModeChrome();
    }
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
    if (dev.is_connected) {
        return dev.HasMultiBattery() ? kExpandedMultiBatteryRowHeightDip : kExpandedRowHeightDip;
    }
    if (dev.is_paired && !selected_device_id_.empty() && dev.id == selected_device_id_) {
        return kExpandedRowHeightDip;
    }
    return kCollapsedRowHeightDip;
}

float BluetoothSubView::GetDetailRowsStartOffsetInContent() const noexcept {
    return kDetailsHeaderCardHeightDip + kDetailDividerHeightDip;
}

float BluetoothSubView::GetTotalListContentHeight() const noexcept {
    if (view_mode_ == ViewMode::DeviceDetails) {
        const BluetoothDeviceEntry* dev = FindDetailsDevice();
        if (dev == nullptr) {
            return 0.0f;
        }
        const auto rows = BuildDeviceDetailRows(*dev);
        float total = kDetailsHeaderCardHeightDip;
        if (!rows.empty()) {
            total += kDetailDividerHeightDip +
                static_cast<float>(rows.size()) * kDetailRowHeightDip +
                static_cast<float>(rows.size() - 1) * kDetailRowGapDip;
        }
        return total;
    }

    if (!snapshot_.supported || !snapshot_.enabled || snapshot_.devices.empty()) {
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
    bool show_primary_action,
    RectF& out_props_rc,
    RectF& out_primary_rc,
    RectF& out_unpair_rc) noexcept {
    const float inner_left = row_rc.left + 12.0f;
    const float inner_right = row_rc.right - 10.0f;
    const float avail_w = (std::max)(120.0f, inner_right - inner_left);
    const float btn_y = row_rc.bottom - 37.0f;
    const float btn_h = 28.0f;
    const float gap = 6.0f;

    float props_w = is_en ? 76.0f : 56.0f;
    float primary_w = is_en ? 84.0f : 76.0f;
    float unpair_w = is_en ? 74.0f : 80.0f;

    if (show_primary_action) {
        const float sum_w = props_w + primary_w + unpair_w;
        const float max_sum = (std::max)(60.0f, avail_w - gap * 2.0f);
        if (sum_w > max_sum && sum_w > 1.0f) {
            const float scale = max_sum / sum_w;
            props_w *= scale;
            primary_w *= scale;
            unpair_w *= scale;
        }
        out_unpair_rc = RectF::FromXYWH(inner_right - unpair_w, btn_y, unpair_w, btn_h);
        out_primary_rc = RectF::FromXYWH(out_unpair_rc.left - gap - primary_w, btn_y, primary_w, btn_h);
        out_props_rc = RectF::FromXYWH(out_primary_rc.left - gap - props_w, btn_y, props_w, btn_h);
    } else {
        const float sum_w = props_w + unpair_w;
        const float max_sum = (std::max)(60.0f, avail_w - gap);
        if (sum_w > max_sum && sum_w > 1.0f) {
            const float scale = max_sum / sum_w;
            props_w *= scale;
            unpair_w *= scale;
        }
        out_unpair_rc = RectF::FromXYWH(inner_right - unpair_w, btn_y, unpair_w, btn_h);
        out_primary_rc = RectF{};
        out_props_rc = RectF::FromXYWH(out_unpair_rc.left - gap - props_w, btn_y, props_w, btn_h);
    }
}

std::optional<BluetoothSubView::InlineActionHit> BluetoothSubView::HitTestInlineActionButton(
    PointF local_pt) const noexcept {
    if (view_mode_ != ViewMode::DeviceList ||
        !snapshot_.enabled || !snapshot_.supported || snapshot_.devices.empty() || HasActivePairingModal()) {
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
        RectF props_rc{};
        RectF primary_rc{};
        RectF unpair_rc{};
        ComputeCardActionRects(row_rc, is_en, show_primary_action, props_rc, primary_rc, unpair_rc);
        if (props_rc.Contains(local_pt)) {
            return InlineActionHit{i, InlineActionKind::Properties};
        }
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
    if (view_mode_ != ViewMode::DeviceList ||
        !snapshot_.enabled || snapshot_.devices.empty() || HasActivePairingModal()) {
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

std::optional<size_t> BluetoothSubView::HitTestDetailRow(PointF local_pt) const noexcept {
    if (view_mode_ != ViewMode::DeviceDetails || HasActivePairingModal()) {
        return std::nullopt;
    }
    const BluetoothDeviceEntry* dev = FindDetailsDevice();
    if (dev == nullptr) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    const auto rows = BuildDeviceDetailRows(*dev);
    if (rows.empty()) {
        return std::nullopt;
    }
    float cursor_y = vp.top - scroll_offset_y_ + GetDetailRowsStartOffsetInContent();
    for (size_t i = 0; i < rows.size(); ++i) {
        if (local_pt.y >= cursor_y && local_pt.y <= cursor_y + kDetailRowHeightDip) {
            return i;
        }
        cursor_y += kDetailRowHeightDip + kDetailRowGapDip;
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

    const RectF sw_rc = GetToggleSwitchRectLocal();
    if (refresh_btn_) {
        refresh_btn_->Arrange(RectF::FromXYWH(
            sw_rc.left - 38.0f,
            (kHeaderHeightDip - 30.0f) * 0.5f,
            30.0f,
            30.0f));
    }

    UpdateModeChrome();
    ArrangeFooterButton();
    ArrangePairingModalControls();
    SyncRefreshSpinAnimation();
}

void BluetoothSubView::ArrangeFooterButton() {
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const float btn_h = 30.0f;
    const float footer_top = local.Height() - kFooterHeightDip;
    const float btn_y = footer_top + (kFooterHeightDip - btn_h) * 0.5f;
    const float left_x = kHorizontalPaddingDip - 4.0f;
    const float right_edge = local.Width() - (kHorizontalPaddingDip - 4.0f);

    if (file_transfer_btn_) {
        const float left_w = is_en ? 112.0f : 104.0f;
        file_transfer_btn_->Arrange(RectF::FromXYWH(left_x, btn_y, left_w, btn_h));
    }
    if (hardware_devices_btn_) {
        const float right_w = is_en ? 142.0f : 104.0f;
        hardware_devices_btn_->Arrange(RectF::FromXYWH(
            (std::max)(left_x, right_edge - right_w), btn_y, right_w, btn_h));
    }
    if (copy_all_btn_) {
        const float copy_w = 112.0f;
        copy_all_btn_->Arrange(RectF::FromXYWH(
            (std::max)(left_x, right_edge - copy_w), btn_y, copy_w, btn_h));
    }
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
            smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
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
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::AccentTextFill);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // 1. Header Title & Middle Status Text (strictly Regular TextFormatRole::Body)
    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        const std::wstring_view title_text = (view_mode_ == ViewMode::DeviceDetails)
            ? TrZhEn(L"设备属性", L"Device properties")
            : Tr(StringId::QuickSettingsBluetooth);
        const float title_w = (view_mode_ == ViewMode::DeviceDetails)
            ? (std::max)(120.0f, local.Width() - title_x - kHorizontalPaddingDip)
            : 90.0f;
        if (auto tl = ctx.brushes->CreateTextLayout(
                title_text, TextFormatRole::Body, title_w, kHeaderHeightDip, true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);

    if (view_mode_ == ViewMode::DeviceList) {
        const std::wstring hdr_status = ResolveHeaderStatusText();
        if (!hdr_status.empty() && text_secondary != nullptr) {
            const RectF st_rc = GetHeaderStatusRectLocal();
            if (auto sl = ctx.brushes->CreateTextLayout(
                    hdr_status, TextFormatRole::Caption, st_rc.Width(), kHeaderHeightDip, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(st_rc.left, st_rc.top), sl.Get(), text_secondary);
            }
        }

        // Unified Fill-only Pill Toggle Switch in Header
        const RectF sw_rc = GetToggleSwitchRectLocal();
        qs_style::DrawToggleSwitch(
            ctx.dc, ctx.brushes, sw_rc, snapshot_.enabled, CanToggleRadioSwitch(),
            is_dark_theme, switch_hovered_, switch_pressed_, op);
        if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::HeaderToggle && CanToggleRadioSwitch()) {
            qs_style::DrawKeyboardFocusRing(
                ctx.dc, ctx.brushes, sw_rc.Inflate(3.0f, 3.0f), sw_rc.Height() * 0.5f + 3.0f, op);
        }
    }

    // Header & Footer 1px Dividers
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);

        const float ftr_y = LayoutEngine::SnapDipToPixel(local.Height() - kFooterHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, ftr_y), D2D1::Point2F(local.right, ftr_y), divider_brush, 1.0f);
    }

    // 2. Body (DeviceDetails or DeviceList)
    const RectF vp = GetListViewportRectLocal();
    if (view_mode_ == ViewMode::DeviceDetails) {
        PaintDeviceDetailsBody(ctx, vp);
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
        return;
    }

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
        (std::max)(10.0f, base_font - 2.0f),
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
        if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::DeviceRow && kb_focus_index_ == i) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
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
        const std::optional<uint8_t> summary_bat =
            dev.is_connected ? dev.ResolveSummaryBatteryPercent() : std::nullopt;
        if (dev.is_connected && summary_bat.has_value()) {
            const uint8_t pct = (std::min)(uint8_t{100}, *summary_bat);
            const bool any_charging = dev.IsAnyBatteryCharging();
            const std::wstring pct_str = std::format(L"{}%", pct);
            ID2D1SolidColorBrush* bat_br = any_charging
                ? mod_brush(ThemeBrushRole::Success)
                : ((pct <= 15) ? mod_brush(ThemeBrushRole::Warning) : text_secondary);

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
                    SelectPeripheralBatteryGlyph(pct, any_charging),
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
                ? ctx.brushes->GetOrCreateTextLayout(display_name, list_title_fmt, text_w, 22.0f, true)
                : ctx.brushes->GetOrCreateTextLayout(display_name, TextFormatRole::Body, text_w, 22.0f, true);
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
            sub_str = ResolveConnectedStatusLabel(dev);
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
                ? ctx.brushes->GetOrCreateTextLayout(sub_str, list_sub_fmt, text_w, 18.0f, true)
                : ctx.brushes->GetOrCreateTextLayout(sub_str, TextFormatRole::Caption, text_w, 18.0f, true);
            if (sl) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 31.0f), sl.Get(), sub_br);
            }
        }

        // 2b. Multi-Battery Component Strip (connected multi-battery devices only)
        if (dev.is_connected && dev.HasMultiBattery()) {
            const float strip_y = row_rc.top + 54.0f;
            const float chip_h = 22.0f;
            float chip_x = row_rc.left + 12.0f;
            const float max_x = row_rc.right - 10.0f;
            const float chip_gap = 6.0f;
            ID2D1SolidColorBrush* chip_bg = ctx.brushes->GetOrCreateSolidBrush(
                qs_style::ResolveCardFill(is_dark_theme, false, false, op));

            for (size_t bi = 0; bi < dev.batteries.size(); ++bi) {
                const BluetoothBatteryReading& b = dev.batteries[bi];
                const uint8_t bpct = (std::min)(uint8_t{100}, b.percent);
                const bool bchg = (b.charging == BluetoothChargingState::Charging);
                const std::wstring chip_text =
                    std::format(L"{} {}%", ResolveBatteryRoleShortLabel(b), bpct);

                float text_w_chip = 42.0f;
                auto chip_layout = ctx.brushes->GetOrCreateTextLayout(
                    chip_text, TextFormatRole::Caption, 110.0f, chip_h, true);
                if (chip_layout) {
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(chip_layout->GetMetrics(&tm))) {
                        text_w_chip = (std::min)(106.0f, (std::max)(24.0f, std::ceil(tm.width)));
                    }
                }
                const float chip_w = 6.0f + 13.0f + 3.0f + text_w_chip + 7.0f;
                if (chip_x + chip_w > max_x && bi > 0) {
                    const size_t rem = dev.batteries.size() - bi;
                    const std::wstring more_str = std::format(L"+{}", rem);
                    if (max_x - chip_x >= 26.0f && text_secondary != nullptr) {
                        if (auto ml = ctx.brushes->GetOrCreateTextLayout(
                                more_str, TextFormatRole::Caption, max_x - chip_x, chip_h, false)) {
                            ctx.dc->DrawTextLayout(D2D1::Point2F(chip_x + 2.0f, strip_y), ml.Get(), text_secondary);
                        }
                    }
                    break;
                }

                const RectF chip_rc = RectF::FromXYWH(
                    chip_x, strip_y, (std::min)(chip_w, max_x - chip_x), chip_h);
                if (chip_bg != nullptr) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(chip_rc.left, chip_rc.top, chip_rc.right, chip_rc.bottom),
                            6.0f,
                            6.0f),
                        chip_bg);
                }
                ID2D1SolidColorBrush* chip_fg = bchg
                    ? mod_brush(ThemeBrushRole::Success)
                    : ((bpct <= 15) ? mod_brush(ThemeBrushRole::Warning) : text_secondary);
                if (chip_fg != nullptr) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        SelectPeripheralBatteryGlyph(bpct, bchg),
                        RectF::FromXYWH(chip_rc.left + 6.0f, chip_rc.top, 13.0f, chip_h),
                        chip_fg,
                        12.0f);
                    if (chip_layout) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(chip_rc.left + 22.0f, chip_rc.top),
                            chip_layout.Get(),
                            chip_fg);
                    }
                }
                chip_x = chip_rc.right + chip_gap;
            }
        }

        // 2c. Expanded Inline Action Strip (permanently shown on Connected cards; toggle-shown on Paired cards)
        if (is_expanded) {
            const float sep_y = LayoutEngine::SnapDipToPixel(row_rc.bottom - 42.0f, ctx.dpi);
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

            const bool show_primary_action = dev.is_connected || dev.CanManualConnect();
            RectF props_rc{};
            RectF primary_rc{};
            RectF unpair_rc{};
            ComputeCardActionRects(row_rc, is_en, show_primary_action, props_rc, primary_rc, unpair_rc);

            const bool props_hov =
                !busy && hovered_action_.has_value() &&
                hovered_action_->row_index == i && hovered_action_->kind == InlineActionKind::Properties;
            const bool props_prs =
                !busy && pressed_action_.has_value() &&
                pressed_action_->row_index == i && pressed_action_->kind == InlineActionKind::Properties;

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

            draw_inline_card_button(
                props_rc, TrZhEn(L"属性", L"Properties"), ButtonVisualStyle::Standard, !busy, props_hov, props_prs);
            if (show_primary_action) {
                draw_inline_card_button(primary_rc, primary_label, primary_style, !busy, pri_hov, pri_prs);
            }
            draw_inline_card_button(unpair_rc, unpair_label, unpair_style, !busy, unp_hov, unp_prs);
            if (!busy && IsKbFocusRingVisible() &&
                kb_focus_kind_ == KbFocusKind::InlineAction && kb_focus_index_ == i) {
                if (kb_focus_action_ == InlineActionKind::Properties) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, props_rc, 5.0f, op);
                } else if (kb_focus_action_ == InlineActionKind::Primary && show_primary_action) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, primary_rc, 5.0f, op);
                } else if (kb_focus_action_ == InlineActionKind::Unpair) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, unpair_rc, 5.0f, op);
                }
            }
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

void BluetoothSubView::PaintDeviceDetailsBody(const PaintContext& ctx, const RectF& vp) {
    const float op = ctx.accumulated_opacity;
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

    const BluetoothDeviceEntry* dev = FindDetailsDevice();
    if (dev == nullptr) {
        if (text_secondary != nullptr) {
            if (auto el = ctx.brushes->CreateTextLayout(
                    TrZhEn(L"未找到蓝牙设备", L"Bluetooth device not found"),
                    TextFormatRole::Body, vp.Width(), 36.0f, true)) {
                el->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(vp.left, vp.top + vp.Height() * 0.38f), el.Get(), text_secondary);
            }
        }
        return;
    }

    core::PushPixelSnappedClip(ctx.dc, vp, ctx.scale_factor);

    const float base_font = (ctx.brushes->GetTextFormat(TextFormatRole::Body) != nullptr)
        ? ctx.brushes->GetTextFormat(TextFormatRole::Body)->GetFontSize()
        : 14.0f;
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
        (std::max)(10.0f, base_font - 2.0f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* detail_val_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"",
        (std::max)(11.5f, base_font - 0.5f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    float cursor_y = vp.top - scroll_offset_y_;

    // Top Summary Card: Category Glyph + Device Name + Status + Battery Badge
    {
        const RectF card_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), kDetailsHeaderCardHeightDip);
        cursor_y += kDetailsHeaderCardHeightDip;

        if (card_rc.bottom >= vp.top - 2.0f && card_rc.top <= vp.bottom + 2.0f) {
            const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
                D2D1::RectF(card_rc.left, card_rc.top, card_rc.right, card_rc.bottom), 6.0f, 6.0f);
            if (auto* surf_br = mod_brush(ThemeBrushRole::BgSurface, 0.75f)) {
                ctx.dc->FillRoundedRectangle(card_rr, surf_br);
            }
            if (dev->is_connected && accent_brush != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(card_rc.left + 3.5f, card_rc.top + 18.0f, card_rc.left + 6.5f, card_rc.top + 38.0f),
                        1.5f, 1.5f),
                    accent_brush);
            }

            const RectF icon_rc = RectF::FromXYWH(card_rc.left + 12.0f, card_rc.top, 28.0f, kDetailsHeaderCardHeightDip);
            ID2D1SolidColorBrush* icon_br = (dev->is_connected && accent_brush != nullptr)
                ? accent_brush
                : text_primary;
            if (icon_br != nullptr) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc, SelectCategoryGlyph(dev->category), icon_rc, icon_br, 18.0f);
            }

            float right_reserved_dip = 12.0f;
            const std::optional<uint8_t> detail_summary_bat = dev->ResolveSummaryBatteryPercent();
            if (detail_summary_bat.has_value()) {
                const uint8_t pct = (std::min)(uint8_t{100}, *detail_summary_bat);
                const bool any_charging = dev->IsAnyBatteryCharging();
                const std::wstring pct_str = std::format(L"{}%", pct);
                ID2D1SolidColorBrush* bat_br = any_charging
                    ? mod_brush(ThemeBrushRole::Success)
                    : ((pct <= 15) ? mod_brush(ThemeBrushRole::Warning) : text_secondary);

                float measured_pct_w = 26.0f;
                if (bat_br != nullptr) {
                    if (auto bat_layout = ctx.brushes->CreateTextLayout(
                            pct_str, TextFormatRole::Caption, 40.0f, kDetailsHeaderCardHeightDip, false)) {
                        bat_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(bat_layout->GetMetrics(&tm))) {
                            measured_pct_w = (std::max)(14.0f, std::ceil(tm.width));
                        }
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(card_rc.right - 10.0f - 40.0f, card_rc.top),
                            bat_layout.Get(),
                            bat_br);
                    }
                    const float bat_icon_x = card_rc.right - 10.0f - measured_pct_w - 4.0f - 16.0f;
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        SelectPeripheralBatteryGlyph(pct, any_charging),
                        RectF::FromXYWH(bat_icon_x, card_rc.top, 16.0f, kDetailsHeaderCardHeightDip),
                        bat_br,
                        14.0f);
                }
                right_reserved_dip = 10.0f + measured_pct_w + 4.0f + 16.0f + 8.0f;
            }

            const float text_x = card_rc.left + 46.0f;
            const float text_w = (std::max)(60.0f, card_rc.right - right_reserved_dip - text_x);
            const std::wstring_view display_name = dev->name.empty()
                ? TrZhEn(L"未知设备", L"Unknown device")
                : std::wstring_view(dev->name);
            if (text_primary != nullptr) {
                auto name_l = list_title_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(display_name, list_title_fmt, text_w, 22.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(display_name, TextFormatRole::Body, text_w, 22.0f, true);
                if (name_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, card_rc.top + 7.0f), name_l.Get(), text_primary);
                }
            }

            const std::wstring_view status_sub = dev->is_connected
                ? ResolveConnectedStatusLabel(*dev)
                : TrZhEn(L"已配对", L"Paired");
            ID2D1SolidColorBrush* sub_br = (dev->is_connected && accent_brush != nullptr)
                ? accent_brush
                : text_secondary;
            if (sub_br != nullptr) {
                auto sub_l = list_sub_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(status_sub, list_sub_fmt, text_w, 18.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(status_sub, TextFormatRole::Caption, text_w, 18.0f, true);
                if (sub_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, card_rc.top + 31.0f), sub_l.Get(), sub_br);
                }
            }
        }
    }

    const auto rows = BuildDeviceDetailRows(*dev);
    if (!rows.empty()) {
        // Subtle 1px horizontal divider separating summary card from click-to-copy rows
        const float sep_y = LayoutEngine::SnapDipToPixel(cursor_y + kDetailDividerHeightDip * 0.5f, ctx.dpi);
        if (sep_y >= vp.top - 2.0f && sep_y <= vp.bottom + 2.0f) {
            if (auto* sep_br = mod_brush(ThemeBrushRole::BorderSubtle)) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(vp.left + 8.0f, sep_y),
                    D2D1::Point2F(vp.right - 8.0f, sep_y),
                    sep_br,
                    1.0f);
            }
        }
        cursor_y += kDetailDividerHeightDip;

        const uint64_t now_tick = ::GetTickCount64();
        const bool feedback_active = (now_tick < copied_until_tick_ms_);

        for (size_t i = 0; i < rows.size(); ++i) {
            const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), kDetailRowHeightDip);
            cursor_y += kDetailRowHeightDip + kDetailRowGapDip;

            if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
                continue;
            }

            const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == i);
            const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == i);
            const bool is_copied = (feedback_active && copied_row_index_.has_value() && *copied_row_index_ == i);

            const D2D1_ROUNDED_RECT row_rr = D2D1::RoundedRect(
                D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom), 6.0f, 6.0f);

            if (is_pressed) {
                if (auto* pr_br = mod_brush(ThemeBrushRole::PressedOverlay)) {
                    ctx.dc->FillRoundedRectangle(row_rr, pr_br);
                }
            } else if (is_hovered) {
                if (auto* hv_br = mod_brush(ThemeBrushRole::HoverOverlay)) {
                    ctx.dc->FillRoundedRectangle(row_rr, hv_br);
                }
            }
            if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ == i) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
            }

            const float text_x = row_rc.left + 12.0f;
            const float right_reserve = is_copied ? 58.0f : (is_hovered ? 32.0f : 12.0f);
            const float text_w = (std::max)(60.0f, row_rc.right - right_reserve - text_x);

            if (text_secondary != nullptr) {
                if (auto lbl_l = ctx.brushes->GetOrCreateTextLayout(
                        rows[i].label, TextFormatRole::Caption, text_w, 16.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 5.0f), lbl_l.Get(), text_secondary);
                }
            }

            if (text_primary != nullptr) {
                auto val_l = detail_val_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(rows[i].value, detail_val_fmt, text_w, 19.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(rows[i].value, TextFormatRole::Body, text_w, 19.0f, true);
                if (val_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 21.0f), val_l.Get(), text_primary);
                }
            }

            if (is_copied && accent_brush != nullptr) {
                if (auto cp_l = ctx.brushes->CreateTextLayout(
                        TrZhEn(L"已复制", L"Copied"), TextFormatRole::Caption, 52.0f, row_rc.Height(), true)) {
                    cp_l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(row_rc.right - 62.0f, row_rc.top), cp_l.Get(), accent_brush);
                }
            } else if (is_hovered && text_secondary != nullptr) {
                const RectF copy_icon_rc = RectF::FromXYWH(
                    row_rc.right - 28.0f,
                    row_rc.top + (row_rc.Height() - 18.0f) * 0.5f,
                    18.0f,
                    18.0f);
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Copy, copy_icon_rc, text_secondary, 13.0f);
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

void BluetoothSubView::OnPaintOverlay(const PaintContext& ctx) {
    if (!ctx.IsValid() || view_mode_ != ViewMode::DeviceList ||
        !refresh_spin_active_ || !refresh_btn_ || !refresh_btn_->IsVisible() ||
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
    if (view_mode_ == ViewMode::DeviceDetails) {
        if (HitTestDetailRow(local_pos_dip).has_value()) {
            return CursorType::Hand;
        }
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
    if (!HasActivePairingModal() && view_mode_ == ViewMode::DeviceList) {
        const std::wstring hdr_status = ResolveHeaderStatusText();
        if (!hdr_status.empty()) {
            const RectF st_rc = GetHeaderStatusRectLocal();
            if (st_rc.Contains(local_pos_dip)) {
                bool truncated = false;
                if (const WidgetHost* host = GetHost(); host != nullptr && host->GetBrushes() != nullptr) {
                    if (auto tl = host->GetBrushes()->CreateTextLayout(
                            hdr_status,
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
                    truncated = (static_cast<float>(hdr_status.size()) * 7.5f > st_rc.Width());
                }
                if (truncated) {
                    return hdr_status;
                }
            }
        }
        if (!HitTestInlineActionButton(local_pos_dip).has_value()) {
            if (const auto row_idx = HitTestDeviceRow(local_pos_dip);
                row_idx.has_value() && *row_idx < snapshot_.devices.size()) {
                const BluetoothDeviceEntry& dev = snapshot_.devices[*row_idx];
                if (dev.is_connected && dev.HasMultiBattery()) {
                    return FormatMultiBatterySummary(dev.batteries);
                }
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

    if (view_mode_ == ViewMode::DeviceDetails) {
        const std::optional<size_t> row_hov =
            scrollbar_.hovered ? std::nullopt : HitTestDetailRow(local_pt);
        if (sb_hov_changed || switch_hovered_ || hovered_action_.has_value() || row_hov != hovered_index_) {
            switch_hovered_ = false;
            hovered_action_.reset();
            hovered_index_ = row_hov;
            Invalidate();
        }
        return;
    }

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
            smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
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
        hovered_index_.has_value() || pressed_index_.has_value() ||
        right_pressed_index_.has_value()) {
        scrollbar_.hovered = false;
        switch_hovered_ = false;
        switch_pressed_ = false;
        hovered_action_.reset();
        pressed_action_.reset();
        hovered_index_.reset();
        pressed_index_.reset();
        right_pressed_index_.reset();
        Invalidate();
    }
}

void BluetoothSubView::OnMouseCaptureLost() {
    if (scrollbar_.dragging || switch_pressed_ || pressed_action_.has_value() ||
        pressed_index_.has_value() || right_pressed_index_.has_value()) {
        scrollbar_.dragging = false;
        switch_pressed_ = false;
        pressed_action_.reset();
        pressed_index_.reset();
        right_pressed_index_.reset();
        Invalidate();
    }
}

void BluetoothSubView::OnMouseDown(MouseEvent& event) {
    if (HasActivePairingModal()) {
        event.handled = true;
        return;
    }
    if (event.button == MouseButton::Right) {
        if (!confirming_unpair_id_.empty()) {
            confirming_unpair_id_.clear();
            Invalidate();
        }
        right_pressed_index_.reset();
        if (view_mode_ == ViewMode::DeviceList) {
            if (const auto hit = HitTestDeviceRow(event.local_pos_dip);
                hit.has_value() && *hit < snapshot_.devices.size() &&
                snapshot_.devices[*hit].is_paired) {
                right_pressed_index_ = hit;
                event.handled = true;
            }
        }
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
            smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
            confirming_unpair_id_.clear();
            pressed_action_.reset();
            pressed_index_.reset();
            CaptureMouse();
            Invalidate();
            event.handled = true;
            return;
        }
    }

    if (view_mode_ == ViewMode::DeviceDetails) {
        if (const auto hit = HitTestDetailRow(event.local_pos_dip); hit.has_value()) {
            pressed_index_ = hit;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
        return;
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
    if (event.button == MouseButton::Right) {
        if (right_pressed_index_.has_value()) {
            const size_t idx = *right_pressed_index_;
            right_pressed_index_.reset();
            if (view_mode_ == ViewMode::DeviceList) {
                const auto released = HitTestDeviceRow(event.local_pos_dip);
                if (released.has_value() && *released == idx &&
                    idx < snapshot_.devices.size() && snapshot_.devices[idx].is_paired) {
                    ShowPairedDeviceContextMenu(snapshot_.devices[idx].id);
                }
            }
            event.handled = true;
        }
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

    if (view_mode_ == ViewMode::DeviceDetails) {
        if (pressed_index_.has_value()) {
            const size_t idx = *pressed_index_;
            pressed_index_.reset();
            ReleaseMouseCapture();

            const auto released = HitTestDetailRow(event.local_pos_dip);
            if (released.has_value() && *released == idx) {
                if (const BluetoothDeviceEntry* dev = FindDetailsDevice()) {
                    const auto rows = BuildDeviceDetailRows(*dev);
                    if (idx < rows.size() && CopyTextToClipboard(rows[idx].value)) {
                        copied_row_index_ = idx;
                        copied_all_ = false;
                        copied_until_tick_ms_ = ::GetTickCount64() + kCopiedFeedbackDurationMs;
                        UpdateModeChrome();
                        ScheduleCopiedFeedbackReset();
                    }
                }
            }
            RefreshHoverState(event.local_pos_dip);
            Invalidate();
            event.handled = true;
        }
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
            pressed.row_index < snapshot_.devices.size()) {
            const BluetoothDeviceEntry& dev = snapshot_.devices[pressed.row_index];
            if (dev.is_paired) {
                if (pressed.kind == InlineActionKind::Properties) {
                    confirming_unpair_id_.clear();
                    OpenDeviceDetails(dev.id);
                    event.handled = true;
                    return;
                }
                if (ctx_.bluetoothService != nullptr) {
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
                            const float max_scroll = GetMaxScrollY();
                            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
                            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
                        }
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
                const float max_scroll = GetMaxScrollY();
                scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
                smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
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
        const PointF cursor_pt = event.local_pos_dip;
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            20.0f, GetListViewportRectLocal().Height());
        smooth_scroll_.HandleWheel(
            this,
            scroll_offset_y_,
            max_scroll,
            event.wheel_delta,
            notch_dist,
            [this, cursor_pt](float new_y) {
                if (std::abs(new_y - scroll_offset_y_) > 0.05f) {
                    scroll_offset_y_ = new_y;
                    RefreshHoverState(cursor_pt);
                    Invalidate();
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }
    if (dirty) {
        Invalidate();
    }
}

void BluetoothSubView::OnFocusGained() {
    EnsureValidKbFocus();
    Invalidate();
}

void BluetoothSubView::OnFocusLost() {
    Invalidate();
}

bool BluetoothSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void BluetoothSubView::ScrollDeviceRowIntoView(size_t idx) {
    const size_t count = snapshot_.devices.size();
    if (idx >= count) {
        return;
    }
    const RectF vp = GetListViewportRectLocal();
    float row_top = vp.top - scroll_offset_y_;
    float row_h = kCollapsedRowHeightDip;
    for (size_t i = 0; i <= idx; ++i) {
        row_h = GetRowHeightForEntry(snapshot_.devices[i]);
        if (i < idx) {
            row_top += row_h + kRowGapDip;
        }
    }
    if (row_top + row_h > vp.bottom) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ + (row_top + row_h - vp.bottom), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    } else if (row_top < vp.top) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - row_top), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
}

void BluetoothSubView::ScrollDetailRowIntoView(size_t idx) {
    const RectF vp = GetListViewportRectLocal();
    const float row_top =
        vp.top + GetDetailRowsStartOffsetInContent() - scroll_offset_y_ +
        static_cast<float>(idx) * (kDetailRowHeightDip + kDetailRowGapDip);
    const float row_bottom = row_top + kDetailRowHeightDip;
    if (row_bottom > vp.bottom) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ + (row_bottom - vp.bottom), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    } else if (row_top < vp.top) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - row_top), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
}

void BluetoothSubView::EnsureValidKbFocus() noexcept {
    if (view_mode_ == ViewMode::DeviceDetails) {
        const BluetoothDeviceEntry* dev = FindDetailsDevice();
        const size_t row_count = (dev != nullptr) ? BuildDeviceDetailRows(*dev).size() : 0;
        if (row_count == 0) {
            kb_focus_kind_ = KbFocusKind::None;
            kb_focus_index_ = 0;
            return;
        }
        kb_focus_kind_ = KbFocusKind::DetailRow;
        if (kb_focus_index_ >= row_count) {
            kb_focus_index_ = row_count - 1;
        }
        return;
    }

    const bool has_devices = snapshot_.supported && snapshot_.enabled && !snapshot_.devices.empty();
    if (kb_focus_kind_ == KbFocusKind::HeaderToggle) {
        if (CanToggleRadioSwitch()) {
            return;
        }
        kb_focus_kind_ = KbFocusKind::None;
    }

    if (kb_focus_kind_ == KbFocusKind::DeviceRow || kb_focus_kind_ == KbFocusKind::InlineAction) {
        if (!has_devices) {
            kb_focus_kind_ = CanToggleRadioSwitch() ? KbFocusKind::HeaderToggle : KbFocusKind::None;
            kb_focus_index_ = 0;
            return;
        }
        if (kb_focus_index_ >= snapshot_.devices.size()) {
            kb_focus_index_ = snapshot_.devices.size() - 1;
        }
        if (kb_focus_kind_ == KbFocusKind::InlineAction) {
            const auto& dev = snapshot_.devices[kb_focus_index_];
            const bool expanded =
                dev.is_paired &&
                (dev.is_connected || (!selected_device_id_.empty() && dev.id == selected_device_id_));
            const bool show_primary = dev.is_connected || dev.CanManualConnect();
            if (!expanded || IsDeviceInteractionBusy() ||
                (kb_focus_action_ == InlineActionKind::Primary && !show_primary)) {
                kb_focus_kind_ = KbFocusKind::DeviceRow;
            }
        }
        return;
    }

    if (has_devices) {
        kb_focus_kind_ = KbFocusKind::DeviceRow;
        kb_focus_index_ = 0;
    } else if (CanToggleRadioSwitch()) {
        kb_focus_kind_ = KbFocusKind::HeaderToggle;
    } else {
        kb_focus_kind_ = KbFocusKind::None;
    }
}

void BluetoothSubView::FocusCustomTarget(
    KbFocusKind kind,
    size_t idx,
    InlineActionKind action,
    bool from_kb) {
    kb_focus_kind_ = kind;
    kb_focus_index_ = idx;
    kb_focus_action_ = action;
    EnsureValidKbFocus();
    RequestFocus(from_kb);
    if (kb_focus_kind_ == KbFocusKind::DeviceRow || kb_focus_kind_ == KbFocusKind::InlineAction) {
        ScrollDeviceRowIntoView(kb_focus_index_);
    } else if (kb_focus_kind_ == KbFocusKind::DetailRow) {
        ScrollDetailRowIntoView(kb_focus_index_);
    }
    Invalidate();
}

void BluetoothSubView::ExecuteInlineAction(size_t row_index, InlineActionKind kind) {
    if (IsDeviceInteractionBusy() || row_index >= snapshot_.devices.size()) {
        return;
    }
    const BluetoothDeviceEntry& dev = snapshot_.devices[row_index];
    if (!dev.is_paired) {
        return;
    }
    if (kind == InlineActionKind::Properties) {
        confirming_unpair_id_.clear();
        OpenDeviceDetails(dev.id);
        return;
    }
    if (ctx_.bluetoothService == nullptr) {
        return;
    }
    if (kind == InlineActionKind::Primary) {
        confirming_unpair_id_.clear();
        if (dev.is_connected) {
            ctx_.bluetoothService->DisconnectDeviceAsync(dev.id);
        } else if (dev.CanManualConnect()) {
            ctx_.bluetoothService->ConnectDeviceAsync(dev.id);
        }
    } else if (kind == InlineActionKind::Unpair) {
        if (confirming_unpair_id_ != dev.id) {
            confirming_unpair_id_ = dev.id;
        } else {
            const std::wstring target_id = dev.id;
            confirming_unpair_id_.clear();
            if (selected_device_id_ == target_id) {
                selected_device_id_.clear();
            }
            ctx_.bluetoothService->UnpairDeviceAsync(target_id);
            const float max_scroll = GetMaxScrollY();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        }
    }
    Invalidate();
}

void BluetoothSubView::OnKeyDown(KeyEvent& event) {
    if (HasActivePairingModal()) {
        if (pairing_modal_) {
            pairing_modal_->OnKeyDown(event);
        }
        return;
    }

    auto is_widget_usable = [](const std::shared_ptr<ButtonControl>& w) -> bool {
        return w && w->IsVisible() && w->IsEnabled();
    };
    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;

    if (event.virtual_key == VK_TAB) {
        struct Stop {
            Widget* widget{nullptr};
            KbFocusKind kind{KbFocusKind::None};
            size_t idx{0};
            InlineActionKind action{InlineActionKind::Properties};
        };
        std::vector<Stop> stops;
        if (view_mode_ == ViewMode::DeviceDetails) {
            if (is_widget_usable(back_btn_)) stops.push_back({back_btn_.get()});
            if (is_widget_usable(copy_all_btn_)) stops.push_back({copy_all_btn_.get()});
            const BluetoothDeviceEntry* dev = FindDetailsDevice();
            const size_t row_count = (dev != nullptr) ? BuildDeviceDetailRows(*dev).size() : 0;
            if (row_count > 0) {
                const size_t idx = (kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ < row_count)
                    ? kb_focus_index_ : 0;
                stops.push_back({nullptr, KbFocusKind::DetailRow, idx});
            }
        } else {
            if (is_widget_usable(back_btn_)) stops.push_back({back_btn_.get()});
            if (CanToggleRadioSwitch()) stops.push_back({nullptr, KbFocusKind::HeaderToggle, 0});
            if (is_widget_usable(refresh_btn_)) stops.push_back({refresh_btn_.get()});
            if (snapshot_.supported && snapshot_.enabled && !snapshot_.devices.empty()) {
                const size_t row_idx =
                    ((kb_focus_kind_ == KbFocusKind::DeviceRow || kb_focus_kind_ == KbFocusKind::InlineAction) &&
                     kb_focus_index_ < snapshot_.devices.size())
                        ? kb_focus_index_
                        : 0;
                stops.push_back({nullptr, KbFocusKind::DeviceRow, row_idx});
                const auto& dev = snapshot_.devices[row_idx];
                const bool expanded =
                    dev.is_paired &&
                    (dev.is_connected || (!selected_device_id_.empty() && dev.id == selected_device_id_));
                if (expanded && !IsDeviceInteractionBusy()) {
                    stops.push_back({nullptr, KbFocusKind::InlineAction, row_idx, InlineActionKind::Properties});
                    if (dev.is_connected || dev.CanManualConnect()) {
                        stops.push_back({nullptr, KbFocusKind::InlineAction, row_idx, InlineActionKind::Primary});
                    }
                    stops.push_back({nullptr, KbFocusKind::InlineAction, row_idx, InlineActionKind::Unpair});
                }
            }
            if (is_widget_usable(file_transfer_btn_)) stops.push_back({file_transfer_btn_.get()});
            if (is_widget_usable(hardware_devices_btn_)) stops.push_back({hardware_devices_btn_.get()});
        }

        if (!stops.empty()) {
            const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
            size_t next_pos = forward ? 0 : (stops.size() - 1);
            for (size_t i = 0; i < stops.size(); ++i) {
                const bool match = (stops[i].widget != nullptr)
                    ? (cur_focus == stops[i].widget)
                    : (cur_focus == this && kb_focus_kind_ == stops[i].kind &&
                       (stops[i].kind != KbFocusKind::InlineAction || kb_focus_action_ == stops[i].action));
                if (match) {
                    next_pos = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                    break;
                }
            }
            const Stop& dst = stops[next_pos];
            if (dst.widget != nullptr) {
                dst.widget->RequestFocus(true);
            } else {
                FocusCustomTarget(dst.kind, dst.idx, dst.action, true);
            }
        }
        event.handled = true;
        return;
    }

    if (view_mode_ == ViewMode::DeviceDetails) {
        if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
            SwitchViewMode(ViewMode::DeviceList, true);
            event.handled = true;
            return;
        }
        const BluetoothDeviceEntry* dev = FindDetailsDevice();
        const auto rows = (dev != nullptr) ? BuildDeviceDetailRows(*dev) : std::vector<DetailPropertyRow>{};
        if (cur_focus == back_btn_.get() || cur_focus == copy_all_btn_.get()) {
            if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
                if (cur_focus == back_btn_.get() && is_widget_usable(copy_all_btn_)) {
                    copy_all_btn_->RequestFocus(true);
                } else if (cur_focus == copy_all_btn_.get() && is_widget_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_DOWN && !rows.empty()) {
                FocusCustomTarget(KbFocusKind::DetailRow, 0, InlineActionKind::Properties, true);
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
                event.handled = true;
                return;
            }
            return;
        }
        if (rows.empty()) {
            return;
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
            const size_t count = rows.size();
            if (event.virtual_key == VK_UP && kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ == 0 &&
                is_widget_usable(back_btn_)) {
                back_btn_->RequestFocus(true);
                event.handled = true;
                return;
            }
            size_t next = 0;
            if (event.virtual_key == VK_HOME) {
                next = 0;
            } else if (event.virtual_key == VK_END) {
                next = count - 1;
            } else if (kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ < count) {
                next = (event.virtual_key == VK_UP)
                    ? (kb_focus_index_ - 1)
                    : (std::min)(count - 1, kb_focus_index_ + 1);
            } else {
                next = (event.virtual_key == VK_UP) ? (count - 1) : 0;
            }
            FocusCustomTarget(KbFocusKind::DetailRow, next, InlineActionKind::Properties, true);
            event.handled = true;
            return;
        }
        if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) &&
            cur_focus == this && kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ < rows.size()) {
            if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
            if (CopyTextToClipboard(rows[kb_focus_index_].value)) {
                copied_row_index_ = kb_focus_index_;
                copied_all_ = false;
                ScheduleCopiedFeedbackReset();
                Invalidate();
            }
            event.handled = true;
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
            if (kb_focus_kind_ == KbFocusKind::InlineAction) {
                kb_focus_kind_ = KbFocusKind::DeviceRow;
            }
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

    const bool has_devices = snapshot_.supported && snapshot_.enabled && !snapshot_.devices.empty();
    const size_t count = snapshot_.devices.size();

    // Header / Footer child button navigation: arrows transfer real focus cleanly!
    const bool focus_on_header_btn = (cur_focus == back_btn_.get() || cur_focus == refresh_btn_.get());
    const bool focus_on_footer_btn = (cur_focus == file_transfer_btn_.get() || cur_focus == hardware_devices_btn_.get());
    if (focus_on_header_btn || focus_on_footer_btn) {
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            const bool go_right = (event.virtual_key == VK_RIGHT);
            if (focus_on_header_btn) {
                if (cur_focus == back_btn_.get() && go_right) {
                    if (CanToggleRadioSwitch()) {
                        FocusCustomTarget(KbFocusKind::HeaderToggle, 0, InlineActionKind::Properties, true);
                    } else if (is_widget_usable(refresh_btn_)) {
                        refresh_btn_->RequestFocus(true);
                    }
                } else if (cur_focus == refresh_btn_.get() && !go_right) {
                    if (CanToggleRadioSwitch()) {
                        FocusCustomTarget(KbFocusKind::HeaderToggle, 0, InlineActionKind::Properties, true);
                    } else if (is_widget_usable(back_btn_)) {
                        back_btn_->RequestFocus(true);
                    }
                }
            } else {
                if (cur_focus == file_transfer_btn_.get() && go_right && is_widget_usable(hardware_devices_btn_)) {
                    hardware_devices_btn_->RequestFocus(true);
                } else if (cur_focus == hardware_devices_btn_.get() && !go_right && is_widget_usable(file_transfer_btn_)) {
                    file_transfer_btn_->RequestFocus(true);
                }
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN && focus_on_header_btn) {
            if (has_devices) {
                FocusCustomTarget(KbFocusKind::DeviceRow, 0, InlineActionKind::Properties, true);
            } else if (is_widget_usable(file_transfer_btn_)) {
                file_transfer_btn_->RequestFocus(true);
            } else if (is_widget_usable(hardware_devices_btn_)) {
                hardware_devices_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP && focus_on_footer_btn) {
            if (has_devices) {
                FocusCustomTarget(KbFocusKind::DeviceRow, count - 1, InlineActionKind::Properties, true);
            } else if (CanToggleRadioSwitch()) {
                FocusCustomTarget(KbFocusKind::HeaderToggle, 0, InlineActionKind::Properties, true);
            } else if (is_widget_usable(back_btn_)) {
                back_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            event.handled = true;
            return;
        }
        return;
    }

    // Focus is on BluetoothSubView itself (or root fallback)
    EnsureValidKbFocus();

    if (kb_focus_kind_ == KbFocusKind::HeaderToggle) {
        if (event.virtual_key == VK_LEFT && is_widget_usable(back_btn_)) {
            back_btn_->RequestFocus(true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RIGHT && is_widget_usable(refresh_btn_)) {
            refresh_btn_->RequestFocus(true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN) {
            if (has_devices) {
                FocusCustomTarget(KbFocusKind::DeviceRow, 0, InlineActionKind::Properties, true);
            } else if (is_widget_usable(file_transfer_btn_)) {
                file_transfer_btn_->RequestFocus(true);
            } else if (is_widget_usable(hardware_devices_btn_)) {
                hardware_devices_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
            if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
            if (CanToggleRadioSwitch() && ctx_.bluetoothService != nullptr) {
                ctx_.bluetoothService->ToggleEnabledAsync();
            }
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            event.handled = true;
        }
        return;
    }

    if (!has_devices) {
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            if (CanToggleRadioSwitch()) {
                FocusCustomTarget(KbFocusKind::HeaderToggle, 0, InlineActionKind::Properties, true);
            } else if (is_widget_usable(back_btn_)) {
                back_btn_->RequestFocus(true);
            }
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
        const BluetoothDeviceEntry& dev = snapshot_.devices[kb_focus_index_];
        const bool expanded =
            dev.is_paired &&
            (dev.is_connected || (!selected_device_id_.empty() && dev.id == selected_device_id_));
        if (expanded && !IsDeviceInteractionBusy()) {
            std::vector<InlineActionKind> acts;
            acts.push_back(InlineActionKind::Properties);
            if (dev.is_connected || dev.CanManualConnect()) {
                acts.push_back(InlineActionKind::Primary);
            }
            acts.push_back(InlineActionKind::Unpair);

            if (kb_focus_kind_ == KbFocusKind::DeviceRow) {
                if (event.virtual_key == VK_RIGHT) {
                    FocusCustomTarget(KbFocusKind::InlineAction, kb_focus_index_, acts.front(), true);
                }
            } else if (kb_focus_kind_ == KbFocusKind::InlineAction) {
                size_t pos = 0;
                for (size_t i = 0; i < acts.size(); ++i) {
                    if (acts[i] == kb_focus_action_) {
                        pos = i;
                        break;
                    }
                }
                if (event.virtual_key == VK_RIGHT && pos + 1 < acts.size()) {
                    FocusCustomTarget(KbFocusKind::InlineAction, kb_focus_index_, acts[pos + 1], true);
                } else if (event.virtual_key == VK_LEFT) {
                    if (pos > 0) {
                        FocusCustomTarget(KbFocusKind::InlineAction, kb_focus_index_, acts[pos - 1], true);
                    } else {
                        FocusCustomTarget(KbFocusKind::DeviceRow, kb_focus_index_, InlineActionKind::Properties, true);
                    }
                }
            }
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
        event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT) {
        const bool was_custom_row =
            (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
             (kb_focus_kind_ == KbFocusKind::DeviceRow || kb_focus_kind_ == KbFocusKind::InlineAction));
        size_t next = kb_focus_index_;
        if (event.virtual_key == VK_HOME) {
            next = 0;
        } else if (event.virtual_key == VK_END) {
            next = count - 1;
        } else if (event.virtual_key == VK_PRIOR) {
            next = (kb_focus_index_ > 5) ? (kb_focus_index_ - 5) : 0;
        } else if (event.virtual_key == VK_NEXT) {
            next = (std::min)(count - 1, kb_focus_index_ + 5);
        } else if (event.virtual_key == VK_UP) {
            if (!was_custom_row) {
                next = count - 1;
            } else if (kb_focus_index_ == 0) {
                if (CanToggleRadioSwitch()) {
                    FocusCustomTarget(KbFocusKind::HeaderToggle, 0, InlineActionKind::Properties, true);
                } else if (is_widget_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            } else {
                next = kb_focus_index_ - 1;
            }
        } else { // VK_DOWN
            if (!was_custom_row) {
                next = 0;
            } else if (kb_focus_index_ + 1 >= count) {
                if (is_widget_usable(file_transfer_btn_)) {
                    file_transfer_btn_->RequestFocus(true);
                } else if (is_widget_usable(hardware_devices_btn_)) {
                    hardware_devices_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            } else {
                next = kb_focus_index_ + 1;
            }
        }
        FocusCustomTarget(KbFocusKind::DeviceRow, next, InlineActionKind::Properties, true);
        event.handled = true;
        return;
    }

    const bool shift_held = HasKeyModifier(event.modifiers, KeyModifiers::Shift);
    if ((event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift_held)) &&
        cur_focus == this &&
        (kb_focus_kind_ == KbFocusKind::DeviceRow || kb_focus_kind_ == KbFocusKind::InlineAction) &&
        kb_focus_index_ < count) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        const BluetoothDeviceEntry& dev = snapshot_.devices[kb_focus_index_];
        if (dev.is_paired) {
            ShowPairedDeviceContextMenu(dev.id);
        }
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        if (kb_focus_kind_ == KbFocusKind::InlineAction && kb_focus_index_ < count) {
            ExecuteInlineAction(kb_focus_index_, kb_focus_action_);
            event.handled = true;
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::DeviceRow && kb_focus_index_ < count) {
            const BluetoothDeviceEntry& dev = snapshot_.devices[kb_focus_index_];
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
                if (!busy && dev.CanManualConnect() && ctx_.bluetoothService != nullptr) {
                    ctx_.bluetoothService->ConnectDeviceAsync(dev.id);
                } else {
                    selected_device_id_.clear();
                }
            } else {
                selected_device_id_ = dev.id;
                const float max_scroll = GetMaxScrollY();
                scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
                smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
                EnsureExpandedRowVisible();
            }
            Invalidate();
            event.handled = true;
        }
    }
}

} // namespace liteshell::modules
