#include "os/pch.h"
#include "WifiSubView.h"
#include "QuickSettingsStyle.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

WifiSubView::WifiSubView() {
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

    refresh_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    refresh_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    refresh_btn_->SetIconGlyph(FluentIconGlyph::Refresh, 14.0f);
    refresh_btn_->SetCornerRadius(6.0f);
    refresh_btn_->SetTooltipText(TrZhEnC(L"刷新可用网络", L"Refresh available networks"));
    refresh_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.radioService != nullptr) {
            ctx_.radioService->ScanWifiNetworksAsync();
        }
    });

    password_edit_ = std::make_shared<InlineEditBox>(
        L"",
        TrZhEnC(L"输入网络安全密钥", L"Enter network security key"));
    password_edit_->SetPasswordMode(true);
    password_edit_->SetMaxLength(128);
    password_edit_->SetCancelOnFocusLost(false);
    password_edit_->SetShowClearButton(false);
    password_edit_->SetShowPasswordRevealButton(true);
    password_edit_->SetVisible(false);
    password_edit_->SetOnTextChanged([this](InlineEditBox*, const std::wstring&) {
        if (!local_error_ssid_.empty() || !local_error_message_.empty()) {
            local_error_ssid_.clear();
            local_error_message_.clear();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
            ArrangeInlineControls();
            Invalidate();
        }
    });
    password_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        SubmitConnectForSelected();
    });
    password_edit_->SetOnCancel([this](InlineEditBox*) {
        CollapseSelection();
        if (IsEffectivelyVisible()) {
            RequestFocus();
        }
    });

    primary_action_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"连接", L"Connect"),
        ButtonVisualStyle::Accent);
    primary_action_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    primary_action_btn_->SetTextFormatRole(TextFormatRole::Caption);
    primary_action_btn_->SetCornerRadius(6.0f);
    primary_action_btn_->SetVisible(false);
    primary_action_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SubmitConnectForSelected();
    });

    cancel_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"取消", L"Cancel"),
        ButtonVisualStyle::Subtle);
    cancel_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    cancel_btn_->SetTextFormatRole(TextFormatRole::Caption);
    cancel_btn_->SetCornerRadius(6.0f);
    cancel_btn_->SetVisible(false);
    cancel_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        CollapseSelection();
        if (IsEffectivelyVisible()) {
            RequestFocus();
        }
    });

    more_settings_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"更多 WLAN 设置", L"More Wi-Fi settings"),
        ButtonVisualStyle::Subtle);
    more_settings_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    more_settings_btn_->SetTextFormatRole(TextFormatRole::Caption);
    more_settings_btn_->SetCornerRadius(6.0f);
    more_settings_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        ProcessLauncher::OpenUriAsync(L"ms-settings:network-wifi");
        if (on_external_settings_) {
            on_external_settings_();
        }
    });

    AddChild(back_btn_);
    AddChild(refresh_btn_);
    AddChild(password_edit_);
    AddChild(primary_action_btn_);
    AddChild(cancel_btn_);
    AddChild(more_settings_btn_);
}

void WifiSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.radioService != nullptr) {
        UpdateSnapshot(ctx_.radioService->GetSnapshot());
    }
}

void WifiSubView::OnSubViewShown() {
    scroll_offset_y_ = 0.0f;
    scrollbar_.Reset();
    hovered_index_.reset();
    pressed_index_.reset();
    right_pressed_index_.reset();
    auto_connect_hovered_ = false;
    auto_connect_pressed_ = false;
    local_error_ssid_.clear();
    local_error_message_.clear();
    if (ctx_.radioService != nullptr) {
        UpdateSnapshot(ctx_.radioService->GetSnapshot());
        ctx_.radioService->ScanWifiNetworksAsync();
    }
}

void WifiSubView::CollapseSelection() {
    selected_ssid_.clear();
    local_error_ssid_.clear();
    local_error_message_.clear();
    needs_password_input_ = false;
    hide_auto_connect_for_selection_ = false;
    was_selected_connecting_ = false;
    if (password_edit_) {
        password_edit_->SetText(L"", false);
        password_edit_->SetPasswordMode(true);
    }
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
    ArrangeInlineControls();
    Invalidate();
}

