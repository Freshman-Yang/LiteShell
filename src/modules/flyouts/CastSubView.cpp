#include "os/pch.h"
#include "CastSubView.h"
#include "QuickSettingsStyle.h"

namespace liteshell::modules {

namespace {

constexpr std::array<ProjectionTopologyMode, 3> kQuickTopologyModes = {
    ProjectionTopologyMode::Clone,
    ProjectionTopologyMode::Extend,
    ProjectionTopologyMode::External,
};

[[nodiscard]] std::wstring FormatTopologyPillLabel(ProjectionTopologyMode mode) {
    switch (mode) {
        case ProjectionTopologyMode::Clone:
            return TrZhEnC(L"复制", L"Duplicate");
        case ProjectionTopologyMode::Extend:
            return TrZhEnC(L"扩展", L"Extend");
        case ProjectionTopologyMode::External:
            return TrZhEnC(L"仅第二屏幕", L"Second only");
        case ProjectionTopologyMode::Internal:
        default:
            return TrZhEnC(L"仅电脑屏幕", L"PC only");
    }
}

[[nodiscard]] std::wstring_view FormatSessionSubtitle(CastSessionState state) noexcept {
    switch (state) {
        case CastSessionState::Connected:
            return TrZhEn(L"已连接", L"Connected");
        case CastSessionState::Connecting:
            return TrZhEn(L"正在连接...", L"Connecting...");
        case CastSessionState::Disconnecting:
            return TrZhEn(L"正在断开...", L"Disconnecting...");
        case CastSessionState::Error:
            return TrZhEn(L"连接失败", L"Connection failed");
        case CastSessionState::Disconnected:
        default:
            return {};
    }
}

[[nodiscard]] std::wstring_view FormatDeviceSubtitle(const CastDeviceEntry& dev) noexcept {
    if (dev.is_connected) {
        return TrZhEn(L"已连接", L"Connected");
    }
    if (dev.is_connecting) {
        return TrZhEn(L"正在连接...", L"Connecting...");
    }
    if (dev.is_infra_cast) {
        return TrZhEn(L"局域网投屏", L"Network display");
    }
    return TrZhEn(L"无线显示器", L"Wireless display");
}

} // namespace

// ============================================================================
// Focus-Tracked Inline PIN Edit Box
// ============================================================================

class CastSubView::PinEditBox final : public InlineEditBox {
public:
    explicit PinEditBox(CastSubView* owner)
        : InlineEditBox(L"", TrZhEnC(L"输入 PIN 码", L"Enter PIN"))
        , owner_(owner) {}

    void OnFocusGained() override {
        InlineEditBox::OnFocusGained();
        if (owner_ != nullptr && IsVisible()) {
            owner_->SetTextInputActiveInternal(true);
        }
    }

    void OnFocusLost() override {
        InlineEditBox::OnFocusLost();
        if (owner_ != nullptr) {
            owner_->SetTextInputActiveInternal(false);
        }
    }

private:
    CastSubView* owner_ = nullptr;
};

// ============================================================================
// Inner Clipped Scrollable Body Viewport (Axis-Aligned Clip, Zero PushLayer)
// ============================================================================

class CastSubView::BodyViewportWidget final : public Widget {
public:
    explicit BodyViewportWidget(CastSubView* owner)
        : owner_(owner) {
        SetClipToBounds(true);
    }

    void OnPaint(const PaintContext& ctx) override {
        if (owner_ != nullptr) {
            owner_->PaintBodyContent(ctx);
        }
    }

    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override {
        if (owner_ == nullptr) {
            return CursorType::Arrow;
        }
        if (owner_->GetMaxScrollY() > 1.0f && GetScrollbarTrackRect().Contains(local_pos_dip)) {
            return CursorType::Arrow;
        }
        if (owner_->HitTestUibcRowInViewport(local_pos_dip)) {
            return CursorType::Hand;
        }
        if (const auto hit = owner_->HitTestDeviceRowInViewport(local_pos_dip); hit.has_value()) {
            const auto& dev = owner_->snapshot_.devices[*hit];
            if (!dev.is_connected && !dev.is_connecting) {
                return CursorType::Hand;
            }
        }
        return CursorType::Arrow;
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
        const BodyLayout layout = owner_->ComputeBodyLayout();
        bool sb_changed = false;
        if (owner_->scrollbar_.HandleMouseMove(
                sb_track,
                layout.total_content_height,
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

        bool dirty = false;
        if (owner_->scrollbar_.UpdateHover(owner_->GetMaxScrollY() > 1.0f, sb_track, event.local_pos_dip)) {
            dirty = true;
        }

        const bool over_sb = (owner_->GetMaxScrollY() > 1.0f && sb_track.Contains(event.local_pos_dip));
        const bool next_uibc_hover = !over_sb && owner_->HitTestUibcRowInViewport(event.local_pos_dip);
        const std::optional<size_t> next_dev_hover =
            (!over_sb && !next_uibc_hover)
                ? owner_->HitTestDeviceRowInViewport(event.local_pos_dip)
                : std::nullopt;

        if (next_uibc_hover != owner_->uibc_hovered_) {
            owner_->uibc_hovered_ = next_uibc_hover;
            dirty = true;
        }
        if (next_dev_hover != owner_->hovered_device_index_) {
            owner_->hovered_device_index_ = next_dev_hover;
            dirty = true;
        }
        if (dirty) {
            Invalidate();
        }
    }

    void OnMouseLeave(MouseEvent& /*event*/) override {
        if (owner_ == nullptr) {
            return;
        }
        bool dirty = false;
        if (owner_->scrollbar_.hovered) {
            owner_->scrollbar_.hovered = false;
            dirty = true;
        }
        if (owner_->uibc_hovered_) {
            owner_->uibc_hovered_ = false;
            dirty = true;
        }
        if (owner_->hovered_device_index_.has_value()) {
            owner_->hovered_device_index_.reset();
            dirty = true;
        }
        if (dirty) {
            Invalidate();
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        const RectF local = GetLocalBounds();
        const BodyLayout layout = owner_->ComputeBodyLayout();
        if (owner_->GetMaxScrollY() > 1.0f &&
            owner_->scrollbar_.HandleMouseDown(
                GetScrollbarTrackRect(),
                layout.total_content_height,
                local.Height(),
                event.local_pos_dip,
                owner_->scroll_offset_y_)) {
            owner_->smooth_scroll_.Cancel(owner_->GetHost(), owner_->scroll_offset_y_);
            CaptureMouse();
            owner_->ArrangeBodyControls();
            Invalidate();
            event.handled = true;
            return;
        }

        if (owner_->HitTestUibcRowInViewport(event.local_pos_dip)) {
            owner_->uibc_pressed_ = true;
            owner_->pressed_device_index_.reset();
            CaptureMouse();
            Invalidate();
            event.handled = true;
            return;
        }

        if (const auto hit = owner_->HitTestDeviceRowInViewport(event.local_pos_dip); hit.has_value()) {
            const auto& dev = owner_->snapshot_.devices[*hit];
            if (!dev.is_connected && !dev.is_connecting) {
                owner_->pressed_device_index_ = hit;
                owner_->uibc_pressed_ = false;
                CaptureMouse();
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
            return;
        }

        if (owner_->uibc_pressed_) {
            owner_->uibc_pressed_ = false;
            ReleaseMouseCapture();
            const bool hit_uibc = owner_->HitTestUibcRowInViewport(event.local_pos_dip);
            owner_->uibc_hovered_ = hit_uibc;
            if (hit_uibc) {
                if (owner_->ctx_.castService != nullptr) {
                    owner_->ctx_.castService->SetAllowRemoteInputAsync(!owner_->snapshot_.uibc_enabled);
                }
            }
            Invalidate();
            event.handled = true;
            return;
        }

        if (owner_->pressed_device_index_.has_value()) {
            const size_t idx = *owner_->pressed_device_index_;
            owner_->pressed_device_index_.reset();
            ReleaseMouseCapture();

            const auto released = owner_->HitTestDeviceRowInViewport(event.local_pos_dip);
            owner_->hovered_device_index_ = released;
            if (released.has_value() && *released == idx && idx < owner_->snapshot_.devices.size()) {
                const auto& dev = owner_->snapshot_.devices[idx];
                if (!dev.is_connected && !dev.is_connecting && owner_->ctx_.castService != nullptr) {
                    owner_->ctx_.castService->ConnectDeviceAsync(dev.aep_id, dev.display_name);
                }
            }
            Invalidate();
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        if (owner_ == nullptr) {
            return;
        }
        bool dirty = false;
        if (owner_->scrollbar_.dragging) {
            owner_->scrollbar_.dragging = false;
            dirty = true;
        }
        if (owner_->uibc_pressed_) {
            owner_->uibc_pressed_ = false;
            dirty = true;
        }
        if (owner_->pressed_device_index_.has_value()) {
            owner_->pressed_device_index_.reset();
            dirty = true;
        }
        if (dirty) {
            Invalidate();
        }
    }

private:
    CastSubView* owner_ = nullptr;
};

// ============================================================================
// CastSubView Implementation
// ============================================================================

CastSubView::CastSubView() {
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(6.0f);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        CancelPinInput(false);
        if (on_back_requested_) {
            on_back_requested_();
        }
    });

    refresh_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    refresh_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    refresh_btn_->SetIconGlyph(FluentIconGlyph::Refresh, 14.0f);
    refresh_btn_->SetCornerRadius(6.0f);
    refresh_btn_->SetTooltipText(TrZhEnC(L"刷新可用显示器", L"Refresh available displays"));
    refresh_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.castService != nullptr) {
            ctx_.castService->RefreshActiveSessionsAsync();
            ctx_.castService->StopDiscovery();
            ctx_.castService->StartDiscovery();
        }
    });

