#include "os/pch.h"
#include "HotspotSubView.h"
#include "QuickSettingsStyle.h"

namespace liteshell::modules {

// ============================================================================
// Inner Clipped Scrollable Body Viewport
// ============================================================================

class HotspotSubView::BodyViewportWidget final : public Widget {
public:
    explicit BodyViewportWidget(HotspotSubView* owner)
        : owner_(owner) {
        SetClipToBounds(true);
    }

    void OnPaint(const PaintContext& ctx) override {
        if (owner_ != nullptr) {
            owner_->PaintBodyContent(ctx);
        }
    }

    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override {
        if (owner_ != nullptr && !owner_->is_editing_ && !owner_->snapshot_.hotspot_ssid.empty()) {
            const float card_top = kBodyTopPaddingDip - owner_->scroll_offset_y_;
            const float card_w = (std::max)(80.0f, GetLocalBounds().Width() - kHorizontalPaddingDip * 2.0f);
            const RectF ssid_row = RectF::FromXYWH(kHorizontalPaddingDip, card_top + 40.0f, card_w, 26.0f);
            if (ssid_row.Contains(local_pos_dip)) {
                return owner_->snapshot_.hotspot_ssid;
            }
        }
        return Widget::GetTooltipTextAt(local_pos_dip);
    }

    [[nodiscard]] RectF GetScrollbarTrackRect() const noexcept {
        const RectF local = GetLocalBounds();
        return ui::InlineVerticalScrollbar::MakeRightTrackRect(
            local.Width(), 2.0f, local.Height() - 2.0f);
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        const RectF local = GetLocalBounds();
        const RectF sb_track = GetScrollbarTrackRect();
        bool sb_changed = false;
        if (owner_->scrollbar_.HandleMouseMove(
                sb_track,
                owner_->GetTotalBodyContentHeight(),
                local.Height(),
                event.local_pos_dip,
                owner_->scroll_offset_y_,
                &sb_changed)) {
            if (sb_changed) {
                owner_->smooth_scroll_.Cancel(owner_->GetHost(), owner_->scroll_offset_y_);
                owner_->ArrangeBodyControls();
                Invalidate();
            }
            event.handled = true;
            return;
        }
        if (owner_->scrollbar_.UpdateHover(owner_->GetMaxScrollY() > 1.0f, sb_track, event.local_pos_dip)) {
            Invalidate();
        }
    }

    void OnMouseLeave(MouseEvent& /*event*/) override {
        if (owner_ != nullptr && owner_->scrollbar_.hovered) {
            owner_->scrollbar_.hovered = false;
            Invalidate();
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        if (owner_->GetMaxScrollY() > 1.0f) {
            const RectF local = GetLocalBounds();
            if (owner_->scrollbar_.HandleMouseDown(
                    GetScrollbarTrackRect(),
                    owner_->GetTotalBodyContentHeight(),
                    local.Height(),
                    event.local_pos_dip,
                    owner_->scroll_offset_y_)) {
                owner_->smooth_scroll_.Cancel(owner_->GetHost(), owner_->scroll_offset_y_);
                CaptureMouse();
                owner_->ArrangeBodyControls();
                Invalidate();
                event.handled = true;
            }
        }
    }

    void OnMouseUp(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        if (owner_->scrollbar_.HandleMouseUp(
                owner_->GetMaxScrollY() > 1.0f, GetScrollbarTrackRect(), event.local_pos_dip)) {
            ReleaseMouseCapture();
            Invalidate();
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        if (owner_ != nullptr && owner_->scrollbar_.dragging) {
            owner_->scrollbar_.dragging = false;
            Invalidate();
        }
    }

private:
    HotspotSubView* owner_ = nullptr;
};

// ============================================================================
// HotspotSubView Implementation
// ============================================================================

HotspotSubView::HotspotSubView() {
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(6.0f);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (is_editing_) {
            ExitEditMode(false);
        }
        if (on_back_requested_) {
            on_back_requested_();
        }
    });