void WifiSubView::UpdateSnapshot(const RadioNetworkSnapshot& snapshot) {
    snapshot_ = snapshot;
    if (more_settings_btn_) {
        more_settings_btn_->SetText(TrZhEnC(L"更多 WLAN 设置", L"More Wi-Fi settings"));
    }
    if (refresh_btn_) {
        refresh_btn_->SetTooltipText(TrZhEnC(L"刷新可用网络", L"Refresh available networks"));
        refresh_btn_->SetEnabled(snapshot_.wlan_supported && snapshot_.wlan_enabled);
    }
    if (password_edit_) {
        password_edit_->SetPlaceholderText(TrZhEnC(L"输入网络安全密钥", L"Enter network security key"));
    }
    if (cancel_btn_) {
        cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
    }
    if (primary_action_btn_ && selected_ssid_.empty()) {
        primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
    }

    bool focus_password_box = false;
    bool ensure_selected_visible = false;

    if (!selected_ssid_.empty()) {
        auto it = std::find_if(
            snapshot_.wifi_networks.begin(),
            snapshot_.wifi_networks.end(),
            [this](const WifiNetworkEntry& e) { return e.ssid == selected_ssid_; });
        if (it == snapshot_.wifi_networks.end() || !snapshot_.wlan_enabled) {
            selected_ssid_.clear();
            local_error_ssid_.clear();
            local_error_message_.clear();
            needs_password_input_ = false;
            hide_auto_connect_for_selection_ = false;
            was_selected_connecting_ = false;
        } else {
            if (it->is_connected && local_error_ssid_ == it->ssid) {
                local_error_ssid_.clear();
                local_error_message_.clear();
            }
            const bool prev_needs_pw = needs_password_input_;
            needs_password_input_ = NeedsPasswordInputForEntry(*it);
            const bool now_connecting =
                (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == selected_ssid_);
            const bool has_service_err_for_selected =
                (snapshot_.wifi_status_is_error && snapshot_.wifi_error_ssid == selected_ssid_);
            if (!now_connecting && !it->is_connected &&
                (was_selected_connecting_ || has_service_err_for_selected)) {
                hide_auto_connect_for_selection_ = false;
                if (!GetErrorMessageForEntry(*it).empty()) {
                    ensure_selected_visible = true;
                }
                if (was_selected_connecting_ && needs_password_input_) {
                    focus_password_box = true;
                }
            }
            was_selected_connecting_ = now_connecting;

            if (!prev_needs_pw && needs_password_input_) {
                if (password_edit_) {
                    password_edit_->SetText(L"", false);
                    password_edit_->SetPasswordMode(true);
                }
                ensure_selected_visible = true;
                focus_password_box = true;
            }
        }
    } else {
        local_error_ssid_.clear();
        local_error_message_.clear();
        needs_password_input_ = false;
        hide_auto_connect_for_selection_ = false;
        was_selected_connecting_ = false;
    }

    if (ensure_selected_visible) {
        EnsureSelectedRowVisible();
    } else {
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
    }
    ArrangeInlineControls();
    if (focus_password_box && password_edit_ && password_edit_->IsVisible() && password_edit_->IsEnabled()) {
        password_edit_->RequestFocus();
    }
    Invalidate();
}

RectF WifiSubView::GetToggleSwitchRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const float w = 40.0f;
    const float h = 20.0f;
    return RectF::FromXYWH(
        local.Width() - kHorizontalPaddingDip - w,
        (kHeaderHeightDip - h) * 0.5f,
        w,
        h);
}

RectF WifiSubView::GetListViewportRectLocal() const noexcept {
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

bool WifiSubView::NeedsPasswordInputForEntry(const WifiNetworkEntry& entry) const noexcept {
    if (entry.is_connected || !entry.is_secured) {
        return false;
    }
    if (!entry.has_saved_profile) {
        return true;
    }
    if (snapshot_.wifi_auth_failed && snapshot_.wifi_error_ssid == entry.ssid) {
        return true;
    }
    if (entry.ssid == selected_ssid_ && needs_password_input_ &&
        !snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == entry.ssid) {
        return true;
    }
    return false;
}

std::wstring WifiSubView::GetErrorMessageForEntry(const WifiNetworkEntry& entry) const {
    if (local_error_ssid_ == entry.ssid && !local_error_message_.empty()) {
        return local_error_message_;
    }
    if (!entry.is_connected &&
        snapshot_.wifi_connecting_ssid != entry.ssid &&
        snapshot_.wifi_status_is_error &&
        snapshot_.wifi_error_ssid == entry.ssid &&
        !snapshot_.wifi_status_message.empty()) {
        return snapshot_.wifi_status_message;
    }
    return {};
}

bool WifiSubView::ShouldShowAutoConnectForEntry(const WifiNetworkEntry& entry) const noexcept {
    if (selected_ssid_.empty() || entry.ssid != selected_ssid_ || entry.is_connected) {
        return false;
    }
    if (hide_auto_connect_for_selection_) {
        return false;
    }
    if (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == entry.ssid) {
        return false;
    }
    return true;
}

std::optional<RectF> WifiSubView::GetAutoConnectCheckboxRectForRow(
    const WifiNetworkEntry& entry,
    const RectF& row_rc) const noexcept {
    if (!ShouldShowAutoConnectForEntry(entry)) {
        return std::nullopt;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool show_pw = NeedsPasswordInputForEntry(entry);
    const bool has_err = !GetErrorMessageForEntry(entry).empty();
    const float inner_left = row_rc.left + 38.0f;
    const float cb_w = is_en ? 168.0f : 96.0f;
    const float cb_h = 24.0f;
    const float cb_y = show_pw
        ? (row_rc.top + 82.0f)
        : (row_rc.top + 52.0f + (has_err ? kErrorRowHeightDip : 0.0f));
    return RectF::FromXYWH(inner_left, cb_y, cb_w, cb_h);
}

std::optional<RectF> WifiSubView::GetActiveAutoConnectCheckboxRectLocal() const noexcept {
    if (selected_ssid_.empty() || !snapshot_.wlan_enabled) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    float cursor_y = vp.top - scroll_offset_y_;
    for (const auto& entry : snapshot_.wifi_networks) {
        const float row_h = GetRowHeightForEntry(entry);
        if (entry.ssid == selected_ssid_) {
            const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
            return GetAutoConnectCheckboxRectForRow(entry, row_rc);
        }
        cursor_y += row_h + kRowGapDip;
    }
    return std::nullopt;
}

float WifiSubView::GetRowHeightForEntry(const WifiNetworkEntry& entry) const noexcept {
    if (entry.ssid != selected_ssid_) {
        return kCollapsedRowHeightDip;
    }
    float base_h = kExpandedSimpleHeightDip;
    if (NeedsPasswordInputForEntry(entry)) {
        base_h = ShouldShowAutoConnectForEntry(entry)
            ? kExpandedPasswordAutoHeightDip
            : kExpandedPasswordHeightDip;
    }
    if (!GetErrorMessageForEntry(entry).empty()) {
        base_h += kErrorRowHeightDip;
    }
    return base_h;
}

RectF WifiSubView::GetNetworkRowRectLocal(size_t index) const noexcept {
    const RectF vp = GetListViewportRectLocal();
    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        const float row_h = GetRowHeightForEntry(snapshot_.wifi_networks[i]);
        if (i == index) {
            return RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        }
        cursor_y += row_h + kRowGapDip;
    }
    return RectF{};
}

void WifiSubView::EnsureSelectedRowVisible() noexcept {
    if (selected_ssid_.empty() || !snapshot_.wlan_enabled || snapshot_.wifi_networks.empty()) {
        return;
    }
    const RectF vp = GetListViewportRectLocal();
    if (vp.Height() <= 1.0f) {
        return;
    }

    float content_y = 0.0f;
    float target_top_in_content = -1.0f;
    float target_h = 0.0f;
    for (const auto& entry : snapshot_.wifi_networks) {
        const float h = GetRowHeightForEntry(entry);
        if (entry.ssid == selected_ssid_) {
            target_top_in_content = content_y;
            target_h = h;
            break;
        }
        content_y += h + kRowGapDip;
    }
    if (target_top_in_content < 0.0f) {
        return;
    }

    const float row_top = vp.top - scroll_offset_y_ + target_top_in_content;
    const float row_bottom = row_top + target_h;
    if (row_bottom > vp.bottom - 4.0f) {
        scroll_offset_y_ += (row_bottom - (vp.bottom - 4.0f));
    }
    const float adjusted_top = vp.top - scroll_offset_y_ + target_top_in_content;
    if (adjusted_top < vp.top + 4.0f) {
        scroll_offset_y_ -= ((vp.top + 4.0f) - adjusted_top);
    }
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
}

float WifiSubView::GetTotalListContentHeight() const noexcept {
    if (snapshot_.wifi_networks.empty()) {
        return 0.0f;
    }
    float total = 0.0f;
    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        total += GetRowHeightForEntry(snapshot_.wifi_networks[i]);
        if (i + 1 < snapshot_.wifi_networks.size()) {
            total += kRowGapDip;
        }
    }
    return total;
}