    body_viewport_ = std::make_shared<BodyViewportWidget>(this);

    disconnect_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"断开", L"Disconnect"),
        ButtonVisualStyle::Standard);
    disconnect_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    disconnect_btn_->SetTextFormatRole(TextFormatRole::Caption);
    disconnect_btn_->SetPadding(ThicknessF{6.0f, 2.0f});
    disconnect_btn_->SetCornerRadius(8.0f);
    disconnect_btn_->SetVisible(false);
    disconnect_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.castService != nullptr) {
            ctx_.castService->DisconnectActiveSessionAsync();
        }
    });

    for (size_t i = 0; i < topology_btns_.size(); ++i) {
        const ProjectionTopologyMode mode = kQuickTopologyModes[i];
        auto btn = std::make_shared<ButtonControl>(
            FormatTopologyPillLabel(mode),
            ButtonVisualStyle::Standard);
        btn->SetContentLayout(ButtonContentLayout::TextOnly);
        btn->SetTextFormatRole(TextFormatRole::Caption);
        btn->SetPadding(ThicknessF{4.0f, 2.0f});
        btn->SetCornerRadius(8.0f);
        btn->SetVisible(false);
        btn->SetOnClick([this, mode](ButtonControl*, const MouseEvent&) {
            ApplyQuickTopologyMode(mode);
        });
        topology_btns_[i] = std::move(btn);
    }

    pin_edit_ = std::make_shared<PinEditBox>(this);
    pin_edit_->SetMaxLength(16);
    pin_edit_->SetShowClearButton(true);
    pin_edit_->SetPasswordMode(false);
    pin_edit_->SetCancelOnFocusLost(false);
    pin_edit_->SetVisible(false);
    pin_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        SubmitCeremonyPin();
    });
    pin_edit_->SetOnCancel([this](InlineEditBox*) {
        CancelPinInput(true);
    });

    pin_submit_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"确认", L"Confirm"),
        ButtonVisualStyle::Accent);
    pin_submit_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    pin_submit_btn_->SetTextFormatRole(TextFormatRole::Caption);
    pin_submit_btn_->SetPadding(ThicknessF{6.0f, 2.0f});
    pin_submit_btn_->SetCornerRadius(6.0f);
    pin_submit_btn_->SetVisible(false);
    pin_submit_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SubmitCeremonyPin();
    });

    AddChild(back_btn_);
    AddChild(refresh_btn_);
    AddChild(body_viewport_);

    body_viewport_->AddChild(disconnect_btn_);
    for (const auto& btn : topology_btns_) {
        body_viewport_->AddChild(btn);
    }
    body_viewport_->AddChild(pin_edit_);
    body_viewport_->AddChild(pin_submit_btn_);
}

CastSubView::~CastSubView() = default;

void CastSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    RefreshTopologyIndicator();
    if (ctx_.castService != nullptr) {
        OnCastStateChanged(ctx_.castService->GetSnapshot());
    }
}

void CastSubView::OnSubViewShown() {
    subview_visible_ = true;
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    scrollbar_.Reset();
    uibc_hovered_ = false;
    uibc_pressed_ = false;
    hovered_device_index_.reset();
    pressed_device_index_.reset();
    RefreshTopologyIndicator();

    if (ctx_.castService != nullptr) {
        OnCastStateChanged(ctx_.castService->GetSnapshot());
        ctx_.castService->RefreshActiveSessionsAsync();
        ctx_.castService->StartDiscovery();
    } else {
        ArrangeBodyControls();
        Invalidate();
    }

    if (snapshot_.ceremony_kind == CastCeremonyKind::PinEntry &&
        pin_edit_ && pin_edit_->IsVisible()) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        SetTextInputActiveInternal(true);
        pin_edit_->RequestFocus(preserve_kb);
    }
}

void CastSubView::OnSubViewHidden() {
    subview_visible_ = false;
    uibc_hovered_ = false;
    uibc_pressed_ = false;
    hovered_device_index_.reset();
    pressed_device_index_.reset();
    scrollbar_.Reset();
    CancelPinInput(false);

    if (ctx_.castService != nullptr) {
        ctx_.castService->StopDiscovery();
    }

    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    ArrangeBodyControls();
    Invalidate();
}