    refresh_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    refresh_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    refresh_btn_->SetIconGlyph(FluentIconGlyph::Refresh, 14.0f);
    refresh_btn_->SetCornerRadius(6.0f);
    refresh_btn_->SetTooltipText(TrZhEnC(L"刷新状态", L"Refresh"));
    refresh_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.radioService != nullptr) {
            ctx_.radioService->RequestRefreshAsync();
        }
    });

    body_viewport_ = std::make_shared<BodyViewportWidget>(this);

    ssid_edit_ = std::make_shared<InlineEditBox>(
        L"",
        TrZhEnC(L"请输入网络名称", L"1\u201332 UTF-8 bytes"));
    ssid_edit_->SetMaxLength(32);
    ssid_edit_->SetShowClearButton(true);
    ssid_edit_->SetPasswordMode(false);
    ssid_edit_->SetCancelOnFocusLost(false);
    ssid_edit_->SetVisible(false);
    ssid_edit_->SetOnTextChanged([this](InlineEditBox*, const std::wstring&) {
        if (is_editing_ && !validation_error_.empty()) {
            validation_error_.clear();
            const float max_scroll = GetMaxScrollY();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
            ArrangeBodyControls();
            Invalidate();
        }
    });
    ssid_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        SubmitEditSave();
    });
    ssid_edit_->SetOnCancel([this](InlineEditBox*) {
        ExitEditMode(true);
    });

    password_edit_ = std::make_shared<InlineEditBox>(
        L"",
        TrZhEnC(L"请输入至少 8 位密码", L"8\u201363 ASCII characters"));
    password_edit_->SetMaxLength(64);
    password_edit_->SetShowClearButton(true);
    password_edit_->SetPasswordMode(true);
    password_edit_->SetCancelOnFocusLost(false);
    password_edit_->SetVisible(false);
    password_edit_->SetOnTextChanged([this](InlineEditBox*, const std::wstring&) {
        if (is_editing_ && !validation_error_.empty()) {
            validation_error_.clear();
            const float max_scroll = GetMaxScrollY();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
            ArrangeBodyControls();
            Invalidate();
        }
    });
    password_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        SubmitEditSave();
    });
    password_edit_->SetOnCancel([this](InlineEditBox*) {
        ExitEditMode(true);
    });

    toggle_pwd_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"显示密码", L"Show"),
        ButtonVisualStyle::Subtle);
    toggle_pwd_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    toggle_pwd_btn_->SetTextFormatRole(TextFormatRole::Caption);
    toggle_pwd_btn_->SetPadding(ThicknessF{4.0f, 2.0f});
    toggle_pwd_btn_->SetCornerRadius(5.0f);
    toggle_pwd_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        show_password_ = !show_password_;
        if (password_edit_) {
            password_edit_->SetPasswordMode(!show_password_);
        }
        ArrangeBodyControls();
        if (!preserve_kb && is_editing_ && password_edit_ && password_edit_->IsVisible()) {
            password_edit_->RequestFocus(false);
        }
        Invalidate();
    });

    edit_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"编辑", L"Edit"),
        ButtonVisualStyle::Standard);
    edit_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    edit_btn_->SetTextFormatRole(TextFormatRole::Caption);
    edit_btn_->SetPadding(ThicknessF{4.0f, 2.0f});
    edit_btn_->SetCornerRadius(5.0f);
    edit_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        EnterEditMode();
    });

    for (size_t i = 0; i < kMaxBandButtons; ++i) {
        auto btn = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Standard);
        btn->SetContentLayout(ButtonContentLayout::TextOnly);
        btn->SetTextFormatRole(TextFormatRole::Caption);
        btn->SetPadding(ThicknessF{3.0f, 2.0f});
        btn->SetCornerRadius(5.0f);
        btn->SetVisible(false);
        btn->SetOnClick([this, i](ButtonControl*, const MouseEvent&) {
            if (i < active_band_options_.size()) {
                editing_band_ = active_band_options_[i];
                ArrangeBodyControls();
                Invalidate();
            }
        });
        band_btns_[i] = std::move(btn);
    }

    save_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"保存", L"Save"),
        ButtonVisualStyle::Accent);
    save_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    save_btn_->SetTextFormatRole(TextFormatRole::Caption);
    save_btn_->SetPadding(ThicknessF{4.0f, 2.0f});
    save_btn_->SetCornerRadius(6.0f);
    save_btn_->SetVisible(false);
    save_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SubmitEditSave();
    });

    cancel_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"取消", L"Cancel"),
        ButtonVisualStyle::Subtle);
    cancel_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    cancel_btn_->SetTextFormatRole(TextFormatRole::Caption);
    cancel_btn_->SetPadding(ThicknessF{4.0f, 2.0f});
    cancel_btn_->SetCornerRadius(6.0f);
    cancel_btn_->SetVisible(false);
    cancel_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        ExitEditMode(true);
    });

    AddChild(back_btn_);
    AddChild(refresh_btn_);
    AddChild(body_viewport_);

    body_viewport_->AddChild(ssid_edit_);
    body_viewport_->AddChild(password_edit_);
    body_viewport_->AddChild(toggle_pwd_btn_);
    body_viewport_->AddChild(edit_btn_);
    for (const auto& btn : band_btns_) {
        body_viewport_->AddChild(btn);
    }
    body_viewport_->AddChild(save_btn_);
    body_viewport_->AddChild(cancel_btn_);
}

void HotspotSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.radioService != nullptr) {
        UpdateSnapshot(ctx_.radioService->GetSnapshot());
    }
}

void HotspotSubView::OnSubViewShown() {
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    scrollbar_.Reset();
    switch_hovered_ = false;
    switch_pressed_ = false;
    show_password_ = false;
    if (password_edit_) {
        password_edit_->SetPasswordMode(true);
    }
    ExitEditMode(false);

    if (ctx_.radioService != nullptr) {
        UpdateSnapshot(ctx_.radioService->GetSnapshot());
        ctx_.radioService->RequestRefreshAsync();
    } else {
        ArrangeBodyControls();
        Invalidate();
    }
}

void HotspotSubView::OnSubViewHidden() {
    switch_hovered_ = false;
    switch_pressed_ = false;
    show_password_ = false;
    if (password_edit_) {
        password_edit_->SetPasswordMode(true);
    }
    ExitEditMode(false);
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    scrollbar_.Reset();
    ArrangeBodyControls();
    Invalidate();
}

void HotspotSubView::UpdateSnapshot(const RadioNetworkSnapshot& snapshot) {
    snapshot_ = snapshot;

    if (refresh_btn_) {
        refresh_btn_->SetTooltipText(TrZhEnC(L"刷新状态", L"Refresh"));
        refresh_btn_->SetEnabled(snapshot_.hotspot_supported && !snapshot_.hotspot_busy);
    }

    if (!CanToggleHotspotSwitch() && (switch_hovered_ || switch_pressed_)) {
        switch_hovered_ = false;
        if (switch_pressed_) {
            switch_pressed_ = false;
            ReleaseMouseCapture();
        }
    }

    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    ArrangeBodyControls();
    Invalidate();
}

bool HotspotSubView::CanToggleHotspotSwitch() const noexcept {
    return snapshot_.hotspot_supported && !snapshot_.hotspot_busy;
}

RectF HotspotSubView::GetToggleSwitchRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float w = 40.0f;
    const float h = 20.0f;
    return RectF::FromXYWH(
        local.Width() - kHorizontalPaddingDip - w,
        (kHeaderHeightDip - h) * 0.5f,
        w,
        h);
}

RectF HotspotSubView::GetBodyViewportRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float top = kHeaderHeightDip + 1.0f;
    return RectF::FromXYWH(
        0.0f,
        top,
        local.Width(),
        (std::max)(0.0f, local.Height() - top));
}

float HotspotSubView::GetPropertiesCardHeight() const noexcept {
    if (!is_editing_) {
        return 124.0f;
    }
    return validation_error_.empty() ? 216.0f : 236.0f;
}