float WifiSubView::GetMaxScrollY() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    return (std::max)(0.0f, GetTotalListContentHeight() - vp.Height());
}

std::optional<size_t> WifiSubView::HitTestNetworkRow(PointF local_pt) const noexcept {
    if (!snapshot_.wlan_enabled || snapshot_.wifi_networks.empty()) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        const float row_h = GetRowHeightForEntry(snapshot_.wifi_networks[i]);
        if (local_pt.y >= cursor_y && local_pt.y <= cursor_y + row_h) {
            return i;
        }
        cursor_y += row_h + kRowGapDip;
    }
    return std::nullopt;
}

SizeF WifiSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 360.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void WifiSubView::Arrange(const RectF& final_rect_dip) {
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

    if (more_settings_btn_) {
        const float footer_top = final_rect_dip.Height() - kFooterHeightDip;
        more_settings_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            footer_top + (kFooterHeightDip - 30.0f) * 0.5f,
            136.0f,
            30.0f));
    }

    ArrangeInlineControls();
}

void WifiSubView::ArrangeInlineControls() {
    if (!password_edit_ || !primary_action_btn_ || !cancel_btn_) {
        return;
    }

    if (selected_ssid_.empty() || !snapshot_.wlan_enabled) {
        password_edit_->SetVisible(false);
        primary_action_btn_->SetVisible(false);
        cancel_btn_->SetVisible(false);
        return;
    }

    const RectF vp = GetListViewportRectLocal();
    float cursor_y = vp.top - scroll_offset_y_;
    const WifiNetworkEntry* target_entry = nullptr;
    float row_top = 0.0f;
    float row_h = 0.0f;

    for (const auto& entry : snapshot_.wifi_networks) {
        const float h = GetRowHeightForEntry(entry);
        if (entry.ssid == selected_ssid_) {
            target_entry = &entry;
            row_top = cursor_y;
            row_h = h;
            break;
        }
        cursor_y += h + kRowGapDip;
    }

    if (target_entry == nullptr) {
        password_edit_->SetVisible(false);
        primary_action_btn_->SetVisible(false);
        cancel_btn_->SetVisible(false);
        return;
    }

    const bool show_pw = NeedsPasswordInputForEntry(*target_entry);
    const bool has_err = !GetErrorMessageForEntry(*target_entry).empty();
    const float err_offset = has_err ? kErrorRowHeightDip : 0.0f;
    const bool is_connecting =
        (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == target_entry->ssid);
    const float inner_left = vp.left + 38.0f;
    const float inner_right = vp.right - 10.0f;
    const float inner_w = (std::max)(80.0f, inner_right - inner_left);

    password_edit_->SetEnabled(!is_connecting);
    primary_action_btn_->SetEnabled(!is_connecting);

    if (show_pw) {
        const float base_btn_y = ShouldShowAutoConnectForEntry(*target_entry)
            ? (row_top + 112.0f)
            : (row_top + 86.0f);
        const float btn_y = base_btn_y + err_offset;
        const RectF edit_rc = RectF::FromXYWH(inner_left, row_top + 48.0f, inner_w, 30.0f);
        const RectF conn_rc = RectF::FromXYWH(inner_right - 132.0f, btn_y, 64.0f, 28.0f);
        const RectF canc_rc = RectF::FromXYWH(inner_right - 62.0f, btn_y, 62.0f, 28.0f);

        const bool in_bounds = (edit_rc.top >= vp.top - 2.0f && canc_rc.bottom <= vp.bottom + 2.0f);
        password_edit_->SetPlaceholderText(TrZhEnC(L"输入网络安全密钥", L"Enter network security key"));
        password_edit_->SetVisible(in_bounds);
        password_edit_->Arrange(edit_rc);

        primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
        primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Accent);
        primary_action_btn_->SetVisible(in_bounds);
        primary_action_btn_->Arrange(conn_rc);

        cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
        cancel_btn_->SetVisible(in_bounds);
        cancel_btn_->Arrange(canc_rc);
    } else {
        password_edit_->SetVisible(false);
        cancel_btn_->SetVisible(false);

        const RectF act_rc = RectF::FromXYWH(
            inner_right - 76.0f,
            row_top + 50.0f + err_offset,
            76.0f,
            28.0f);
        const bool in_bounds = (act_rc.top >= vp.top - 2.0f && act_rc.bottom <= vp.bottom + 2.0f);
        if (target_entry->is_connected) {
            primary_action_btn_->SetText(TrZhEnC(L"断开", L"Disconnect"));
            primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Standard);
        } else {
            primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
            primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Accent);
        }
        primary_action_btn_->SetVisible(in_bounds);
        primary_action_btn_->Arrange(act_rc);
    }

    (void)row_h;
}