void CastSubView::OnCastStateChanged(const CastSnapshot& snapshot) {
    const CastCeremonyKind prev_ceremony = snapshot_.ceremony_kind;
    const CastSessionState prev_state = snapshot_.session_state;
    snapshot_ = snapshot;

    if (refresh_btn_) {
        refresh_btn_->SetTooltipText(TrZhEnC(L"刷新可用显示器", L"Refresh available displays"));
        refresh_btn_->SetEnabled(snapshot_.is_supported);
    }

    if (snapshot_.session_state == CastSessionState::Connected &&
        prev_state != CastSessionState::Connected) {
        RefreshTopologyIndicator();
    }

    if (hovered_device_index_.has_value() && *hovered_device_index_ >= snapshot_.devices.size()) {
        hovered_device_index_.reset();
    }
    if (pressed_device_index_.has_value() && *pressed_device_index_ >= snapshot_.devices.size()) {
        pressed_device_index_.reset();
    }

    const bool entered_pin_entry =
        (snapshot_.ceremony_kind == CastCeremonyKind::PinEntry) &&
        (prev_ceremony != CastCeremonyKind::PinEntry);
    const bool left_pin_entry =
        (prev_ceremony == CastCeremonyKind::PinEntry) &&
        (snapshot_.ceremony_kind != CastCeremonyKind::PinEntry);

    if (entered_pin_entry && pin_edit_) {
        pin_edit_->CancelActiveImeComposition();
        pin_edit_->SetText(L"", false);
    }
    if (left_pin_entry) {
        CancelPinInput(subview_visible_);
    }

    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    ArrangeBodyControls();

    if (subview_visible_ && entered_pin_entry &&
        pin_edit_ && pin_edit_->IsVisible()) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        SetTextInputActiveInternal(true);
        pin_edit_->RequestFocus(preserve_kb);
    }

    Invalidate();
}

void CastSubView::SetTextInputActiveInternal(bool active) {
    if (text_input_active_ == active) {
        return;
    }
    text_input_active_ = active;
    if (text_input_active_cb_) {
        text_input_active_cb_(active);
    }
}

void CastSubView::CancelPinInput(bool restore_focus_to_self) {
    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
    if (pin_edit_) {
        pin_edit_->CancelActiveImeComposition();
        pin_edit_->SetText(L"", false);
    }
    SetTextInputActiveInternal(false);
    if (restore_focus_to_self && IsEffectivelyVisible()) {
        RequestFocus(preserve_kb);
    }
}

void CastSubView::SubmitCeremonyPin() {
    if (snapshot_.ceremony_kind != CastCeremonyKind::PinEntry || !pin_edit_) {
        return;
    }
    const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
    const std::wstring pin = pin_edit_->GetText();
    if (pin.empty()) {
        pin_edit_->RequestFocus(preserve_kb);
        return;
    }

    pin_edit_->CancelActiveImeComposition();
    pin_edit_->SetText(L"", false);
    SetTextInputActiveInternal(false);

    if (ctx_.castService != nullptr) {
        ctx_.castService->SubmitCeremonyPinAsync(pin);
    }
    if (IsEffectivelyVisible()) {
        RequestFocus(preserve_kb);
    }
    Invalidate();
}

void CastSubView::ApplyQuickTopologyMode(ProjectionTopologyMode mode) {
    const UINT32 flags = ProjectionSubView::ToSetDisplayConfigFlag(mode) | SDC_APPLY;
    const LONG ret = ::SetDisplayConfig(0, nullptr, 0, nullptr, flags);
    if (ret == ERROR_SUCCESS) {
        active_topology_mode_ = mode;
    } else {
        RefreshTopologyIndicator();
    }
    if (on_projection_mode_clicked_) {
        on_projection_mode_clicked_();
    }
    ArrangeBodyControls();
    Invalidate();
}

void CastSubView::RefreshTopologyIndicator() noexcept {
    active_topology_mode_ = ProjectionSubView::QuerySystemTopologyMode();
}

bool CastSubView::HasActiveSessionCard() const noexcept {
    return snapshot_.session_state == CastSessionState::Connected ||
           snapshot_.session_state == CastSessionState::Connecting ||
           snapshot_.session_state == CastSessionState::Disconnecting;
}

RectF CastSubView::GetBodyViewportRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float top = kHeaderHeightDip + 1.0f;
    return RectF::FromXYWH(
        0.0f,
        top,
        local.Width(),
        (std::max)(0.0f, local.Height() - top));
}

CastSubView::BodyLayout CastSubView::ComputeBodyLayout() const noexcept {
    BodyLayout out{};
    const RectF vp = body_viewport_ ? body_viewport_->GetLocalBounds() : GetBodyViewportRectLocal();
    out.card_left = kHorizontalPaddingDip;
    out.card_width = (std::max)(120.0f, vp.Width() - kHorizontalPaddingDip * 2.0f);

    float y = kBodyTopPaddingDip;

    // 1. Active Session Bento Card
    if (HasActiveSessionCard()) {
        out.has_active_card = true;
        float card_h = 56.0f; // Header row: icon + device name + subtitle + Disconnect btn
        if (snapshot_.session_state == CastSessionState::Connected) {
            card_h += 42.0f; // 1px divider + quick topology pill strip
            if (snapshot_.uibc_supported) {
                out.has_uibc_row = true;
                out.uibc_row_rc = RectF::FromXYWH(
                    out.card_left + 6.0f,
                    y + card_h + 2.0f,
                    out.card_width - 12.0f,
                    34.0f);
                card_h += 40.0f;
            }
        }
        out.active_card_rc = RectF::FromXYWH(out.card_left, y, out.card_width, card_h);
        y += card_h + kSectionGapDip;
    }

    // 2. Pairing Ceremony Bento Banner
    if (snapshot_.ceremony_kind != CastCeremonyKind::None) {
        out.has_ceremony_card = true;
        float cer_h = 62.0f;
        switch (snapshot_.ceremony_kind) {
            case CastCeremonyKind::PinDisplay:
                cer_h = 84.0f;
                break;
            case CastCeremonyKind::PinEntry:
                cer_h = 74.0f;
                break;
            case CastCeremonyKind::PushButton:
            default:
                cer_h = 56.0f;
                break;
        }
        out.ceremony_card_rc = RectF::FromXYWH(out.card_left, y, out.card_width, cer_h);
        y += cer_h + kSectionGapDip;
    }

    // 3. Status / Error Banner
    if (!snapshot_.status_message.empty()) {
        out.has_status_banner = true;
        const float banner_h = (snapshot_.status_message.size() > 32) ? 42.0f : 32.0f;
        out.status_banner_rc = RectF::FromXYWH(out.card_left, y, out.card_width, banner_h);
        y += banner_h + kSectionGapDip;
    }

    // 4. Discovered Devices Section
    out.devices_header_y = y;
    y += kSectionHeaderHeightDip + 6.0f;
    out.devices_list_y = y;

    if (!snapshot_.is_supported) {
        y += 64.0f;
    } else if (snapshot_.devices.empty()) {
        y += 72.0f;
    } else {
        const size_t n = snapshot_.devices.size();
        y += static_cast<float>(n) * kDeviceRowHeightDip;
        if (n > 1) {
            y += static_cast<float>(n - 1) * kDeviceRowGapDip;
        }
    }

    y += kBodyBottomPaddingDip;
    out.total_content_height = y;
    return out;
}

float CastSubView::GetMaxScrollY() const noexcept {
    const RectF vp = body_viewport_ ? body_viewport_->GetLocalBounds() : GetBodyViewportRectLocal();
    const BodyLayout layout = ComputeBodyLayout();
    return (std::max)(0.0f, layout.total_content_height - vp.Height());
}

RectF CastSubView::GetDeviceRowRectInViewport(const BodyLayout& layout, size_t index) const noexcept {
    const float row_y = layout.devices_list_y - scroll_offset_y_ +
                        static_cast<float>(index) * (kDeviceRowHeightDip + kDeviceRowGapDip);
    return RectF::FromXYWH(layout.card_left, row_y, layout.card_width, kDeviceRowHeightDip);
}