size_t HotspotSubView::GetPlaceholderClientCount() const noexcept {
    const size_t known = snapshot_.hotspot_clients.size();
    if (!snapshot_.hotspot_enabled || snapshot_.hotspot_client_count <= known) {
        return 0;
    }
    const uint32_t max_cap = (snapshot_.hotspot_max_client_count > 0)
        ? (std::max)(snapshot_.hotspot_max_client_count, uint32_t{8})
        : uint32_t{8};
    const size_t capped_total = (std::min)(
        static_cast<size_t>(snapshot_.hotspot_client_count),
        (std::max)(known, static_cast<size_t>(max_cap)));
    return (capped_total > known) ? (capped_total - known) : 0;
}

float HotspotSubView::GetTotalBodyContentHeight() const noexcept {
    float total = kBodyTopPaddingDip + GetPropertiesCardHeight() + kSectionGapDip + kClientHeaderHeightDip + 6.0f;

    const size_t row_count = snapshot_.hotspot_enabled
        ? (snapshot_.hotspot_clients.size() + GetPlaceholderClientCount())
        : 0;

    if (!snapshot_.hotspot_supported || !snapshot_.hotspot_enabled || row_count == 0) {
        total += kEmptyStateBoxHeightDip;
    } else {
        total += static_cast<float>(row_count) * kClientRowHeightDip;
        if (row_count > 1) {
            total += static_cast<float>(row_count - 1) * kClientRowGapDip;
        }
    }

    total += kBodyBottomPaddingDip;
    return total;
}

float HotspotSubView::GetMaxScrollY() const noexcept {
    const RectF vp = GetBodyViewportRectLocal();
    return (std::max)(0.0f, GetTotalBodyContentHeight() - vp.Height());
}

std::vector<HotspotBand> HotspotSubView::GetEditableBands() const {
    std::vector<HotspotBand> bands;
    bands.reserve(kMaxBandButtons);

    if (!snapshot_.hotspot_supported_bands.empty()) {
        for (HotspotBand b : snapshot_.hotspot_supported_bands) {
            if (std::find(bands.begin(), bands.end(), b) == bands.end() &&
                bands.size() < kMaxBandButtons) {
                bands.push_back(b);
            }
        }
    } else {
        bands = {HotspotBand::Auto, HotspotBand::Band2_4GHz, HotspotBand::Band5GHz};
    }

    if (std::find(bands.begin(), bands.end(), editing_band_) == bands.end()) {
        if (bands.size() < kMaxBandButtons) {
            bands.push_back(editing_band_);
        } else if (!bands.empty()) {
            bands.back() = editing_band_;
        }
    }

    return bands;
}

std::wstring HotspotSubView::FormatBandDisplayName(HotspotBand band, bool is_en) {
    switch (band) {
        case HotspotBand::Band2_4GHz:
            return L"2.4 GHz";
        case HotspotBand::Band5GHz:
            return L"5 GHz";
        case HotspotBand::Band6GHz:
            return L"6 GHz";
        case HotspotBand::Auto:
        default:
            return is_en ? L"Any available" : std::wstring(ZhUi(L"任何可用频段"));
    }
}

std::wstring HotspotSubView::FormatBandShortLabel(HotspotBand band, bool is_en) {
    switch (band) {
        case HotspotBand::Band2_4GHz:
            return L"2.4 GHz";
        case HotspotBand::Band5GHz:
            return L"5 GHz";
        case HotspotBand::Band6GHz:
            return L"6 GHz";
        case HotspotBand::Auto:
        default:
            return is_en ? L"Auto" : std::wstring(ZhUi(L"自动"));
    }
}

bool HotspotSubView::ValidateSsidUtf8(std::wstring_view ssid) noexcept {
    if (ssid.empty()) {
        return false;
    }
    for (wchar_t ch : ssid) {
        if (ch < 0x20) {
            return false;
        }
    }
    const int utf8_bytes = ::WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        ssid.data(),
        static_cast<int>(ssid.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    return utf8_bytes >= 1 && utf8_bytes <= 32;
}

bool HotspotSubView::ValidateWpa2Passphrase(std::wstring_view passphrase) noexcept {
    if (passphrase.size() >= 8 && passphrase.size() <= 63) {
        for (wchar_t ch : passphrase) {
            if (ch < 0x20 || ch > 0x7E) {
                return false;
            }
        }
        return true;
    }
    if (passphrase.size() == 64) {
        for (wchar_t ch : passphrase) {
            const bool is_hex =
                (ch >= L'0' && ch <= L'9') ||
                (ch >= L'a' && ch <= L'f') ||
                (ch >= L'A' && ch <= L'F');
            if (!is_hex) {
                return false;
            }
        }
        return true;
    }
    return false;
}

void HotspotSubView::EnterEditMode() {
    if (!snapshot_.hotspot_supported || snapshot_.hotspot_busy) {
        return;
    }

    is_editing_ = true;
    editing_band_ = snapshot_.hotspot_band;
    validation_error_.clear();
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);

    if (ssid_edit_) {
        ssid_edit_->CancelActiveImeComposition();
        ssid_edit_->SetText(snapshot_.hotspot_ssid, false);
    }
    if (password_edit_) {
        password_edit_->CancelActiveImeComposition();
        password_edit_->SetPasswordMode(!show_password_);
        password_edit_->SetText(snapshot_.hotspot_passphrase, false);
    }

    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
    ArrangeBodyControls();
    if (ssid_edit_ && ssid_edit_->IsVisible()) {
        ScrollBodyWidgetIntoView(ssid_edit_.get());
        ssid_edit_->RequestFocus(preserve_kb);
        ssid_edit_->SelectAll();
    }
    Invalidate();
}