void WifiSubView::SubmitConnectForSelected() {
    if (selected_ssid_.empty() || ctx_.radioService == nullptr) {
        return;
    }

    auto it = std::find_if(
        snapshot_.wifi_networks.begin(),
        snapshot_.wifi_networks.end(),
        [this](const WifiNetworkEntry& e) { return e.ssid == selected_ssid_; });
    if (it == snapshot_.wifi_networks.end()) {
        return;
    }

    if (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == it->ssid) {
        return;
    }

    if (it->is_connected) {
        ctx_.radioService->DisconnectWifiAsync();
        CollapseSelection();
        return;
    }

    needs_password_input_ = NeedsPasswordInputForEntry(*it);
    if (needs_password_input_) {
        const std::wstring pw = password_edit_ ? password_edit_->GetText() : std::wstring{};
        if (pw.empty()) {
            local_error_ssid_ = it->ssid;
            local_error_message_ = TrZhEnC(
                L"请输入网络安全密钥",
                L"Please enter the security key");
            EnsureSelectedRowVisible();
            ArrangeInlineControls();
            if (password_edit_ && password_edit_->IsVisible() && password_edit_->IsEnabled()) {
                password_edit_->RequestFocus();
            }
            Invalidate();
            return;
        }
        if (it->auth_algo != 1 && it->auth_algo != 2 && pw.size() < 8) {
            local_error_ssid_ = it->ssid;
            local_error_message_ = TrZhEnC(
                L"密码长度至少为 8 个字符",
                L"Password must be at least 8 characters");
            EnsureSelectedRowVisible();
            ArrangeInlineControls();
            if (password_edit_ && password_edit_->IsVisible() && password_edit_->IsEnabled()) {
                password_edit_->RequestFocus();
            }
            Invalidate();
            return;
        }
        local_error_ssid_.clear();
        local_error_message_.clear();
        hide_auto_connect_for_selection_ = true;
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
        ArrangeInlineControls();
        Invalidate();
        ctx_.radioService->ConnectWifiNetworkAsync(it->ssid, pw, auto_connect_checked_);
    } else {
        local_error_ssid_.clear();
        local_error_message_.clear();
        hide_auto_connect_for_selection_ = true;
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, GetMaxScrollY());
        ArrangeInlineControls();
        Invalidate();
        ctx_.radioService->ConnectWifiNetworkAsync(it->ssid, std::nullopt, auto_connect_checked_);
    }
}