std::optional<size_t> CastSubView::HitTestDeviceRowInViewport(PointF viewport_pt) const noexcept {
    if (!snapshot_.is_supported || snapshot_.devices.empty()) {
        return std::nullopt;
    }
    const BodyLayout layout = ComputeBodyLayout();
    if (viewport_pt.x < layout.card_left || viewport_pt.x > layout.card_left + layout.card_width) {
        return std::nullopt;
    }
    const float rel_y = viewport_pt.y - (layout.devices_list_y - scroll_offset_y_);
    if (rel_y < 0.0f) {
        return std::nullopt;
    }
    const float step = kDeviceRowHeightDip + kDeviceRowGapDip;
    const size_t idx = static_cast<size_t>(rel_y / step);
    if (idx >= snapshot_.devices.size()) {
        return std::nullopt;
    }
    if ((rel_y - static_cast<float>(idx) * step) > kDeviceRowHeightDip) {
        return std::nullopt;
    }
    return idx;
}

bool CastSubView::HitTestUibcRowInViewport(PointF viewport_pt) const noexcept {
    const BodyLayout layout = ComputeBodyLayout();
    if (!layout.has_uibc_row) {
        return false;
    }
    RectF rc = layout.uibc_row_rc;
    rc.top -= scroll_offset_y_;
    rc.bottom -= scroll_offset_y_;
    return rc.Contains(viewport_pt);
}

SizeF CastSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 368.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void CastSubView::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);

    if (back_btn_) {
        back_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }

    if (refresh_btn_) {
        refresh_btn_->Arrange(RectF::FromXYWH(
            final_rect_dip.Width() - qs_style::kHeaderRefreshRightInsetDip - qs_style::kHeaderRefreshBtnSizeDip,
            (kHeaderHeightDip - qs_style::kHeaderRefreshBtnSizeDip) * 0.5f,
            qs_style::kHeaderRefreshBtnSizeDip,
            qs_style::kHeaderRefreshBtnSizeDip));
    }

    if (body_viewport_) {
        body_viewport_->SetBounds(GetBodyViewportRectLocal());
    }

    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    ArrangeBodyControls();
}

void CastSubView::ArrangeBodyControls() {
    if (!body_viewport_) {
        return;
    }

    const BodyLayout layout = ComputeBodyLayout();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // 1. Active Session Card Controls
    if (layout.has_active_card) {
        const float card_top = layout.active_card_rc.top - scroll_offset_y_;
        const float inner_left = layout.card_left + kCardInnerPaddingDip;
        const float inner_right = layout.card_left + layout.card_width - kCardInnerPaddingDip;
        const float inner_w = (std::max)(80.0f, inner_right - inner_left);

        if (disconnect_btn_) {
            const float btn_w = is_en ? 76.0f : 56.0f;
            disconnect_btn_->SetText(TrZhEnC(L"断开", L"Disconnect"));
            disconnect_btn_->SetEnabled(snapshot_.session_state != CastSessionState::Disconnecting);
            disconnect_btn_->SetVisible(true);
            disconnect_btn_->Arrange(RectF::FromXYWH(
                inner_right - btn_w,
                card_top + 15.0f,
                btn_w,
                26.0f));
        }

        const bool show_topology = (snapshot_.session_state == CastSessionState::Connected);
        const float pill_gap = 6.0f;
        const float pill_w = (inner_w - pill_gap * 2.0f) / 3.0f;
        const float pill_y = card_top + 64.0f;

        for (size_t i = 0; i < topology_btns_.size(); ++i) {
            if (!topology_btns_[i]) {
                continue;
            }
            if (show_topology) {
                const ProjectionTopologyMode mode = kQuickTopologyModes[i];
                topology_btns_[i]->SetText(FormatTopologyPillLabel(mode));
                topology_btns_[i]->SetVisualStyle(
                    (mode == active_topology_mode_)
                        ? ButtonVisualStyle::Accent
                        : ButtonVisualStyle::Standard);
                topology_btns_[i]->SetVisible(true);
                topology_btns_[i]->Arrange(RectF::FromXYWH(
                    inner_left + static_cast<float>(i) * (pill_w + pill_gap),
                    pill_y,
                    pill_w,
                    26.0f));
            } else {
                topology_btns_[i]->SetVisible(false);
            }
        }
    } else {
        if (disconnect_btn_) {
            disconnect_btn_->SetVisible(false);
        }
        for (const auto& btn : topology_btns_) {
            if (btn) {
                btn->SetVisible(false);
            }
        }
    }

    // 2. PIN Entry Ceremony Controls
    const bool show_pin_entry =
        layout.has_ceremony_card && (snapshot_.ceremony_kind == CastCeremonyKind::PinEntry);
    if (show_pin_entry) {
        const float cer_top = layout.ceremony_card_rc.top - scroll_offset_y_;
        const float inner_left = layout.card_left + kCardInnerPaddingDip;
        const float inner_right = layout.card_left + layout.card_width - kCardInnerPaddingDip;
        const float inner_w = (std::max)(80.0f, inner_right - inner_left);
        const float submit_w = is_en ? 66.0f : 56.0f;
        const float edit_w = (std::max)(80.0f, inner_w - submit_w - 8.0f);
        const float row_y = cer_top + 32.0f;

        if (pin_edit_) {
            pin_edit_->SetPlaceholderText(TrZhEnC(L"输入 PIN 码", L"Enter PIN"));
            pin_edit_->SetVisible(true);
            pin_edit_->Arrange(RectF::FromXYWH(inner_left, row_y, edit_w, 30.0f));
        }
        if (pin_submit_btn_) {
            pin_submit_btn_->SetText(TrZhEnC(L"确认", L"Confirm"));
            pin_submit_btn_->SetVisible(true);
            pin_submit_btn_->Arrange(RectF::FromXYWH(inner_right - submit_w, row_y, submit_w, 30.0f));
        }
    } else {
        if (pin_edit_) {
            pin_edit_->SetVisible(false);
        }
        if (pin_submit_btn_) {
            pin_submit_btn_->SetVisible(false);
        }
    }
}

void CastSubView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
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
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // Header Title ("投放" / "Cast")
    const float title_x = kHorizontalPaddingDip + 34.0f;
    const float title_w = (std::max)(60.0f, local.Width() - title_x - kHorizontalPaddingDip - 36.0f);
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                TrZhEn(L"投放", L"Cast"),
                TextFormatRole::Body,
                title_w,
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    // 1px Header Divider
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);
    }
}