void HotspotSubView::ExitEditMode(bool restore_focus_to_self) {
    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
    if (ssid_edit_) {
        ssid_edit_->CancelActiveImeComposition();
    }
    if (password_edit_) {
        password_edit_->CancelActiveImeComposition();
    }
    const bool was_editing = is_editing_;
    is_editing_ = false;
    validation_error_.clear();

    if (was_editing) {
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        ArrangeBodyControls();
        if (restore_focus_to_self && IsEffectivelyVisible()) {
            if (edit_btn_ && edit_btn_->IsVisible() && edit_btn_->IsEnabled()) {
                edit_btn_->RequestFocus(preserve_kb);
            } else {
                RequestFocus(preserve_kb);
            }
        }
        Invalidate();
    }
}

void HotspotSubView::SubmitEditSave() {
    if (!is_editing_) {
        return;
    }
    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();

    const std::wstring ssid = ssid_edit_ ? ssid_edit_->GetText() : std::wstring{};
    const std::wstring passphrase = password_edit_ ? password_edit_->GetText() : std::wstring{};

    if (!ValidateSsidUtf8(ssid)) {
        validation_error_ = TrZhEnC(
            L"网络名称需为 1-32 字节（中文约 10 字内）",
            L"Name must be 1\u201332 UTF-8 bytes");
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        ArrangeBodyControls();
        if (ssid_edit_ && ssid_edit_->IsVisible()) {
            ScrollBodyWidgetIntoView(ssid_edit_.get());
            ssid_edit_->RequestFocus(preserve_kb);
        }
        Invalidate();
        return;
    }

    if (!ValidateWpa2Passphrase(passphrase)) {
        validation_error_ = TrZhEnC(
            L"密码需为 8-63 个英文/符号/数字字符",
            L"Password must be 8\u201363 ASCII characters");
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        ArrangeBodyControls();
        if (password_edit_ && password_edit_->IsVisible()) {
            ScrollBodyWidgetIntoView(password_edit_.get());
            password_edit_->RequestFocus(preserve_kb);
        }
        Invalidate();
        return;
    }

    if (ssid_edit_) {
        ssid_edit_->CancelActiveImeComposition();
    }
    if (password_edit_) {
        password_edit_->CancelActiveImeComposition();
    }

    snapshot_.hotspot_ssid = ssid;
    snapshot_.hotspot_passphrase = passphrase;
    snapshot_.hotspot_band = editing_band_;

    is_editing_ = false;
    validation_error_.clear();
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    ArrangeBodyControls();

    if (ctx_.radioService != nullptr) {
        ctx_.radioService->ConfigureHotspotAsync(ssid, passphrase, editing_band_);
    }

    if (IsEffectivelyVisible()) {
        if (edit_btn_ && edit_btn_->IsVisible() && edit_btn_->IsEnabled()) {
            edit_btn_->RequestFocus(preserve_kb);
        } else {
            RequestFocus(preserve_kb);
        }
    }
    Invalidate();
}

SizeF HotspotSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 368.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void HotspotSubView::Arrange(const RectF& final_rect_dip) {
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

    if (body_viewport_) {
        body_viewport_->SetBounds(GetBodyViewportRectLocal());
    }

    ArrangeBodyControls();
}