void WifiSubView::ShowForgetContextMenu(const std::wstring& ssid) {
    if (ssid.empty() || ctx_.radioService == nullptr) {
        return;
    }

    WidgetHost* host = GetHost();
    const HWND owner_hwnd = (host != nullptr) ? host->GetHwnd() : nullptr;
    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(host);

    POINT cursor_pt{0, 0};
    ::GetCursorPos(&cursor_pt);

    const std::weak_ptr<bool> alive_weak = lifetime_token_;
    RadioNetworkService* radio_svc = ctx_.radioService;

    ui::PopupMenuItem forget_item{};
    forget_item.label = TrZhEnC(L"忘记", L"Forget");
    forget_item.icon = FluentIconGlyph::Delete;
    forget_item.on_invoke = [this, alive_weak, ssid, radio_svc]() {
        if (radio_svc != nullptr) {
            radio_svc->ForgetWifiNetworkAsync(ssid);
        }
        if (alive_weak.expired()) {
            return;
        }
        if (selected_ssid_ == ssid) {
            CollapseSelection();
        }
    };

    std::vector<ui::PopupMenuItem> items;
    items.push_back(std::move(forget_item));

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{cursor_pt.x, cursor_pt.y};
    placement.min_width_dip = 132.0f;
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

void WifiSubView::OnPaint(const PaintContext& ctx) {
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
    ID2D1SolidColorBrush* text_secondary = mod_brush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::Accent);
    ID2D1SolidColorBrush* danger_brush = mod_brush(ThemeBrushRole::Danger);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // 1. Header Title + Status
    const float title_x = kHorizontalPaddingDip + 34.0f;
    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->CreateTextLayout(
                Tr(StringId::QuickSettingsWlan), TextFormatRole::Body, 90.0f, kHeaderHeightDip, true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    const bool error_shown_on_row =
        snapshot_.wifi_status_is_error &&
        !snapshot_.wifi_error_ssid.empty() &&
        snapshot_.wlan_enabled &&
        std::any_of(
            snapshot_.wifi_networks.begin(),
            snapshot_.wifi_networks.end(),
            [this](const WifiNetworkEntry& e) {
                return e.ssid == snapshot_.wifi_error_ssid && !e.is_connected;
            });

    std::wstring_view hdr_status;
    bool hdr_is_error = false;
    if (!error_shown_on_row && !snapshot_.wifi_status_message.empty()) {
        hdr_status = snapshot_.wifi_status_message;
        hdr_is_error = snapshot_.wifi_status_is_error;
    } else if (snapshot_.wifi_scanning) {
        hdr_status = TrZhEn(L"正在搜索...", L"Scanning...");
    }
    ID2D1SolidColorBrush* hdr_status_brush = hdr_is_error ? danger_brush : text_secondary;
    if (!hdr_status.empty() && hdr_status_brush != nullptr) {
        const float st_x = title_x + 56.0f;
        const float st_w = (std::max)(40.0f, GetToggleSwitchRectLocal().left - 44.0f - st_x);
        if (auto sl = ctx.brushes->CreateTextLayout(hdr_status, TextFormatRole::Caption, st_w, kHeaderHeightDip, true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(st_x, 0.0f), sl.Get(), hdr_status_brush);
        }
    }

    // Unified Fill-only Pill Toggle Switch in Header
    const RectF sw_rc = GetToggleSwitchRectLocal();
    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
    qs_style::DrawToggleSwitch(
        ctx.dc, ctx.brushes, sw_rc, snapshot_.wlan_enabled, snapshot_.wlan_supported,
        is_dark_theme, switch_hovered_, switch_pressed_, op);

    // Header & Footer 1px Dividers
    if (divider_brush != nullptr) {
        const float hdr_y = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, hdr_y), D2D1::Point2F(local.right, hdr_y), divider_brush, 1.0f);

        const float ftr_y = LayoutEngine::SnapDipToPixel(local.Height() - kFooterHeightDip, ctx.dpi);
        ctx.dc->DrawLine(D2D1::Point2F(0.0f, ftr_y), D2D1::Point2F(local.right, ftr_y), divider_brush, 1.0f);
    }

    // 2. Body List or Empty State
    const RectF vp = GetListViewportRectLocal();
    if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled || snapshot_.wifi_networks.empty()) {
        std::wstring_view msg;
        if (!snapshot_.wlan_supported) {
            msg = TrZhEn(L"未检测到 WLAN 适配器", L"No Wi-Fi adapter detected");
        } else if (!snapshot_.wlan_enabled) {
            msg = TrZhEn(L"WLAN 已关闭", L"Wi-Fi is turned off");
        } else {
            msg = snapshot_.wifi_scanning
                ? TrZhEn(L"正在搜索可用 WLAN 网络...", L"Searching for Wi-Fi networks...")
                : TrZhEn(L"未发现可用的 WLAN 网络", L"No available Wi-Fi networks found");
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

    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        const WifiNetworkEntry& entry = snapshot_.wifi_networks[i];
        const float row_h = GetRowHeightForEntry(entry);
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        cursor_y += row_h + kRowGapDip;

        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const bool is_selected = (entry.ssid == selected_ssid_);
        const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == i);

        const D2D1_ROUNDED_RECT row_rr = D2D1::RoundedRect(
            D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom), 6.0f, 6.0f);

        if (is_selected || entry.is_connected) {
            if (auto* surf_br = mod_brush(ThemeBrushRole::BgSurface, is_selected ? 0.90f : 0.65f)) {
                ctx.dc->FillRoundedRectangle(row_rr, surf_br);
            }
        }
        if (is_pressed) {
            if (auto* pr_br = mod_brush(ThemeBrushRole::PressedOverlay)) {
                ctx.dc->FillRoundedRectangle(row_rr, pr_br);
            }
        } else if (is_hovered) {
            if (auto* hv_br = mod_brush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(row_rr, hv_br);
            }
        }

        // Left Accent indicator pill for connected network
        if (entry.is_connected && accent_brush != nullptr) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(row_rc.left + 3.5f, row_rc.top + 15.0f, row_rc.left + 6.5f, row_rc.top + 33.0f),
                    1.5f, 1.5f),
                accent_brush);
        }

        // Wi-Fi Signal Strength Icon + Security Lock Badge
        const RectF icon_rc = RectF::FromXYWH(row_rc.left + 10.0f, row_rc.top + 8.0f, 26.0f, 32.0f);
        const float sig_alpha = (entry.signal_quality >= 70) ? 1.0f : ((entry.signal_quality >= 35) ? 0.80f : 0.58f);
        ID2D1SolidColorBrush* icon_br = entry.is_connected && accent_brush != nullptr
            ? accent_brush
            : mod_brush(ThemeBrushRole::TextPrimary, sig_alpha);
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Wifi, icon_rc, icon_br, 16.0f);
        }
        if (entry.is_secured && text_secondary != nullptr) {
            const RectF lock_rc = RectF::FromXYWH(icon_rc.right - 11.0f, icon_rc.bottom - 14.0f, 12.0f, 12.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Lock, lock_rc, text_secondary, 9.5f);
        }

        // SSID & Connection / Security Subtitle
        const float text_x = row_rc.left + 40.0f;
        const float text_w = (std::max)(60.0f, row_rc.right - 12.0f - text_x);
        if (text_primary != nullptr) {
            if (auto name_l = ctx.brushes->CreateTextLayout(
                    entry.ssid,
                    TextFormatRole::Body,
                    text_w,
                    22.0f,
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 5.0f), name_l.Get(), text_primary);
            }
        }

        const std::wstring err_msg = GetErrorMessageForEntry(entry);
        std::wstring_view sub_text;
        ID2D1SolidColorBrush* sub_br = entry.is_connected && accent_brush != nullptr ? accent_brush : text_secondary;
        if (!is_selected && !err_msg.empty()) {
            sub_text = err_msg;
            sub_br = danger_brush;
        } else if (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == entry.ssid) {
            sub_text = TrZhEn(L"正在连接...", L"Connecting...");
        } else if (entry.is_connected) {
            if (entry.has_internet) {
                sub_text = entry.is_secured
                    ? TrZhEn(L"已连接，安全", L"Connected, secured")
                    : TrZhEn(L"已连接，开放", L"Connected, open");
            } else {
                sub_text = entry.is_secured
                    ? TrZhEn(L"无 Internet，安全", L"No internet, secured")
                    : TrZhEn(L"无 Internet，开放", L"No internet, open");
            }
        } else if (entry.has_saved_profile) {
            sub_text = TrZhEn(L"已保存", L"Saved");
        } else {
            sub_text = entry.is_secured
                ? TrZhEn(L"安全", L"Secured")
                : TrZhEn(L"开放", L"Open");
        }

        if (sub_br != nullptr) {
            if (auto sub_l = ctx.brushes->CreateTextLayout(
                    sub_text, TextFormatRole::Caption, text_w, 18.0f, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 25.0f), sub_l.Get(), sub_br);
            }
        }

        // Inline validation / connection error message when expanded
        if (is_selected && !err_msg.empty() && danger_brush != nullptr) {
            const float inner_left = row_rc.left + 38.0f;
            const float inner_right = row_rc.right - 10.0f;
            const float err_w = (std::max)(60.0f, inner_right - inner_left);
            float err_y = row_rc.top + 48.0f;
            if (NeedsPasswordInputForEntry(entry)) {
                const float base_btn_y = ShouldShowAutoConnectForEntry(entry)
                    ? (row_rc.top + 112.0f)
                    : (row_rc.top + 86.0f);
                err_y = base_btn_y - 4.0f;
            }
            if (auto err_l = ctx.brushes->CreateTextLayout(
                    err_msg, TextFormatRole::Caption, err_w, kErrorRowHeightDip, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, err_y), err_l.Get(), danger_brush);
            }
        }

        // Inline "Auto-connect" checkbox when expanded & not yet connecting/connected
        if (const auto cb_rc = GetAutoConnectCheckboxRectForRow(entry, row_rc)) {
            const float box_sz = 16.0f;
            const RectF box_rc = RectF::FromXYWH(
                cb_rc->left,
                cb_rc->top + (cb_rc->Height() - box_sz) * 0.5f,
                box_sz,
                box_sz);
            const D2D1_ROUNDED_RECT box_rr = D2D1::RoundedRect(
                D2D1::RectF(box_rc.left, box_rc.top, box_rc.right, box_rc.bottom),
                4.0f,
                4.0f);

            if (auto_connect_checked_) {
                const ThemeBrushRole fill_role = auto_connect_pressed_
                    ? ThemeBrushRole::AccentDark
                    : (auto_connect_hovered_ ? ThemeBrushRole::AccentLight : ThemeBrushRole::Accent);
                if (auto* cb_fill = mod_brush(fill_role)) {
                    ctx.dc->FillRoundedRectangle(box_rr, cb_fill);
                }
                if (auto* cb_mark = mod_brush(ThemeBrushRole::AccentText)) {
                    ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, box_rc, cb_mark, 10.5f);
                }
            } else {
                if (auto* cb_bg = mod_brush(ThemeBrushRole::BgSurface, auto_connect_hovered_ ? 0.95f : 0.72f)) {
                    ctx.dc->FillRoundedRectangle(box_rr, cb_bg);
                }
                if (auto* cb_bd = mod_brush(ThemeBrushRole::TextSecondary, auto_connect_hovered_ ? 0.88f : 0.68f)) {
                    ctx.dc->DrawRoundedRectangle(box_rr, cb_bd, 1.2f);
                }
            }

            if (text_primary != nullptr) {
                const std::wstring_view cb_label = TrZhEn(L"自动连接", L"Connect automatically");
                const float lbl_x = box_rc.right + 7.0f;
                const float lbl_w = (std::max)(40.0f, cb_rc->right - lbl_x + 8.0f);
                if (auto cb_l = ctx.brushes->CreateTextLayout(
                        cb_label, TextFormatRole::Caption, lbl_w, cb_rc->Height(), true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(lbl_x, cb_rc->top), cb_l.Get(), text_primary);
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

RectF WifiSubView::GetScrollbarTrackRectLocal() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        GetLocalBounds().Width(), vp.top + 2.0f, vp.bottom - 2.0f);
}