void CastSubView::PaintBodyContent(const PaintContext& ctx) {
    if (!ctx.IsValid() || !body_viewport_) {
        return;
    }

    const RectF vp = body_viewport_->GetLocalBounds();
    const float op = ctx.accumulated_opacity;
    const BodyLayout layout = ComputeBodyLayout();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    auto mod_brush = [&](ThemeBrushRole role, float extra_a = 1.0f) -> ID2D1SolidColorBrush* {
        if (op >= 0.999f && extra_a >= 0.999f) {
            return ctx.brushes->GetBrush(role);
        }
        ColorRgba c = ctx.brushes->GetBrushColor(role);
        c.a *= (op * extra_a);
        return ctx.brushes->GetOrCreateSolidBrush(c);
    };

    const ColorRgba text_pri_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (text_pri_raw.r > 0.5f);
    ID2D1SolidColorBrush* text_primary = mod_brush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* text_secondary = mod_brush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::AccentTextFill);
    ID2D1SolidColorBrush* subtle_div = mod_brush(ThemeBrushRole::BorderSubtle, 0.45f);

    // ========================================================================
    // 1. Active Session Section (Wi-Fi style frameless, no resting box)
    // ========================================================================
    if (layout.has_active_card) {
        RectF card_rc = layout.active_card_rc;
        card_rc.top -= scroll_offset_y_;
        card_rc.bottom -= scroll_offset_y_;

        if (card_rc.bottom >= -2.0f && card_rc.top <= vp.Height() + 2.0f) {
            if (snapshot_.session_state == CastSessionState::Connected) {
                qs_style::PaintFramelessRowBackground(
                    ctx.dc, ctx.brushes, card_rc, true, false, false, op, 6.0f, 0.65f);
            } else if (subtle_div != nullptr) {
                const float sep_y = LayoutEngine::SnapDipToPixel(card_rc.bottom + 4.0f, ctx.dpi);
                ctx.dc->DrawLine(D2D1::Point2F(card_rc.left + 2.0f, sep_y), D2D1::Point2F(card_rc.right - 2.0f, sep_y), subtle_div, 1.0f);
            }

            const float inner_left = card_rc.left + kCardInnerPaddingDip;
            const float inner_right = card_rc.right - kCardInnerPaddingDip;
            const float disconnect_reserve = is_en ? 84.0f : 64.0f;

            // Icon pill badge
            const RectF badge_rc = RectF::FromXYWH(inner_left, card_rc.top + 12.0f, 32.0f, 32.0f);
            ID2D1SolidColorBrush* badge_bg = (snapshot_.session_state == CastSessionState::Connected)
                ? mod_brush(ThemeBrushRole::Accent, 0.18f)
                : mod_brush(ThemeBrushRole::HoverOverlay, 0.90f);
            if (badge_bg != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom),
                        8.0f,
                        8.0f),
                    badge_bg);
            }
            ID2D1SolidColorBrush* badge_icon_br =
                (snapshot_.session_state == CastSessionState::Connected && accent_brush != nullptr)
                    ? accent_brush
                    : text_primary;
            if (badge_icon_br != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CastConnect, badge_rc, badge_icon_br, 16.0f);
            }

            // Device Name & Session Status
            const float text_x = badge_rc.right + 10.0f;
            const float text_w = (std::max)(40.0f, inner_right - disconnect_reserve - text_x);
            const std::wstring_view dev_title = snapshot_.active_device_name.empty()
                ? TrZhEn(L"无线显示器", L"Wireless display")
                : std::wstring_view(snapshot_.active_device_name);

            if (text_primary != nullptr) {
                if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                        dev_title, TextFormatRole::Body, text_w, 20.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, card_rc.top + 9.0f), tl.Get(), text_primary);
                }
            }

            const std::wstring_view sub_text = FormatSessionSubtitle(snapshot_.session_state);
            ID2D1SolidColorBrush* sub_br =
                (snapshot_.session_state == CastSessionState::Connected && accent_brush != nullptr)
                    ? accent_brush
                    : text_secondary;
            if (!sub_text.empty() && sub_br != nullptr) {
                if (auto sl = ctx.brushes->GetOrCreateTextLayout(
                        sub_text, TextFormatRole::Caption, text_w, 16.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, card_rc.top + 30.0f), sl.Get(), sub_br);
                }
            }

            // Connected extras: divider + topology strip + optional UIBC toggle row
            if (snapshot_.session_state == CastSessionState::Connected) {
                if (subtle_div != nullptr) {
                    const float div_y = LayoutEngine::SnapDipToPixel(card_rc.top + 56.0f, ctx.dpi);
                    ctx.dc->DrawLine(
                        D2D1::Point2F(inner_left, div_y),
                        D2D1::Point2F(inner_right, div_y),
                        subtle_div,
                        1.0f);
                }

                if (layout.has_uibc_row) {
                    RectF uibc_rc = layout.uibc_row_rc;
                    uibc_rc.top -= scroll_offset_y_;
                    uibc_rc.bottom -= scroll_offset_y_;

                    const D2D1_ROUNDED_RECT uibc_rr = D2D1::RoundedRect(
                        D2D1::RectF(uibc_rc.left, uibc_rc.top, uibc_rc.right, uibc_rc.bottom),
                        8.0f,
                        8.0f);
                    if (uibc_pressed_) {
                        if (auto* pr_br = mod_brush(ThemeBrushRole::PressedOverlay)) {
                            ctx.dc->FillRoundedRectangle(uibc_rr, pr_br);
                        }
                    } else if (uibc_hovered_) {
                        if (auto* hv_br = mod_brush(ThemeBrushRole::HoverOverlay)) {
                            ctx.dc->FillRoundedRectangle(uibc_rr, hv_br);
                        }
                    }

                    // Unified Fill-only pill toggle switch
                    constexpr float kSwW = qs_style::kSwitchWidthDip;
                    constexpr float kSwH = qs_style::kSwitchHeightDip;
                    const RectF sw_rc = RectF::FromXYWH(
                        uibc_rc.right - 6.0f - kSwW,
                        uibc_rc.top + (uibc_rc.Height() - kSwH) * 0.5f,
                        kSwW,
                        kSwH);

                    const float lbl_x = uibc_rc.left + 6.0f;
                    const float lbl_w = (std::max)(40.0f, sw_rc.left - 8.0f - lbl_x);
                    if (text_primary != nullptr) {
                        if (auto ul = ctx.brushes->GetOrCreateTextLayout(
                                TrZhEn(L"允许鼠标、键盘和触控输入", L"Allow mouse, keyboard & touch input"),
                                TextFormatRole::Caption,
                                lbl_w,
                                uibc_rc.Height(),
                                true)) {
                            ctx.dc->DrawTextLayout(D2D1::Point2F(lbl_x, uibc_rc.top), ul.Get(), text_primary);
                        }
                    }

                    qs_style::DrawToggleSwitch(
                        ctx.dc, ctx.brushes, sw_rc, snapshot_.uibc_enabled, true, is_dark_theme, uibc_hovered_, uibc_pressed_, op);
                    if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::UibcRow) {
                        qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, uibc_rc, 8.0f, op);
                    }
                }
            }
        }
    }

    // ========================================================================
    // 2. Pairing Ceremony Bento Banner
    // ========================================================================
    if (layout.has_ceremony_card) {
        RectF cer_rc = layout.ceremony_card_rc;
        cer_rc.top -= scroll_offset_y_;
        cer_rc.bottom -= scroll_offset_y_;

        if (cer_rc.bottom >= -2.0f && cer_rc.top <= vp.Height() + 2.0f) {
            if (subtle_div != nullptr) {
                const float sep_y = LayoutEngine::SnapDipToPixel(cer_rc.bottom + 4.0f, ctx.dpi);
                ctx.dc->DrawLine(D2D1::Point2F(cer_rc.left + 2.0f, sep_y), D2D1::Point2F(cer_rc.right - 2.0f, sep_y), subtle_div, 1.0f);
            }

            const float inner_left = cer_rc.left + kCardInnerPaddingDip;
            const float inner_w = (std::max)(80.0f, cer_rc.Width() - kCardInnerPaddingDip * 2.0f);

            if (snapshot_.ceremony_kind == CastCeremonyKind::PinDisplay) {
                if (text_secondary != nullptr) {
                    if (auto pl = ctx.brushes->CreateTextLayout(
                            TrZhEn(L"请在目标设备上确认 PIN 码", L"Confirm PIN on target display"),
                            TextFormatRole::Caption,
                            inner_w,
                            18.0f,
                            true)) {
                        pl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, cer_rc.top + 10.0f), pl.Get(), text_secondary);
                    }
                }

                // Soft pill backdrop behind PIN digits
                const RectF pin_box = RectF::FromXYWH(inner_left, cer_rc.top + 34.0f, inner_w, 38.0f);
                if (auto* pin_bg = mod_brush(ThemeBrushRole::BgElevated, 0.72f)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(pin_box.left, pin_box.top, pin_box.right, pin_box.bottom),
                            8.0f,
                            8.0f),
                        pin_bg);
                }
                if (text_primary != nullptr) {
                    const std::wstring_view pin_str =
                        snapshot_.ceremony_pin.empty() ? std::wstring_view(L"\u2014") : std::wstring_view(snapshot_.ceremony_pin);
                    if (auto dl = ctx.brushes->CreateTextLayout(
                            pin_str, TextFormatRole::Title, pin_box.Width(), pin_box.Height(), true)) {
                        dl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(D2D1::Point2F(pin_box.left, pin_box.top), dl.Get(), text_primary);
                    }
                }
            } else if (snapshot_.ceremony_kind == CastCeremonyKind::PushButton) {
                const RectF icon_rc = RectF::FromXYWH(inner_left, cer_rc.top, 24.0f, cer_rc.Height());
                if (accent_brush != nullptr) {
                    ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Info, icon_rc, accent_brush, 18.0f);
                }
                const float msg_x = icon_rc.right + 10.0f;
                const float msg_w = (std::max)(60.0f, cer_rc.right - kCardInnerPaddingDip - msg_x);
                if (text_primary != nullptr) {
                    if (auto ml = ctx.brushes->CreateTextLayout(
                            TrZhEn(L"请在目标设备上确认连接", L"Confirm connection on target display"),
                            TextFormatRole::Body,
                            msg_w,
                            cer_rc.Height() - 12.0f,
                            false)) {
                        ml->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                        ctx.dc->DrawTextLayout(D2D1::Point2F(msg_x, cer_rc.top + 6.0f), ml.Get(), text_primary);
                    }
                }
            } else if (snapshot_.ceremony_kind == CastCeremonyKind::PinEntry) {
                if (text_secondary != nullptr) {
                    if (auto pl = ctx.brushes->GetOrCreateTextLayout(
                            TrZhEn(L"请输入目标设备上显示的 PIN 码", L"Enter PIN shown on target display"),
                            TextFormatRole::Caption,
                            inner_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, cer_rc.top + 9.0f), pl.Get(), text_secondary);
                    }
                }
            }
        }
    }

    // ========================================================================
    // 3. Status / Error Banner
    // ========================================================================
    if (layout.has_status_banner) {
        RectF st_rc = layout.status_banner_rc;
        st_rc.top -= scroll_offset_y_;
        st_rc.bottom -= scroll_offset_y_;

        if (st_rc.bottom >= -2.0f && st_rc.top <= vp.Height() + 2.0f) {
            if (snapshot_.status_is_error) {
                const D2D1_ROUNDED_RECT st_rr = D2D1::RoundedRect(
                    D2D1::RectF(st_rc.left, st_rc.top, st_rc.right, st_rc.bottom),
                    6.0f,
                    6.0f);
                if (ID2D1SolidColorBrush* bg_br = mod_brush(ThemeBrushRole::Danger, 0.12f)) {
                    ctx.dc->FillRoundedRectangle(st_rr, bg_br);
                }
            }

            ID2D1SolidColorBrush* fg_br = snapshot_.status_is_error
                ? mod_brush(ThemeBrushRole::Danger)
                : text_secondary;
            const FluentIconGlyph st_glyph = snapshot_.status_is_error
                ? FluentIconGlyph::ErrorBadge
                : FluentIconGlyph::Info;

            const RectF icon_rc = RectF::FromXYWH(st_rc.left + 8.0f, st_rc.top, 18.0f, st_rc.Height());
            if (fg_br != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, st_glyph, icon_rc, fg_br, 13.0f);

                const float msg_x = icon_rc.right + 6.0f;
                const float msg_w = (std::max)(40.0f, st_rc.right - 10.0f - msg_x);
                if (auto ml = ctx.brushes->CreateTextLayout(
                        snapshot_.status_message,
                        TextFormatRole::Caption,
                        msg_w,
                        st_rc.Height() - 4.0f,
                        true)) {
                    ml->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(msg_x, st_rc.top + 2.0f), ml.Get(), fg_br);
                }
            }
        }
    }

    // ========================================================================
    // 4. Discovered Devices Section Header & Rows / Empty States
    // ========================================================================
    const float hdr_y = layout.devices_header_y - scroll_offset_y_;
    if (hdr_y + kSectionHeaderHeightDip >= -2.0f && hdr_y <= vp.Height() + 2.0f) {
        if (text_secondary != nullptr) {
            const float scan_w = snapshot_.is_scanning ? 76.0f : 0.0f;
            const float sec_w = (std::max)(80.0f, layout.card_width - scan_w - 4.0f);
            if (auto hl = ctx.brushes->GetOrCreateTextLayout(
                    TrZhEn(L"可用的无线显示器", L"Available wireless displays"),
                    TextFormatRole::Caption,
                    sec_w,
                    kSectionHeaderHeightDip,
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(layout.card_left + 2.0f, hdr_y), hl.Get(), text_secondary);
            }

            if (snapshot_.is_scanning) {
                if (auto sl = ctx.brushes->CreateTextLayout(
                        TrZhEn(L"正在搜索...", L"Searching..."),
                        TextFormatRole::Caption,
                        74.0f,
                        kSectionHeaderHeightDip,
                        true)) {
                    sl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(layout.card_left + layout.card_width - 76.0f, hdr_y),
                        sl.Get(),
                        text_secondary);
                }
            }
        }
    }

    if (!snapshot_.is_supported || snapshot_.devices.empty()) {
        const float empty_h = snapshot_.is_supported ? 72.0f : 64.0f;
        const RectF empty_rc = RectF::FromXYWH(
            layout.card_left,
            layout.devices_list_y - scroll_offset_y_,
            layout.card_width,
            empty_h);
        if (empty_rc.bottom >= -2.0f && empty_rc.top <= vp.Height() + 2.0f) {
            if (text_secondary != nullptr) {
                const std::wstring_view msg = !snapshot_.is_supported
                    ? TrZhEn(L"当前设备不支持无线投屏", L"This device does not support Miracast")
                    : TrZhEn(
                          L"未发现附近的无线显示器，请确保目标设备已开启投屏",
                          L"No wireless displays found nearby");
                if (auto el = ctx.brushes->CreateTextLayout(
                        msg,
                        TextFormatRole::Caption,
                        empty_rc.Width() - 24.0f,
                        empty_rc.Height() - 16.0f,
                        false)) {
                    el->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                    el->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(empty_rc.left + 12.0f, empty_rc.top + 8.0f),
                        el.Get(),
                        text_secondary);
                }
            }
        }
    } else {
        for (size_t i = 0; i < snapshot_.devices.size(); ++i) {
            const RectF row_rc = GetDeviceRowRectInViewport(layout, i);
            if (row_rc.bottom < -2.0f || row_rc.top > vp.Height() + 2.0f) {
                continue;
            }

            const CastDeviceEntry& dev = snapshot_.devices[i];
            const bool is_hovered = (hovered_device_index_.has_value() && *hovered_device_index_ == i);
            const bool is_pressed = (pressed_device_index_.has_value() && *pressed_device_index_ == i);

            qs_style::PaintFramelessRowBackground(
                ctx.dc,
                ctx.brushes,
                row_rc,
                dev.is_connected,
                is_hovered && !dev.is_connected && !dev.is_connecting,
                is_pressed,
                op,
                6.0f);
            if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::DeviceRow && kb_focus_index_ == i) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
            }

            // Left accent indicator pill when connected
            if (dev.is_connected && accent_brush != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(row_rc.left + 4.0f, row_rc.top + 14.0f, row_rc.left + 7.0f, row_rc.bottom - 14.0f),
                        1.5f,
                        1.5f),
                    accent_brush);
            }

            // Left Device Icon
            const FluentIconGlyph icon_glyph =
                dev.is_infra_cast ? FluentIconGlyph::SecondScreen : FluentIconGlyph::CastConnect;
            const RectF icon_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top, 26.0f, row_rc.Height());
            ID2D1SolidColorBrush* icon_br =
                (dev.is_connected && accent_brush != nullptr) ? accent_brush : text_primary;
            if (icon_br != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rc, icon_br, 17.0f);
            }

            // Title & Subtitle (keep regular Body weight)
            const float text_x = icon_rc.right + 10.0f;
            const float right_pad = dev.is_connected ? 32.0f : 12.0f;
            const float text_w = (std::max)(40.0f, row_rc.right - right_pad - text_x);

            const std::wstring_view title_sv = dev.display_name.empty()
                ? TrZhEn(L"无线显示器", L"Wireless display")
                : std::wstring_view(dev.display_name);
            if (text_primary != nullptr) {
                if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                        title_sv, TextFormatRole::Body, text_w, 20.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 6.0f), tl.Get(), text_primary);
                }
            }

            ID2D1SolidColorBrush* sub_br =
                (dev.is_connected && accent_brush != nullptr) ? accent_brush : text_secondary;
            if (sub_br != nullptr) {
                if (auto sl = ctx.brushes->GetOrCreateTextLayout(
                        FormatDeviceSubtitle(dev), TextFormatRole::Caption, text_w, 16.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 26.0f), sl.Get(), sub_br);
                }
            }

            // Trailing CheckMark on connected display
            if (dev.is_connected && accent_brush != nullptr) {
                const RectF check_rc = RectF::FromXYWH(row_rc.right - 28.0f, row_rc.top, 22.0f, row_rc.Height());
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, check_rc, accent_brush, 13.0f);
            }
        }
    }

    // 5. Sleek Capsule Scrollbar (when overflowing)
    if (GetMaxScrollY() > 1.0f) {
        scrollbar_.Paint(
            ctx,
            body_viewport_->GetScrollbarTrackRect(),
            layout.total_content_height,
            vp.Height(),
            scroll_offset_y_,
            vp.Width());
    }
}