void HotspotSubView::ArrangeBodyControls() {
    if (!body_viewport_) {
        return;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const RectF vp_local = body_viewport_->GetLocalBounds();
    const float card_left = kHorizontalPaddingDip;
    const float card_w = (std::max)(120.0f, vp_local.Width() - kHorizontalPaddingDip * 2.0f);
    const float inner_left = card_left + kCardInnerPaddingDip;
    const float inner_right = card_left + card_w - kCardInnerPaddingDip;
    const float inner_w = (std::max)(80.0f, inner_right - inner_left);
    const float card_top = kBodyTopPaddingDip - scroll_offset_y_;

    if (!is_editing_) {
        if (ssid_edit_) {
            ssid_edit_->SetVisible(false);
        }
        if (password_edit_) {
            password_edit_->SetVisible(false);
        }
        for (const auto& btn : band_btns_) {
            if (btn) {
                btn->SetVisible(false);
            }
        }
        if (save_btn_) {
            save_btn_->SetVisible(false);
        }
        if (cancel_btn_) {
            cancel_btn_->SetVisible(false);
        }

        const float edit_w = is_en ? 48.0f : 48.0f;
        const float toggle_w = is_en ? 46.0f : 64.0f;
        const float btn_y = card_top + 6.0f;

        if (edit_btn_) {
            edit_btn_->SetText(TrZhEnC(L"编辑", L"Edit"));
            edit_btn_->SetEnabled(snapshot_.hotspot_supported && !snapshot_.hotspot_busy);
            edit_btn_->SetVisible(true);
            edit_btn_->Arrange(RectF::FromXYWH(inner_right - edit_w, btn_y, edit_w, 24.0f));
        }

        if (toggle_pwd_btn_) {
            toggle_pwd_btn_->SetText(
                show_password_
                    ? TrZhEnC(L"隐藏密码", L"Hide")
                    : TrZhEnC(L"显示密码", L"Show"));
            toggle_pwd_btn_->SetVisualStyle(ButtonVisualStyle::Subtle);
            toggle_pwd_btn_->SetEnabled(!snapshot_.hotspot_passphrase.empty());
            toggle_pwd_btn_->SetVisible(true);
            toggle_pwd_btn_->Arrange(RectF::FromXYWH(
                inner_right - edit_w - 6.0f - toggle_w,
                btn_y,
                toggle_w,
                24.0f));
        }
        return;
    }

    // Edit Mode arrangement
    if (edit_btn_) {
        edit_btn_->SetVisible(false);
    }

    if (ssid_edit_) {
        ssid_edit_->SetPlaceholderText(TrZhEnC(L"请输入网络名称", L"1\u201332 UTF-8 bytes"));
        ssid_edit_->SetVisible(true);
        ssid_edit_->Arrange(RectF::FromXYWH(inner_left, card_top + 28.0f, inner_w, 30.0f));
    }

    const float toggle_w = is_en ? 50.0f : 64.0f;
    const float pw_w = (std::max)(80.0f, inner_w - toggle_w - 6.0f);
    if (password_edit_) {
        password_edit_->SetPlaceholderText(TrZhEnC(L"请输入至少 8 位密码", L"8\u201363 ASCII characters"));
        password_edit_->SetPasswordMode(!show_password_);
        password_edit_->SetVisible(true);
        password_edit_->Arrange(RectF::FromXYWH(inner_left, card_top + 84.0f, pw_w, 30.0f));
    }

    if (toggle_pwd_btn_) {
        toggle_pwd_btn_->SetText(
            show_password_
                ? TrZhEnC(L"隐藏密码", L"Hide")
                : TrZhEnC(L"显示密码", L"Show"));
        toggle_pwd_btn_->SetVisualStyle(ButtonVisualStyle::Standard);
        toggle_pwd_btn_->SetEnabled(true);
        toggle_pwd_btn_->SetVisible(true);
        toggle_pwd_btn_->Arrange(RectF::FromXYWH(inner_right - toggle_w, card_top + 84.0f, toggle_w, 30.0f));
    }

    active_band_options_ = GetEditableBands();
    const size_t band_count = (std::min)(active_band_options_.size(), kMaxBandButtons);
    const float band_gap = 6.0f;
    const float band_btn_w = (band_count > 0)
        ? ((inner_w - static_cast<float>(band_count - 1) * band_gap) / static_cast<float>(band_count))
        : inner_w;

    for (size_t i = 0; i < kMaxBandButtons; ++i) {
        if (!band_btns_[i]) {
            continue;
        }
        if (i < band_count) {
            const HotspotBand b = active_band_options_[i];
            band_btns_[i]->SetText(FormatBandShortLabel(b, is_en));
            band_btns_[i]->SetVisualStyle(
                (b == editing_band_) ? ButtonVisualStyle::Accent : ButtonVisualStyle::Standard);
            band_btns_[i]->SetEnabled(!snapshot_.hotspot_busy);
            band_btns_[i]->SetVisible(true);
            band_btns_[i]->Arrange(RectF::FromXYWH(
                inner_left + static_cast<float>(i) * (band_btn_w + band_gap),
                card_top + 140.0f,
                band_btn_w,
                28.0f));
        } else {
            band_btns_[i]->SetVisible(false);
        }
    }

    const float action_y = card_top + (validation_error_.empty() ? 178.0f : 198.0f);
    if (save_btn_) {
        save_btn_->SetText(TrZhEnC(L"保存", L"Save"));
        save_btn_->SetEnabled(snapshot_.hotspot_supported && !snapshot_.hotspot_busy);
        save_btn_->SetVisible(true);
        save_btn_->Arrange(RectF::FromXYWH(inner_right - 134.0f, action_y, 64.0f, 28.0f));
    }
    if (cancel_btn_) {
        cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
        cancel_btn_->SetEnabled(true);
        cancel_btn_->SetVisible(true);
        cancel_btn_->Arrange(RectF::FromXYWH(inner_right - 64.0f, action_y, 64.0f, 28.0f));
    }
}

void HotspotSubView::OnPaint(const PaintContext& ctx) {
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
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // 1. Header Title + Inline Status Text
    const float title_x = kHorizontalPaddingDip + 34.0f;
    float title_measured_w = is_en ? 104.0f : 60.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                Tr(StringId::QuickSettingsHotspot), TextFormatRole::Body, 130.0f, kHeaderHeightDip, true)) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tl->GetMetrics(&tm))) {
                title_measured_w = tm.widthIncludingTrailingWhitespace;
            }
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    std::wstring_view hdr_status;
    ThemeBrushRole hdr_status_role = ThemeBrushRole::TextSecondary;
    if (!snapshot_.hotspot_status_message.empty()) {
        hdr_status = snapshot_.hotspot_status_message;
        if (snapshot_.hotspot_status_is_error) {
            hdr_status_role = ThemeBrushRole::Danger;
        }
    } else if (!snapshot_.hotspot_supported) {
        hdr_status = TrZhEn(L"不可用", L"Unavailable");
    } else if (snapshot_.hotspot_busy) {
        hdr_status = TrZhEn(L"正在处理...", L"Working...");
    } else if (!snapshot_.hotspot_enabled) {
        hdr_status = TrZhEn(L"已关闭", L"Off");
    } else {
        hdr_status = TrZhEn(L"已开启", L"On");
    }

    const RectF sw_rc = GetToggleSwitchRectLocal();
    const float st_x = title_x + title_measured_w + 10.0f;
    const float st_right = sw_rc.left - 44.0f;
    const float st_w = (std::max)(24.0f, st_right - st_x);
    header_status_rect_ = RectF::FromXYWH(st_x, 0.0f, st_w, kHeaderHeightDip);

    if (!hdr_status.empty() && st_right > st_x + 12.0f) {
        if (ID2D1SolidColorBrush* st_br = mod_brush(hdr_status_role)) {
            if (auto sl = ctx.brushes->GetOrCreateTextLayout(
                    hdr_status, TextFormatRole::Caption, st_w, kHeaderHeightDip, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(st_x, 0.0f), sl.Get(), st_br);
            }
        }
    }

    // 2. Unified Fill-only Pill Toggle Switch in Header
    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, sw_rc, snapshot_.hotspot_enabled, CanToggleHotspotSwitch(),
        is_dark_theme, switch_hovered_, switch_pressed_, op);
    if (IsKbFocusRingVisible() && CanToggleHotspotSwitch()) {
        qs_style::DrawKeyboardFocusRing(
            ctx.dc, ctx.brushes, sw_rc.Inflate(3.0f, 3.0f), sw_rc.Height() * 0.5f + 3.0f, op);
    }

    // 3. Header Bottom 1px Divider (No Footer Divider)
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }

    (void)text_secondary;
}