void WifiSubView::OnMouseMove(MouseEvent& event) {
    const RectF vp = GetListViewportRectLocal();
    const RectF sb_track = GetScrollbarTrackRectLocal();
    bool sb_changed = false;
    if (scrollbar_.HandleMouseMove(
            sb_track,
            GetTotalListContentHeight(),
            vp.Height(),
            event.local_pos_dip,
            scroll_offset_y_,
            &sb_changed)) {
        if (sb_changed) {
            ArrangeInlineControls();
            Invalidate();
        }
        event.handled = true;
        return;
    }

    const bool sb_hov_changed =
        scrollbar_.UpdateHover(GetMaxScrollY() > 1.0f, sb_track, event.local_pos_dip);
    const bool sw_hov = snapshot_.wlan_supported && GetToggleSwitchRectLocal().Contains(event.local_pos_dip);
    const auto cb_rc = GetActiveAutoConnectCheckboxRectLocal();
    const bool cb_hov = !scrollbar_.hovered &&
        cb_rc.has_value() && vp.Contains(event.local_pos_dip) && cb_rc->Contains(event.local_pos_dip);
    auto row_hit = scrollbar_.hovered ? std::nullopt : HitTestNetworkRow(event.local_pos_dip);
    if (row_hit.has_value() && *row_hit < snapshot_.wifi_networks.size()) {
        const WifiNetworkEntry& entry = snapshot_.wifi_networks[*row_hit];
        if (entry.ssid == selected_ssid_) {
            const RectF row_rc = GetNetworkRowRectLocal(*row_hit);
            if (cb_hov || event.local_pos_dip.y > row_rc.top + kCollapsedRowHeightDip) {
                row_hit.reset();
            }
        }
    }
    if (sb_hov_changed || sw_hov != switch_hovered_ || cb_hov != auto_connect_hovered_ || row_hit != hovered_index_) {
        switch_hovered_ = sw_hov;
        auto_connect_hovered_ = cb_hov;
        hovered_index_ = row_hit;
        Invalidate();
    }
}