void CastSubView::OnMouseWheel(MouseEvent& event) {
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

void CastSubView::OnFocusGained() {
    EnsureValidKbFocus();
    Invalidate();
}

void CastSubView::OnFocusLost() {
    Invalidate();
}

bool CastSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void CastSubView::ScrollViewportRectIntoView(const RectF& vp_rc) {
    if (!body_viewport_) {
        return;
    }
    const float vp_h = body_viewport_->GetLocalBounds().Height();
    if (vp_h <= 1.0f) {
        return;
    }
    float target = scroll_offset_y_;
    if (vp_rc.bottom > vp_h - 6.0f) {
        target = scroll_offset_y_ + (vp_rc.bottom - (vp_h - 6.0f));
    } else if (vp_rc.top < 6.0f) {
        target = scroll_offset_y_ - (6.0f - vp_rc.top);
    }
    const float clamped = std::clamp(target, 0.0f, GetMaxScrollY());
    if (std::abs(clamped - scroll_offset_y_) > 0.25f) {
        scroll_offset_y_ = clamped;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
        ArrangeBodyControls();
    }
}

void CastSubView::ScrollBodyWidgetIntoView(Widget* w) {
    if (w == nullptr || !body_viewport_ || w->GetParent() != body_viewport_.get()) {
        return;
    }
    ScrollViewportRectIntoView(w->GetBounds());
}

void CastSubView::EnsureValidKbFocus() noexcept {
    const BodyLayout layout = ComputeBodyLayout();
    if (kb_focus_kind_ == KbFocusKind::UibcRow && layout.has_uibc_row) {
        return;
    }
    if (kb_focus_kind_ == KbFocusKind::DeviceRow && !snapshot_.devices.empty()) {
        if (kb_focus_index_ >= snapshot_.devices.size()) {
            kb_focus_index_ = snapshot_.devices.size() - 1;
        }
        return;
    }
    if (!snapshot_.devices.empty()) {
        kb_focus_kind_ = KbFocusKind::DeviceRow;
        kb_focus_index_ = 0;
    } else if (layout.has_uibc_row) {
        kb_focus_kind_ = KbFocusKind::UibcRow;
        kb_focus_index_ = 0;
    } else {
        kb_focus_kind_ = KbFocusKind::None;
        kb_focus_index_ = 0;
    }
}

void CastSubView::FocusCustomTarget(KbFocusKind kind, size_t idx, bool from_kb) {
    kb_focus_kind_ = kind;
    kb_focus_index_ = idx;
    EnsureValidKbFocus();
    const BodyLayout layout = ComputeBodyLayout();
    if (kb_focus_kind_ == KbFocusKind::UibcRow && layout.has_uibc_row) {
        RectF rc = layout.uibc_row_rc;
        rc.top -= scroll_offset_y_;
        rc.bottom -= scroll_offset_y_;
        ScrollViewportRectIntoView(rc);
    } else if (kb_focus_kind_ == KbFocusKind::DeviceRow && kb_focus_index_ < snapshot_.devices.size()) {
        ScrollViewportRectIntoView(GetDeviceRowRectInViewport(layout, kb_focus_index_));
    }
    RequestFocus(from_kb);
    Invalidate();
}

void CastSubView::OnKeyDown(KeyEvent& event) {
    auto is_usable = [](const auto& w) -> bool {
        return w && w->IsVisible() && w->IsEnabled();
    };
    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool focus_in_pin = (cur_focus != nullptr && cur_focus == pin_edit_.get());
    const BodyLayout layout = ComputeBodyLayout();

    if (event.virtual_key == VK_TAB) {
        struct Stop {
            Widget* widget{nullptr};
            KbFocusKind kind{KbFocusKind::None};
            size_t idx{0};
        };
        std::vector<Stop> stops;
        if (is_usable(back_btn_)) stops.push_back({back_btn_.get()});
        if (is_usable(refresh_btn_)) stops.push_back({refresh_btn_.get()});
        if (is_usable(disconnect_btn_)) stops.push_back({disconnect_btn_.get()});
        for (const auto& b : topology_btns_) {
            if (is_usable(b)) stops.push_back({b.get()});
        }
        if (layout.has_uibc_row) {
            stops.push_back({nullptr, KbFocusKind::UibcRow, 0});
        }
        if (is_usable(pin_edit_)) stops.push_back({pin_edit_.get()});
        if (is_usable(pin_submit_btn_)) stops.push_back({pin_submit_btn_.get()});
        if (!snapshot_.devices.empty()) {
            const size_t idx = (kb_focus_kind_ == KbFocusKind::DeviceRow && kb_focus_index_ < snapshot_.devices.size())
                ? kb_focus_index_ : 0;
            stops.push_back({nullptr, KbFocusKind::DeviceRow, idx});
        }

        if (!stops.empty()) {
            const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
            size_t next_pos = forward ? 0 : (stops.size() - 1);
            for (size_t i = 0; i < stops.size(); ++i) {
                const bool match = (stops[i].widget != nullptr)
                    ? (cur_focus == stops[i].widget)
                    : (cur_focus == this && kb_focus_kind_ == stops[i].kind);
                if (match) {
                    next_pos = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                    break;
                }
            }
            const Stop& dst = stops[next_pos];
            if (dst.widget != nullptr) {
                ScrollBodyWidgetIntoView(dst.widget);
                dst.widget->RequestFocus(true);
            } else {
                FocusCustomTarget(dst.kind, dst.idx, true);
            }
        }
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_ESCAPE) {
        if (focus_in_pin || text_input_active_) {
            CancelPinInput(true);
        } else if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if (focus_in_pin) {
        return;
    }

    if (event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    // Header & body button arrow handoff: transfer real focus cleanly!
    if (cur_focus != nullptr && cur_focus != this) {
        if (cur_focus == back_btn_.get() || cur_focus == refresh_btn_.get()) {
            if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
                if (cur_focus == back_btn_.get() && is_usable(refresh_btn_)) {
                    refresh_btn_->RequestFocus(true);
                } else if (cur_focus == refresh_btn_.get() && is_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_DOWN) {
                if (is_usable(disconnect_btn_)) {
                    ScrollBodyWidgetIntoView(disconnect_btn_.get());
                    disconnect_btn_->RequestFocus(true);
                } else if (layout.has_uibc_row) {
                    FocusCustomTarget(KbFocusKind::UibcRow, 0, true);
                } else if (!snapshot_.devices.empty()) {
                    FocusCustomTarget(KbFocusKind::DeviceRow, 0, true);
                }
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_UP) {
                event.handled = true;
            }
            return;
        }
        for (size_t t = 0; t < topology_btns_.size(); ++t) {
            if (cur_focus == topology_btns_[t].get()) {
                if (event.virtual_key == VK_LEFT && t > 0 && is_usable(topology_btns_[t - 1])) {
                    topology_btns_[t - 1]->RequestFocus(true);
                    event.handled = true;
                } else if (event.virtual_key == VK_RIGHT && t + 1 < topology_btns_.size() && is_usable(topology_btns_[t + 1])) {
                    topology_btns_[t + 1]->RequestFocus(true);
                    event.handled = true;
                } else if (event.virtual_key == VK_UP && is_usable(disconnect_btn_)) {
                    ScrollBodyWidgetIntoView(disconnect_btn_.get());
                    disconnect_btn_->RequestFocus(true);
                    event.handled = true;
                } else if (event.virtual_key == VK_DOWN) {
                    if (layout.has_uibc_row) FocusCustomTarget(KbFocusKind::UibcRow, 0, true);
                    else if (!snapshot_.devices.empty()) FocusCustomTarget(KbFocusKind::DeviceRow, 0, true);
                    event.handled = true;
                }
                return;
            }
        }
        if (cur_focus == disconnect_btn_.get()) {
            if (event.virtual_key == VK_UP && is_usable(back_btn_)) {
                back_btn_->RequestFocus(true);
                event.handled = true;
            } else if (event.virtual_key == VK_DOWN) {
                if (is_usable(topology_btns_[0])) {
                    ScrollBodyWidgetIntoView(topology_btns_[0].get());
                    topology_btns_[0]->RequestFocus(true);
                } else if (layout.has_uibc_row) {
                    FocusCustomTarget(KbFocusKind::UibcRow, 0, true);
                } else if (!snapshot_.devices.empty()) {
                    FocusCustomTarget(KbFocusKind::DeviceRow, 0, true);
                }
                event.handled = true;
            }
            return;
        }
        return;
    }

    EnsureValidKbFocus();
    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
        const size_t count = snapshot_.devices.size();
        const bool was_kb = (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
        if (event.virtual_key == VK_HOME) {
            if (layout.has_uibc_row) FocusCustomTarget(KbFocusKind::UibcRow, 0, true);
            else if (count > 0) FocusCustomTarget(KbFocusKind::DeviceRow, 0, true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_END) {
            if (count > 0) FocusCustomTarget(KbFocusKind::DeviceRow, count - 1, true);
            else if (layout.has_uibc_row) FocusCustomTarget(KbFocusKind::UibcRow, 0, true);
            event.handled = true;
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::UibcRow) {
            if (event.virtual_key == VK_UP) {
                if (is_usable(topology_btns_[0])) {
                    ScrollBodyWidgetIntoView(topology_btns_[0].get());
                    topology_btns_[0]->RequestFocus(true);
                } else if (is_usable(disconnect_btn_)) {
                    ScrollBodyWidgetIntoView(disconnect_btn_.get());
                    disconnect_btn_->RequestFocus(true);
                } else if (is_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
            } else if (count > 0) {
                FocusCustomTarget(KbFocusKind::DeviceRow, 0, true);
            }
            event.handled = true;
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::DeviceRow && count > 0) {
            if (event.virtual_key == VK_UP) {
                if (!was_kb) {
                    FocusCustomTarget(KbFocusKind::DeviceRow, count - 1, true);
                } else if (kb_focus_index_ > 0) {
                    FocusCustomTarget(KbFocusKind::DeviceRow, kb_focus_index_ - 1, true);
                } else if (layout.has_uibc_row) {
                    FocusCustomTarget(KbFocusKind::UibcRow, 0, true);
                } else if (is_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
            } else {
                if (!was_kb) {
                    FocusCustomTarget(KbFocusKind::DeviceRow, 0, true);
                } else if (kb_focus_index_ + 1 < count) {
                    FocusCustomTarget(KbFocusKind::DeviceRow, kb_focus_index_ + 1, true);
                }
            }
            event.handled = true;
            return;
        }
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        if (kb_focus_kind_ == KbFocusKind::UibcRow && layout.has_uibc_row) {
            if (ctx_.castService != nullptr) {
                ctx_.castService->SetAllowRemoteInputAsync(!snapshot_.uibc_enabled);
            }
            Invalidate();
            event.handled = true;
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::DeviceRow && kb_focus_index_ < snapshot_.devices.size()) {
            const auto& dev = snapshot_.devices[kb_focus_index_];
            if (!dev.is_connected && !dev.is_connecting && ctx_.castService != nullptr) {
                ctx_.castService->ConnectDeviceAsync(dev.aep_id, dev.display_name);
            }
            Invalidate();
            event.handled = true;
        }
    }
}

} // namespace liteshell::modules