void HotspotSubView::PaintBodyContent(const PaintContext& ctx) {
    if (!ctx.IsValid() || !body_viewport_) {
        return;
    }

    const RectF vp = body_viewport_->GetLocalBounds();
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
    ID2D1SolidColorBrush* subtle_div = mod_brush(ThemeBrushRole::BorderSubtle, 0.55f);

    const float card_left = kHorizontalPaddingDip;
    const float card_w = (std::max)(120.0f, vp.Width() - kHorizontalPaddingDip * 2.0f);
    const float card_right = card_left + card_w;
    const float inner_left = card_left + kCardInnerPaddingDip;
    const float inner_right = card_right - kCardInnerPaddingDip;
    const float inner_w = (std::max)(80.0f, inner_right - inner_left);

    // ========================================================================
    // Section 1: Properties Card (Read-Only or Inline Edit)
    // ========================================================================
    const float prop_top = kBodyTopPaddingDip - scroll_offset_y_;
    const float prop_h = GetPropertiesCardHeight();
    const RectF prop_rc = RectF::FromXYWH(card_left, prop_top, card_w, prop_h);

    if (prop_rc.bottom >= -2.0f && prop_rc.top <= vp.Height() + 2.0f) {
        if (!is_editing_) {
            // Card top bar caption
            if (text_secondary != nullptr) {
                if (auto hdr_l = ctx.brushes->GetOrCreateTextLayout(
                        TrZhEn(L"网络属性", L"Properties"), TextFormatRole::Caption, 140.0f, 24.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, prop_top + 6.0f), hdr_l.Get(), text_secondary);
                }
            }
            if (subtle_div != nullptr) {
                const float div_y = LayoutEngine::SnapDipToPixel(prop_top + 35.0f, ctx.dpi);
                ctx.dc->DrawLine(D2D1::Point2F(inner_left, div_y), D2D1::Point2F(inner_right, div_y), subtle_div, 1.0f);
            }

            const float val_x = inner_left + (is_en ? 74.0f : 78.0f);
            const float val_w = (std::max)(60.0f, inner_right - val_x);

            auto draw_kv_row = [&](float row_y,
                                   std::wstring_view key_label,
                                   std::wstring_view val_text,
                                   TextFormatRole val_role) {
                if (text_secondary != nullptr) {
                    if (auto kl = ctx.brushes->GetOrCreateTextLayout(
                            key_label, TextFormatRole::Caption, 74.0f, 26.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_y), kl.Get(), text_secondary);
                    }
                }
                if (text_primary != nullptr) {
                    if (auto vl = ctx.brushes->GetOrCreateTextLayout(
                            val_text, val_role, val_w, 26.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(val_x, row_y), vl.Get(), text_primary);
                    }
                }
            };

            const std::wstring ssid_disp = snapshot_.hotspot_ssid.empty() ? L"\u2014" : snapshot_.hotspot_ssid;
            draw_kv_row(
                prop_top + 40.0f,
                TrZhEn(L"网络名称", L"Name"),
                ssid_disp,
                TextFormatRole::Body);

            std::wstring pwd_disp;
            TextFormatRole pwd_role = TextFormatRole::Body;
            if (snapshot_.hotspot_passphrase.empty()) {
                pwd_disp = L"\u2014";
            } else if (show_password_) {
                pwd_disp = snapshot_.hotspot_passphrase;
                pwd_role = TextFormatRole::Monospace;
            } else {
                const size_t mask_len = std::clamp<size_t>(snapshot_.hotspot_passphrase.size(), 8, 12);
                pwd_disp.assign(mask_len, L'\u2022');
            }
            draw_kv_row(
                prop_top + 66.0f,
                TrZhEn(L"网络密码", L"Password"),
                pwd_disp,
                pwd_role);

            const std::wstring band_disp = FormatBandDisplayName(snapshot_.hotspot_band, is_en);
            draw_kv_row(
                prop_top + 92.0f,
                TrZhEn(L"网络频段", L"Band"),
                band_disp,
                TextFormatRole::Body);
        } else {
            // Edit Mode field captions & inline validation message
            auto draw_field_label = [&](float y, std::wstring_view label) {
                if (text_secondary != nullptr) {
                    if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                            label, TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, y), ll.Get(), text_secondary);
                    }
                }
            };

            draw_field_label(
                prop_top + 8.0f,
                TrZhEn(L"网络名称 (SSID)", L"Network name (SSID)"));
            draw_field_label(
                prop_top + 64.0f,
                TrZhEn(L"网络密码 (至少 8 位)", L"Password (8+ characters)"));
            draw_field_label(
                prop_top + 120.0f,
                TrZhEn(L"网络频段", L"Network band"));

            if (!validation_error_.empty()) {
                if (ID2D1SolidColorBrush* err_br = mod_brush(ThemeBrushRole::Danger)) {
                    if (auto el = ctx.brushes->GetOrCreateTextLayout(
                            validation_error_, TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, prop_top + 174.0f), el.Get(), err_br);
                    }
                }
            }
        }
        if (subtle_div != nullptr) {
            const float sep_y = LayoutEngine::SnapDipToPixel(prop_rc.bottom + kSectionGapDip * 0.5f, ctx.dpi);
            ctx.dc->DrawLine(D2D1::Point2F(card_left + 2.0f, sep_y), D2D1::Point2F(card_right - 2.0f, sep_y), subtle_div, 1.0f);
        }
    }

    // ========================================================================
    // Section 2: Connected Devices Header & Device Rows / Empty State
    // ========================================================================
    const float sec2_top = prop_top + prop_h + kSectionGapDip;
    const uint32_t max_clients = (snapshot_.hotspot_max_client_count > 0) ? snapshot_.hotspot_max_client_count : 8;

    if (sec2_top + kClientHeaderHeightDip >= -2.0f && sec2_top <= vp.Height() + 2.0f) {
        if (text_secondary != nullptr) {
            if (auto hl = ctx.brushes->GetOrCreateTextLayout(
                    TrZhEn(L"已连接设备", L"Connected devices"),
                    TextFormatRole::Caption,
                    200.0f,
                    kClientHeaderHeightDip,
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, sec2_top), hl.Get(), text_secondary);
            }
        }

        const std::wstring count_str = std::format(L"{} / {}", snapshot_.hotspot_client_count, max_clients);
        ID2D1SolidColorBrush* count_br =
            (snapshot_.hotspot_client_count > 0) ? text_primary : text_secondary;
        if (count_br != nullptr) {
            if (auto cl = ctx.brushes->CreateTextLayout(
                    count_str, TextFormatRole::Caption, 80.0f, kClientHeaderHeightDip, true)) {
                cl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                ctx.dc->DrawTextLayout(D2D1::Point2F(card_right - 82.0f, sec2_top), cl.Get(), count_br);
            }
        }
    }

    const float list_top = sec2_top + kClientHeaderHeightDip + 6.0f;
    const size_t placeholder_count = GetPlaceholderClientCount();
    const size_t total_rows = snapshot_.hotspot_enabled
        ? (snapshot_.hotspot_clients.size() + placeholder_count)
        : 0;

    if (!snapshot_.hotspot_supported || !snapshot_.hotspot_enabled || total_rows == 0) {
        const RectF empty_rc = RectF::FromXYWH(card_left, list_top, card_w, kEmptyStateBoxHeightDip);
        if (empty_rc.bottom >= -2.0f && empty_rc.top <= vp.Height() + 2.0f) {
            std::wstring_view empty_msg;
            if (!snapshot_.hotspot_supported) {
                empty_msg = TrZhEn(L"当前设备不支持移动热点", L"Mobile hotspot is not supported");
            } else if (!snapshot_.hotspot_enabled) {
                empty_msg = TrZhEn(
                    L"开启移动热点后在此显示已连接设备",
                    L"Turn on mobile hotspot to see connected devices");
            } else {
                empty_msg = TrZhEn(L"暂无已连接的设备", L"No connected devices");
            }

            if (text_secondary != nullptr) {
                if (auto eml = ctx.brushes->CreateTextLayout(
                        empty_msg, TextFormatRole::Caption, card_w - 20.0f, kEmptyStateBoxHeightDip, true)) {
                    eml->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(empty_rc.left + 10.0f, empty_rc.top), eml.Get(), text_secondary);
                }
            }
        }
    } else {
        float row_y = list_top;
        auto draw_client_row = [&](std::wstring_view title, std::wstring_view subtitle, float icon_alpha) {
            const RectF row_rc = RectF::FromXYWH(card_left, row_y, card_w, kClientRowHeightDip);
            row_y += kClientRowHeightDip + kClientRowGapDip;

            if (row_rc.bottom < -2.0f || row_rc.top > vp.Height() + 2.0f) {
                return;
            }

            const RectF icon_rc = RectF::FromXYWH(row_rc.left + 10.0f, row_rc.top + 9.0f, 28.0f, 32.0f);
            if (ID2D1SolidColorBrush* icon_br = mod_brush(ThemeBrushRole::TextSecondary, icon_alpha)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Devices, icon_rc, icon_br, 16.0f);
            }

            const float tx = row_rc.left + 44.0f;
            const float tw = (std::max)(60.0f, row_rc.right - 12.0f - tx);
            if (text_primary != nullptr) {
                if (auto nl = ctx.brushes->GetOrCreateTextLayout(title, TextFormatRole::Body, tw, 20.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(tx, row_rc.top + 6.0f), nl.Get(), text_primary);
                }
            }
            if (text_secondary != nullptr) {
                if (auto sl = ctx.brushes->GetOrCreateTextLayout(subtitle, TextFormatRole::Caption, tw, 18.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(tx, row_rc.top + 26.0f), sl.Get(), text_secondary);
                }
            }
        };

        for (const HotspotClientEntry& entry : snapshot_.hotspot_clients) {
            const std::wstring_view name = !entry.device_name.empty()
                ? std::wstring_view(entry.device_name)
                : TrZhEn(L"已连接设备", L"Connected device");

            std::wstring addr_sub;
            if (!entry.ip_address.empty() && !entry.mac_address.empty()) {
                addr_sub = std::format(L"{}  \u00B7  {}", entry.ip_address, entry.mac_address);
            } else if (!entry.ip_address.empty()) {
                addr_sub = entry.ip_address;
            } else if (!entry.mac_address.empty()) {
                addr_sub = entry.mac_address;
            } else {
                addr_sub = TrZhEnC(L"正在分配地址...", L"Assigning address...");
            }

            draw_client_row(name, addr_sub, 1.0f);
        }

        for (size_t p = 0; p < placeholder_count; ++p) {
            draw_client_row(
                TrZhEn(L"已连接设备", L"Connected device"),
                TrZhEn(L"正在获取设备信息...", L"Acquiring device info..."),
                0.70f);
        }
    }

    // Unified Modern Scrollbar
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 1.0f) {
        const RectF sb_track = ui::InlineVerticalScrollbar::MakeRightTrackRect(
            vp.Width(), 2.0f, vp.Height() - 2.0f);
        scrollbar_.Paint(
            ctx,
            sb_track,
            GetTotalBodyContentHeight(),
            vp.Height(),
            scroll_offset_y_,
            vp.Width(),
            ui::ScrollbarStyle::kFlyoutRightInsetDip);
    }
}