void WifiSubView::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (scrollbar_.hovered || switch_hovered_ || switch_pressed_ || auto_connect_hovered_ || auto_connect_pressed_ ||
        hovered_index_.has_value() || pressed_index_.has_value() || right_pressed_index_.has_value()) {
        scrollbar_.hovered = false;
        switch_hovered_ = false;
        switch_pressed_ = false;
        auto_connect_hovered_ = false;
        auto_connect_pressed_ = false;
        hovered_index_.reset();
        pressed_index_.reset();
        right_pressed_index_.reset();
        Invalidate();
    }
}

void WifiSubView::OnMouseDown(MouseEvent& event) {
    if (event.button == MouseButton::Right) {
        if (GetMaxScrollY() > 1.0f && GetScrollbarTrackRectLocal().Contains(event.local_pos_dip)) {
            return;
        }
        const auto hit = HitTestNetworkRow(event.local_pos_dip);
        if (hit.has_value() && *hit < snapshot_.wifi_networks.size()) {
            const WifiNetworkEntry& entry = snapshot_.wifi_networks[*hit];
            if (entry.is_connected || entry.has_saved_profile) {
                right_pressed_index_ = hit;
                CaptureMouse();
                event.handled = true;
            }
        }
        return;
    }

    if (event.button != MouseButton::Left) {
        return;
    }
    if (GetMaxScrollY() > 1.0f) {
        const RectF vp = GetListViewportRectLocal();
        const RectF sb_track = GetScrollbarTrackRectLocal();
        if (scrollbar_.HandleMouseDown(
                sb_track,
                GetTotalListContentHeight(),
                vp.Height(),
                event.local_pos_dip,
                scroll_offset_y_)) {
            pressed_index_.reset();
            CaptureMouse();
            ArrangeInlineControls();
            Invalidate();
            event.handled = true;
            return;
        }
    }
    if (snapshot_.wlan_supported && GetToggleSwitchRectLocal().Contains(event.local_pos_dip)) {
        switch_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    const auto cb_rc = GetActiveAutoConnectCheckboxRectLocal();
    if (cb_rc.has_value() &&
        GetListViewportRectLocal().Contains(event.local_pos_dip) &&
        cb_rc->Contains(event.local_pos_dip)) {
        pressed_index_.reset();
        auto_connect_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    const auto hit = HitTestNetworkRow(event.local_pos_dip);
    if (hit.has_value() && *hit < snapshot_.wifi_networks.size()) {
        const WifiNetworkEntry& entry = snapshot_.wifi_networks[*hit];
        if (entry.ssid == selected_ssid_) {
            const RectF row_rc = GetNetworkRowRectLocal(*hit);
            if (event.local_pos_dip.y > row_rc.top + kCollapsedRowHeightDip) {
                pressed_index_.reset();
                event.handled = true;
                return;
            }
        }
        pressed_index_ = hit;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void WifiSubView::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Right) {
        if (right_pressed_index_.has_value()) {
            const size_t idx = *right_pressed_index_;
            right_pressed_index_.reset();
            ReleaseMouseCapture();

            const auto released = HitTestNetworkRow(event.local_pos_dip);
            if (released.has_value() && *released == idx && idx < snapshot_.wifi_networks.size()) {
                const WifiNetworkEntry& entry = snapshot_.wifi_networks[idx];
                if (entry.is_connected || entry.has_saved_profile) {
                    ShowForgetContextMenu(entry.ssid);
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
        Invalidate();
        event.handled = true;
        return;
    }
    if (switch_pressed_) {
        switch_pressed_ = false;
        ReleaseMouseCapture();
        if (snapshot_.wlan_supported && GetToggleSwitchRectLocal().Contains(event.local_pos_dip) &&
            ctx_.radioService != nullptr) {
            ctx_.radioService->ToggleWlanAsync();
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (auto_connect_pressed_) {
        auto_connect_pressed_ = false;
        ReleaseMouseCapture();
        const auto cb_rc = GetActiveAutoConnectCheckboxRectLocal();
        if (cb_rc.has_value() &&
            GetListViewportRectLocal().Contains(event.local_pos_dip) &&
            cb_rc->Contains(event.local_pos_dip)) {
            auto_connect_checked_ = !auto_connect_checked_;
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (pressed_index_.has_value()) {
        const size_t idx = *pressed_index_;
        pressed_index_.reset();
        ReleaseMouseCapture();

        const auto released = HitTestNetworkRow(event.local_pos_dip);
        if (released.has_value() && *released == idx && idx < snapshot_.wifi_networks.size()) {
            const WifiNetworkEntry& entry = snapshot_.wifi_networks[idx];
            if (selected_ssid_ == entry.ssid) {
                const RectF row_rc = GetNetworkRowRectLocal(idx);
                if (event.local_pos_dip.y >= row_rc.top &&
                    event.local_pos_dip.y <= row_rc.top + kCollapsedRowHeightDip) {
                    CollapseSelection();
                } else {
                    Invalidate();
                }
            } else {
                selected_ssid_ = entry.ssid;
                local_error_ssid_.clear();
                local_error_message_.clear();
                needs_password_input_ = false;
                needs_password_input_ = NeedsPasswordInputForEntry(entry);
                hide_auto_connect_for_selection_ = false;
                was_selected_connecting_ =
                    (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == entry.ssid);
                auto_connect_checked_ = entry.has_saved_profile ? entry.is_auto_connect : true;
                if (password_edit_) {
                    password_edit_->SetText(L"", false);
                    password_edit_->SetPasswordMode(true);
                }
                EnsureSelectedRowVisible();
                ArrangeInlineControls();
                if (needs_password_input_ && password_edit_ &&
                    password_edit_->IsVisible() && password_edit_->IsEnabled()) {
                    password_edit_->RequestFocus();
                }
                Invalidate();
            }
        } else {
            Invalidate();
        }
        event.handled = true;
        return;
    }

    if (const auto hit = HitTestNetworkRow(event.local_pos_dip);
        hit.has_value() && *hit < snapshot_.wifi_networks.size() &&
        snapshot_.wifi_networks[*hit].ssid == selected_ssid_) {
        event.handled = true;
    }
}

void WifiSubView::OnMouseWheel(MouseEvent& event) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        const float next = std::clamp(scroll_offset_y_ - event.wheel_delta * 38.0f, 0.0f, max_scroll);
        if (std::abs(next - scroll_offset_y_) > 0.1f) {
            scroll_offset_y_ = next;
            ArrangeInlineControls();
            Invalidate();
        }
        event.handled = true;
    }
}

void WifiSubView::OnMouseCaptureLost() {
    if (scrollbar_.dragging || switch_pressed_ || auto_connect_pressed_ ||
        pressed_index_.has_value() || right_pressed_index_.has_value()) {
        scrollbar_.dragging = false;
        switch_pressed_ = false;
        auto_connect_pressed_ = false;
        pressed_index_.reset();
        right_pressed_index_.reset();
        Invalidate();
    }
}

void WifiSubView::OnKeyDown(KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (!selected_ssid_.empty() && event.virtual_key == VK_ESCAPE) {
            CollapseSelection();
            event.handled = true;
            return;
        }
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if (!snapshot_.wlan_enabled || snapshot_.wifi_networks.empty()) {
        return;
    }

    const size_t count = snapshot_.wifi_networks.size();
    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
        size_t next = 0;
        if (hovered_index_.has_value() && *hovered_index_ < count) {
            next = (event.virtual_key == VK_UP)
                       ? ((*hovered_index_ + count - 1) % count)
                       : ((*hovered_index_ + 1) % count);
        } else if (!selected_ssid_.empty()) {
            for (size_t i = 0; i < count; ++i) {
                if (snapshot_.wifi_networks[i].ssid == selected_ssid_) {
                    next = (event.virtual_key == VK_UP)
                               ? ((i + count - 1) % count)
                               : ((i + 1) % count);
                    break;
                }
            }
        }
        hovered_index_ = next;
        const RectF vp = GetListViewportRectLocal();
        const RectF row_rc = GetNetworkRowRectLocal(next);
        if (row_rc.bottom > vp.bottom) {
            scroll_offset_y_ = std::clamp(scroll_offset_y_ + (row_rc.bottom - vp.bottom), 0.0f, GetMaxScrollY());
        } else if (row_rc.top < vp.top) {
            scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - row_rc.top), 0.0f, GetMaxScrollY());
        }
        ArrangeInlineControls();
        Invalidate();
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) &&
        hovered_index_.has_value() && *hovered_index_ < count) {
        const WifiNetworkEntry& entry = snapshot_.wifi_networks[*hovered_index_];
        if (selected_ssid_ == entry.ssid) {
            SubmitConnectForSelected();
        } else {
            selected_ssid_ = entry.ssid;
            local_error_ssid_.clear();
            local_error_message_.clear();
            needs_password_input_ = NeedsPasswordInputForEntry(entry);
            hide_auto_connect_for_selection_ = false;
            was_selected_connecting_ =
                (!snapshot_.wifi_connecting_ssid.empty() && snapshot_.wifi_connecting_ssid == entry.ssid);
            auto_connect_checked_ = entry.has_saved_profile ? entry.is_auto_connect : true;
            if (password_edit_) {
                password_edit_->SetText(L"", false);
                password_edit_->SetPasswordMode(true);
            }
            EnsureSelectedRowVisible();
            ArrangeInlineControls();
            if (needs_password_input_ && password_edit_ &&
                password_edit_->IsVisible() && password_edit_->IsEnabled()) {
                password_edit_->RequestFocus();
            } else if (primary_action_btn_ && primary_action_btn_->IsVisible() && primary_action_btn_->IsEnabled()) {
                primary_action_btn_->RequestFocus();
            }
            Invalidate();
        }
        event.handled = true;
    }
}

} // namespace liteshell::modules