CursorType HotspotSubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (CanToggleHotspotSwitch() &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(local_pos_dip)) {
        return CursorType::Hand;
    }
    return Widget::GetCursorAt(local_pos_dip);
}

std::wstring HotspotSubView::GetTooltipTextAt(PointF local_pos_dip) const {
    if (!snapshot_.hotspot_status_message.empty() && header_status_rect_.Contains(local_pos_dip)) {
        return snapshot_.hotspot_status_message;
    }
    return Widget::GetTooltipTextAt(local_pos_dip);
}

void HotspotSubView::OnMouseMove(MouseEvent& event) {
    const bool sw_hov = CanToggleHotspotSwitch() &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(event.local_pos_dip);
    if (sw_hov != switch_hovered_) {
        switch_hovered_ = sw_hov;
        Invalidate();
    }
}

void HotspotSubView::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (switch_hovered_) {
        switch_hovered_ = false;
        Invalidate();
    }
}

void HotspotSubView::OnMouseDown(MouseEvent& event) {
    if (event.button != MouseButton::Left) {
        return;
    }
    if (CanToggleHotspotSwitch() &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(event.local_pos_dip)) {
        switch_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void HotspotSubView::OnMouseUp(MouseEvent& event) {
    if (event.button != MouseButton::Left || !switch_pressed_) {
        return;
    }
    switch_pressed_ = false;
    ReleaseMouseCapture();
    const bool hit_sw = CanToggleHotspotSwitch() &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(event.local_pos_dip);
    switch_hovered_ = hit_sw;
    if (hit_sw && ctx_.radioService != nullptr) {
        ctx_.radioService->ToggleHotspotAsync();
    }
    Invalidate();
    event.handled = true;
}

void HotspotSubView::OnMouseCaptureLost() {
    if (switch_pressed_) {
        switch_pressed_ = false;
        Invalidate();
    }
}

void HotspotSubView::OnMouseWheel(MouseEvent& event) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            20.0f, GetBodyViewportRectLocal().Height());
        smooth_scroll_.HandleWheel(
            this,
            scroll_offset_y_,
            max_scroll,
            event.wheel_delta,
            notch_dist,
            [this](float new_y) {
                if (std::abs(new_y - scroll_offset_y_) > 0.05f) {
                    scroll_offset_y_ = new_y;
                    ArrangeBodyControls();
                    Invalidate();
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }
}

void HotspotSubView::OnFocusGained() {
    Invalidate();
}

void HotspotSubView::OnFocusLost() {
    Invalidate();
}

bool HotspotSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void HotspotSubView::ScrollBodyWidgetIntoView(Widget* w) {
    if (w == nullptr || !body_viewport_ || w->GetParent() != body_viewport_.get()) {
        return;
    }
    const float vp_h = body_viewport_->GetLocalBounds().Height();
    if (vp_h <= 1.0f) {
        return;
    }
    const RectF rc = w->GetBounds();
    float target = scroll_offset_y_;
    if (rc.bottom > vp_h - 6.0f) {
        target = scroll_offset_y_ + (rc.bottom - (vp_h - 6.0f));
    } else if (rc.top < 6.0f) {
        target = scroll_offset_y_ - (6.0f - rc.top);
    }
    const float clamped = std::clamp(target, 0.0f, GetMaxScrollY());
    if (std::abs(clamped - scroll_offset_y_) > 0.25f) {
        scroll_offset_y_ = clamped;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
        ArrangeBodyControls();
    }
}

void HotspotSubView::OnKeyDown(KeyEvent& event) {
    auto is_usable = [](const auto& w) -> bool {
        return w && w->IsVisible() && w->IsEnabled();
    };
    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool focus_in_edit =
        (cur_focus != nullptr &&
         (cur_focus == ssid_edit_.get() || cur_focus == password_edit_.get()));

    if (event.virtual_key == VK_TAB) {
        std::vector<Widget*> stops;
        if (is_usable(back_btn_)) stops.push_back(back_btn_.get());
        if (is_usable(refresh_btn_)) stops.push_back(refresh_btn_.get());
        if (CanToggleHotspotSwitch()) stops.push_back(this);
        if (is_usable(ssid_edit_)) stops.push_back(ssid_edit_.get());
        if (is_usable(password_edit_)) stops.push_back(password_edit_.get());
        if (is_usable(toggle_pwd_btn_)) stops.push_back(toggle_pwd_btn_.get());
        if (is_usable(edit_btn_)) stops.push_back(edit_btn_.get());
        for (const auto& b : band_btns_) {
            if (is_usable(b)) stops.push_back(b.get());
        }
        if (is_usable(save_btn_)) stops.push_back(save_btn_.get());
        if (is_usable(cancel_btn_)) stops.push_back(cancel_btn_.get());

        if (!stops.empty()) {
            const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
            size_t next_pos = forward ? 0 : (stops.size() - 1);
            for (size_t i = 0; i < stops.size(); ++i) {
                if (stops[i] == cur_focus) {
                    next_pos = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                    break;
                }
            }
            ScrollBodyWidgetIntoView(stops[next_pos]);
            stops[next_pos]->RequestFocus(true);
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_ESCAPE) {
        if (is_editing_) {
            ExitEditMode(true);
            event.handled = true;
            return;
        }
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if (focus_in_edit) {
        return;
    }

    if (event.virtual_key == VK_BACK) {
        if (is_editing_) {
            ExitEditMode(true);
        } else if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        if (CanToggleHotspotSwitch() && ctx_.radioService != nullptr) {
            ctx_.radioService->ToggleHotspotAsync();
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
        event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
        std::vector<Widget*> stops;
        if (is_usable(back_btn_)) stops.push_back(back_btn_.get());
        if (is_usable(refresh_btn_)) stops.push_back(refresh_btn_.get());
        if (CanToggleHotspotSwitch()) stops.push_back(this);
        if (is_usable(ssid_edit_)) stops.push_back(ssid_edit_.get());
        if (is_usable(password_edit_)) stops.push_back(password_edit_.get());
        if (is_usable(toggle_pwd_btn_)) stops.push_back(toggle_pwd_btn_.get());
        if (is_usable(edit_btn_)) stops.push_back(edit_btn_.get());
        for (const auto& b : band_btns_) {
            if (is_usable(b)) stops.push_back(b.get());
        }
        if (is_usable(save_btn_)) stops.push_back(save_btn_.get());
        if (is_usable(cancel_btn_)) stops.push_back(cancel_btn_.get());

        if (!stops.empty()) {
            const bool forward = (event.virtual_key == VK_RIGHT || event.virtual_key == VK_DOWN);
            size_t next_pos = forward ? 0 : (stops.size() - 1);
            for (size_t i = 0; i < stops.size(); ++i) {
                if (stops[i] == cur_focus) {
                    next_pos = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                    break;
                }
            }
            ScrollBodyWidgetIntoView(stops[next_pos]);
            stops[next_pos]->RequestFocus(true);
        }
        event.handled = true;
    }
}

} // namespace liteshell::modules
