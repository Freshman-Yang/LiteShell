#include "os/pch.h"
#include "WifiSubView.h"
#include "QuickSettingsStyle.h"
#include "os/system/GlobalMemoryGuard.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

namespace {

constexpr std::wstring_view kHiddenErrorTag = L"\x01__hidden__";
constexpr std::wstring_view kDefaultCaptivePortalUrl = L"http://www.msftconnecttest.com/redirect";
constexpr uint64_t kCopiedFeedbackDurationMs = 1500ull;

[[nodiscard]] std::wstring_view ResolveHiddenSecurityLabel(HiddenWifiSecurity security) noexcept {
    switch (security) {
        case HiddenWifiSecurity::Wpa3Personal:
            return TrZhEn(L"WPA3-个人", L"WPA3-Personal");
        case HiddenWifiSecurity::Open:
            return TrZhEn(L"开放", L"Open");
        case HiddenWifiSecurity::Wpa2Personal:
        default:
            return TrZhEn(L"WPA2-个人", L"WPA2-Personal");
    }
}

[[nodiscard]] HiddenWifiSecurity NextHiddenSecurity(HiddenWifiSecurity current) noexcept {
    switch (current) {
        case HiddenWifiSecurity::Wpa2Personal:
            return HiddenWifiSecurity::Wpa3Personal;
        case HiddenWifiSecurity::Wpa3Personal:
            return HiddenWifiSecurity::Open;
        case HiddenWifiSecurity::Open:
        default:
            return HiddenWifiSecurity::Wpa2Personal;
    }
}

[[nodiscard]] std::wstring_view ResolveNetworkCategoryLabel(WifiNetworkCategory cat) noexcept {
    switch (cat) {
        case WifiNetworkCategory::Public:
            return TrZhEn(L"公用网络", L"Public");
        case WifiNetworkCategory::Private:
            return TrZhEn(L"专用网络", L"Private");
        case WifiNetworkCategory::DomainAuthenticated:
            return TrZhEn(L"域网络", L"Domain");
        case WifiNetworkCategory::Unknown:
        default:
            return TrZhEn(L"未知", L"Unknown");
    }
}

[[nodiscard]] std::wstring_view ResolveNetworkCategoryCopyLabel(WifiNetworkCategory cat) noexcept {
    switch (cat) {
        case WifiNetworkCategory::Public:
            return TrZhEn(L"公用", L"Public");
        case WifiNetworkCategory::Private:
            return TrZhEn(L"专用", L"Private");
        case WifiNetworkCategory::DomainAuthenticated:
            return TrZhEn(L"域网络", L"Domain");
        case WifiNetworkCategory::Unknown:
        default:
            return TrZhEn(L"未知", L"Unknown");
    }
}

} // namespace

WifiSubView::WifiSubView() {
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(6.0f);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (view_mode_ != ViewMode::NetworkList) {
            SwitchViewMode(ViewMode::NetworkList, true);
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
    refresh_btn_->SetTooltipText(TrZhEnC(L"刷新可用网络", L"Refresh available networks"));
    refresh_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.radioService == nullptr) {
            return;
        }
        if (view_mode_ == ViewMode::ConnectionDetails) {
            ctx_.radioService->RefreshConnectionDetailsAsync();
        } else if (view_mode_ == ViewMode::NetworkList) {
            ctx_.radioService->ScanWifiNetworksAsync();
        }
    });

    secondary_edit_ = std::make_shared<InlineEditBox>(
        L"",
        TrZhEnC(L"网络名称 (SSID)", L"Network name (SSID)"));
    secondary_edit_->SetPasswordMode(false);
    secondary_edit_->SetMaxLength(128);
    secondary_edit_->SetCancelOnFocusLost(false);
    secondary_edit_->SetShowClearButton(false);
    secondary_edit_->SetShowPasswordRevealButton(false);
    secondary_edit_->SetVisible(false);
    secondary_edit_->SetOnTextChanged([this](InlineEditBox*, const std::wstring&) {
        if (!local_error_ssid_.empty() || !local_error_message_.empty()) {
            local_error_ssid_.clear();
            local_error_message_.clear();
            const float max_scroll = GetMaxScrollY();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
            ArrangeInlineControls();
            Invalidate();
        }
    });
    secondary_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        if (hidden_row_selected_) {
            if (hidden_security_ != HiddenWifiSecurity::Open &&
                password_edit_ && password_edit_->IsVisible() && password_edit_->IsEnabled()) {
                password_edit_->RequestFocus();
            } else {
                SubmitHiddenNetworkConnect();
            }
            return;
        }
        if (password_edit_ && password_edit_->IsVisible() && password_edit_->IsEnabled()) {
            password_edit_->RequestFocus(true);
        } else {
            SubmitConnectForSelected();
        }
    });
    secondary_edit_->SetOnCancel([this](InlineEditBox*) {
        CollapseSelection();
        if (IsEffectivelyVisible()) {
            RequestFocus(true);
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
            const float max_scroll = GetMaxScrollY();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
            ArrangeInlineControls();
            Invalidate();
        }
    });
    password_edit_->SetOnCommit([this](InlineEditBox*, const std::wstring&) {
        HandlePrimaryActionClicked();
    });
    password_edit_->SetOnCancel([this](InlineEditBox*) {
        CollapseSelection();
        if (IsEffectivelyVisible()) {
            RequestFocus(true);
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
        HandlePrimaryActionClicked();
    });

    cancel_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"取消", L"Cancel"),
        ButtonVisualStyle::Subtle);
    cancel_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    cancel_btn_->SetTextFormatRole(TextFormatRole::Caption);
    cancel_btn_->SetCornerRadius(6.0f);
    cancel_btn_->SetVisible(false);
    cancel_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        CollapseSelection();
        if (IsEffectivelyVisible()) {
            RequestFocus(preserve_kb);
        }
    });

    portal_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"打开登录页", L"Open sign-in"),
        ButtonVisualStyle::Accent);
    portal_btn_->SetContentLayout(ButtonContentLayout::IconAndTextHorizontal);
    portal_btn_->SetIconGlyph(FluentIconGlyph::OpenInNewWindow, 11.5f);
    portal_btn_->SetIconTextGap(4.0f);
    portal_btn_->SetTextFormatRole(TextFormatRole::Caption);
    portal_btn_->SetCornerRadius(6.0f);
    portal_btn_->SetVisible(false);
    portal_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        const std::wstring url = snapshot_.wlan_captive_portal_url.empty()
            ? std::wstring(kDefaultCaptivePortalUrl)
            : snapshot_.wlan_captive_portal_url;
        ProcessLauncher::OpenUriAsync(url);
        if (on_external_settings_) {
            on_external_settings_();
        }
    });

    details_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"属性", L"Properties"),
        ButtonVisualStyle::Subtle);
    details_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    details_btn_->SetTextFormatRole(TextFormatRole::Caption);
    details_btn_->SetCornerRadius(6.0f);
    details_btn_->SetVisible(false);
    details_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        OpenConnectionDetails();
    });

    known_networks_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"已知网络", L"Known networks"),
        ButtonVisualStyle::Subtle);
    known_networks_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    known_networks_btn_->SetTextFormatRole(TextFormatRole::Caption);
    known_networks_btn_->SetCornerRadius(6.0f);
    known_networks_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SwitchViewMode(ViewMode::KnownNetworks, true);
        if (ctx_.radioService != nullptr) {
            ctx_.radioService->RequestRefreshAsync();
        }
    });

    more_settings_btn_ = std::make_shared<ButtonControl>(
        TrZhEnC(L"更多设置", L"More settings"),
        ButtonVisualStyle::Subtle);
    more_settings_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    more_settings_btn_->SetTextFormatRole(TextFormatRole::Caption);
    more_settings_btn_->SetCornerRadius(6.0f);
    more_settings_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.eventBus != nullptr) {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.settingsTab = events::SettingsTargetTab::Network;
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
    copy_all_btn_->SetVisible(false);
    copy_all_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        CopyAllConnectionDetails();
    });

    AddChild(back_btn_);
    AddChild(refresh_btn_);
    AddChild(secondary_edit_);
    AddChild(password_edit_);
    AddChild(primary_action_btn_);
    AddChild(cancel_btn_);
    AddChild(portal_btn_);
    AddChild(details_btn_);
    AddChild(known_networks_btn_);
    AddChild(more_settings_btn_);
    AddChild(copy_all_btn_);
}

WifiSubView::~WifiSubView() {
    if (copied_anim_handle_ != kInvalidAnimationHandle) {
        if (auto* host = GetHost()) {
            host->GetAnimations().Cancel(copied_anim_handle_);
        }
        copied_anim_handle_ = kInvalidAnimationHandle;
    }
}

void WifiSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.radioService != nullptr) {
        UpdateSnapshot(ctx_.radioService->GetSnapshot());
    } else {
        UpdateModeChrome();
    }
}

void WifiSubView::OnSubViewShown() {
    SwitchViewMode(ViewMode::NetworkList, false);
    if (ctx_.radioService != nullptr) {
        UpdateSnapshot(ctx_.radioService->GetSnapshot());
        ctx_.radioService->ScanWifiNetworksAsync();
        if (snapshot_.wlan_connected && !snapshot_.wlan_has_internet) {
            ctx_.radioService->ProbeCaptivePortalAsync();
        }
    }
}

void WifiSubView::SwitchViewMode(ViewMode mode, bool restore_focus) {
    view_mode_ = mode;
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    scrollbar_.Reset();
    hovered_index_.reset();
    pressed_index_.reset();
    right_pressed_index_.reset();
    switch_hovered_ = false;
    switch_pressed_ = false;
    auto_connect_hovered_ = false;
    auto_connect_pressed_ = false;
    security_pill_hovered_ = false;
    security_pill_pressed_ = false;
    detail_category_hovered_ = false;
    detail_category_pressed_ = false;
    detail_metered_hovered_ = false;
    detail_metered_pressed_ = false;
    selected_ssid_.clear();
    selected_known_profile_.clear();
    hidden_row_selected_ = false;
    hidden_connecting_ssid_.clear();
    local_error_ssid_.clear();
    local_error_message_.clear();
    needs_password_input_ = false;
    hide_auto_connect_for_selection_ = false;
    was_selected_connecting_ = false;
    ClearCopiedFeedback(false);

    if (secondary_edit_) {
        secondary_edit_->CancelActiveImeComposition();
        secondary_edit_->SetText(L"", false);
    }
    if (password_edit_) {
        password_edit_->CancelActiveImeComposition();
        password_edit_->SetText(L"", false);
        password_edit_->SetPasswordMode(true);
    }

    HideAllInlineControls();
    UpdateModeChrome();
    ArrangeHeaderAndFooter();
    ArrangeInlineControls();
    kb_focus_kind_ = (view_mode_ == ViewMode::KnownNetworks)
        ? KbFocusKind::KnownRow
        : ((view_mode_ == ViewMode::ConnectionDetails) ? KbFocusKind::DetailRow : KbFocusKind::NetworkRow);
    kb_focus_index_ = 0;
    if (restore_focus && IsEffectivelyVisible()) {
        const bool preserve_kb = (GetHost() != nullptr) && GetHost()->IsFocusFromKeyboard();
        RequestFocus(preserve_kb);
    }
    Invalidate();
}

void WifiSubView::OpenConnectionDetails() {
    if (ctx_.radioService != nullptr) {
        ctx_.radioService->RefreshConnectionDetailsAsync();
    }
    SwitchViewMode(ViewMode::ConnectionDetails, true);
}

void WifiSubView::HideAllInlineControls() {
    if (secondary_edit_) {
        secondary_edit_->SetVisible(false);
    }
    if (password_edit_) {
        password_edit_->SetVisible(false);
    }
    if (primary_action_btn_) {
        primary_action_btn_->SetVisible(false);
    }
    if (cancel_btn_) {
        cancel_btn_->SetVisible(false);
    }
    if (portal_btn_) {
        portal_btn_->SetVisible(false);
    }
    if (details_btn_) {
        details_btn_->SetVisible(false);
    }
}

void WifiSubView::UpdateModeChrome() {
    if (refresh_btn_) {
        if (view_mode_ == ViewMode::NetworkList) {
            refresh_btn_->SetVisible(true);
            refresh_btn_->SetTooltipText(TrZhEnC(L"刷新可用网络", L"Refresh available networks"));
            refresh_btn_->SetEnabled(snapshot_.wlan_supported && snapshot_.wlan_enabled);
        } else if (view_mode_ == ViewMode::ConnectionDetails) {
            refresh_btn_->SetVisible(true);
            refresh_btn_->SetTooltipText(TrZhEnC(L"刷新网络属性", L"Refresh network properties"));
            refresh_btn_->SetEnabled(
                snapshot_.wlan_supported && snapshot_.wlan_enabled && snapshot_.wlan_connected);
        } else {
            refresh_btn_->SetVisible(false);
        }
    }

    if (known_networks_btn_) {
        known_networks_btn_->SetText(TrZhEnC(L"已知网络", L"Known networks"));
        known_networks_btn_->SetVisible(view_mode_ == ViewMode::NetworkList);
    }

    if (more_settings_btn_) {
        more_settings_btn_->SetText(TrZhEnC(L"更多设置", L"More settings"));
        more_settings_btn_->SetVisible(
            view_mode_ == ViewMode::NetworkList || view_mode_ == ViewMode::KnownNetworks);
    }

    if (copy_all_btn_) {
        const bool is_details = (view_mode_ == ViewMode::ConnectionDetails);
        copy_all_btn_->SetVisible(is_details);
        const bool show_copied = copied_all_ && (::GetTickCount64() < copied_until_tick_ms_);
        if (show_copied) {
            copy_all_btn_->SetText(TrZhEnC(L"已复制", L"Copied"));
            copy_all_btn_->SetIconGlyph(FluentIconGlyph::CheckMark, 13.0f);
        } else {
            copy_all_btn_->SetText(TrZhEnC(L"复制全部", L"Copy all"));
            copy_all_btn_->SetIconGlyph(FluentIconGlyph::Copy, 13.0f);
        }
        const auto& d = snapshot_.wifi_connection_details;
        const bool has_any_details = !BuildConnectionDetailRows().empty() ||
            d.network_category != WifiNetworkCategory::Unknown ||
            d.metered_known ||
            !d.profile_name.empty();
        const bool can_copy = is_details &&
            snapshot_.wlan_supported &&
            snapshot_.wlan_enabled &&
            snapshot_.wlan_connected &&
            has_any_details;
        copy_all_btn_->SetEnabled(can_copy);
    }

    if (cancel_btn_) {
        cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
    }
    if (portal_btn_) {
        portal_btn_->SetText(TrZhEnC(L"打开登录页", L"Open sign-in"));
    }
    if (details_btn_) {
        details_btn_->SetText(TrZhEnC(L"属性", L"Properties"));
    }
    if (primary_action_btn_ && view_mode_ == ViewMode::NetworkList &&
        selected_ssid_.empty() && !hidden_row_selected_) {
        primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
    }
}

void WifiSubView::ArrangeHeaderAndFooter() {
    const RectF local = GetLocalBounds();
    if (local.Width() <= 1.0f || local.Height() <= 1.0f) {
        return;
    }

    if (back_btn_) {
        back_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }

    if (refresh_btn_) {
        if (view_mode_ == ViewMode::ConnectionDetails) {
            refresh_btn_->Arrange(RectF::FromXYWH(
                local.Width() - kHorizontalPaddingDip - 30.0f,
                (kHeaderHeightDip - 30.0f) * 0.5f,
                30.0f,
                30.0f));
        } else {
            const RectF sw_rc = GetToggleSwitchRectLocal();
            refresh_btn_->Arrange(RectF::FromXYWH(
                sw_rc.left - 38.0f,
                (kHeaderHeightDip - 30.0f) * 0.5f,
                30.0f,
                30.0f));
        }
    }

    const float footer_top = local.Height() - kFooterHeightDip;
    const float footer_btn_y = footer_top + (kFooterHeightDip - 30.0f) * 0.5f;

    if (known_networks_btn_) {
        known_networks_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            footer_btn_y,
            116.0f,
            30.0f));
    }

    if (more_settings_btn_) {
        const float more_w = 116.0f;
        const float more_x = (view_mode_ == ViewMode::NetworkList)
            ? (local.Width() - (kHorizontalPaddingDip - 4.0f) - more_w)
            : (kHorizontalPaddingDip - 4.0f);
        more_settings_btn_->Arrange(RectF::FromXYWH(more_x, footer_btn_y, more_w, 30.0f));
    }

    if (copy_all_btn_) {
        copy_all_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            footer_btn_y,
            112.0f,
            30.0f));
    }
}

void WifiSubView::CollapseSelection() {
    selected_ssid_.clear();
    selected_known_profile_.clear();
    hidden_row_selected_ = false;
    hidden_connecting_ssid_.clear();
    local_error_ssid_.clear();
    local_error_message_.clear();
    needs_password_input_ = false;
    hide_auto_connect_for_selection_ = false;
    was_selected_connecting_ = false;
    auto_connect_hovered_ = false;
    auto_connect_pressed_ = false;
    security_pill_hovered_ = false;
    security_pill_pressed_ = false;

    if (secondary_edit_) {
        secondary_edit_->CancelActiveImeComposition();
        secondary_edit_->SetText(L"", false);
    }
    if (password_edit_) {
        password_edit_->CancelActiveImeComposition();
        password_edit_->SetText(L"", false);
        password_edit_->SetPasswordMode(true);
    }

    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    ArrangeInlineControls();
    Invalidate();
}

void WifiSubView::UpdateSnapshot(const RadioNetworkSnapshot& snapshot) {
    snapshot_ = snapshot;
    UpdateModeChrome();

    bool focus_secondary_box = false;
    bool focus_password_box = false;
    bool ensure_selected_visible = false;

    if (view_mode_ == ViewMode::NetworkList) {
        if (hidden_row_selected_) {
            if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled) {
                hidden_row_selected_ = false;
                hidden_connecting_ssid_.clear();
                local_error_ssid_.clear();
                local_error_message_.clear();
                if (secondary_edit_) {
                    secondary_edit_->SetText(L"", false);
                }
                if (password_edit_) {
                    password_edit_->SetText(L"", false);
                    password_edit_->SetPasswordMode(true);
                }
            } else if (!hidden_connecting_ssid_.empty()) {
                if (snapshot_.wlan_connected && snapshot_.wlan_ssid == hidden_connecting_ssid_) {
                    hidden_row_selected_ = false;
                    hidden_connecting_ssid_.clear();
                    local_error_ssid_.clear();
                    local_error_message_.clear();
                    if (secondary_edit_) {
                        secondary_edit_->SetText(L"", false);
                    }
                    if (password_edit_) {
                        password_edit_->SetText(L"", false);
                        password_edit_->SetPasswordMode(true);
                    }
                } else if (snapshot_.wifi_connecting_ssid != hidden_connecting_ssid_ &&
                           snapshot_.wifi_status_is_error &&
                           snapshot_.wifi_error_ssid == hidden_connecting_ssid_) {
                    ensure_selected_visible = true;
                }
            }
        } else if (!selected_ssid_.empty()) {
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
                        if (it->is_enterprise) {
                            focus_secondary_box = true;
                        } else {
                            focus_password_box = true;
                        }
                    }
                }
                was_selected_connecting_ = now_connecting;

                if (!prev_needs_pw && needs_password_input_) {
                    if (it->is_enterprise && secondary_edit_) {
                        secondary_edit_->SetText(L"", false);
                    }
                    if (password_edit_) {
                        password_edit_->SetText(L"", false);
                        password_edit_->SetPasswordMode(true);
                    }
                    ensure_selected_visible = true;
                    if (it->is_enterprise) {
                        focus_secondary_box = true;
                    } else {
                        focus_password_box = true;
                    }
                }
            }
        } else {
            local_error_ssid_.clear();
            local_error_message_.clear();
            needs_password_input_ = false;
            hide_auto_connect_for_selection_ = false;
            was_selected_connecting_ = false;
        }
    } else if (view_mode_ == ViewMode::KnownNetworks) {
        if (!selected_known_profile_.empty()) {
            const bool exists = std::any_of(
                snapshot_.saved_wifi_profiles.begin(),
                snapshot_.saved_wifi_profiles.end(),
                [this](const SavedWifiProfileEntry& p) {
                    return p.profile_name == selected_known_profile_;
                });
            if (!exists) {
                selected_known_profile_.clear();
            }
        }
    }

    if (ensure_selected_visible) {
        EnsureSelectedRowVisible();
    } else {
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    }
    ArrangeInlineControls();
    if (focus_secondary_box && secondary_edit_ && secondary_edit_->IsVisible() && secondary_edit_->IsEnabled()) {
        secondary_edit_->RequestFocus();
    } else if (focus_password_box && password_edit_ && password_edit_->IsVisible() && password_edit_->IsEnabled()) {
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

bool WifiSubView::HasHiddenNetworkRow() const noexcept {
    return snapshot_.wlan_supported && snapshot_.wlan_enabled;
}

bool WifiSubView::ShowLocationPermissionBanner() const noexcept {
    return view_mode_ == ViewMode::NetworkList &&
           snapshot_.wlan_supported &&
           snapshot_.wlan_enabled &&
           snapshot_.wifi_location_permission_denied;
}

float WifiSubView::GetLocationBannerOffset() const noexcept {
    return ShowLocationPermissionBanner() ? (kLocationBannerHeightDip + kRowGapDip) : 0.0f;
}

size_t WifiSubView::GetNetworkListRowCount() const noexcept {
    if (!HasHiddenNetworkRow()) {
        return 0;
    }
    return snapshot_.wifi_networks.size() + 1;
}

bool WifiSubView::NeedsPasswordInputForEntry(const WifiNetworkEntry& entry) const noexcept {
    if (entry.is_connected || (!entry.is_secured && !entry.is_enterprise)) {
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

bool WifiSubView::NeedsEnterpriseCredentialsForEntry(const WifiNetworkEntry& entry) const noexcept {
    return entry.is_enterprise && NeedsPasswordInputForEntry(entry);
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

std::wstring WifiSubView::GetHiddenRowErrorMessage() const {
    if (local_error_ssid_ == kHiddenErrorTag && !local_error_message_.empty()) {
        return local_error_message_;
    }
    if (!hidden_connecting_ssid_.empty() &&
        snapshot_.wifi_connecting_ssid != hidden_connecting_ssid_ &&
        snapshot_.wifi_status_is_error &&
        snapshot_.wifi_error_ssid == hidden_connecting_ssid_ &&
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
    const bool show_ent = NeedsEnterpriseCredentialsForEntry(entry);
    const bool show_pw = NeedsPasswordInputForEntry(entry);
    const bool has_err = !GetErrorMessageForEntry(entry).empty();
    const float inner_left = row_rc.left + 46.0f;
    const float cb_w = is_en ? 168.0f : 96.0f;
    const float cb_h = 24.0f;
    float cb_y = row_rc.top + 60.0f + (has_err ? kErrorRowHeightDip : 0.0f);
    if (show_ent) {
        cb_y = row_rc.top + 126.0f;
    } else if (show_pw) {
        cb_y = row_rc.top + 90.0f;
    }
    return RectF::FromXYWH(inner_left, cb_y, cb_w, cb_h);
}

RectF WifiSubView::GetHiddenSecurityPillRectForRow(const RectF& row_rc) const noexcept {
    const float inner_right = row_rc.right - 10.0f;
    const float pill_w = 112.0f;
    return RectF::FromXYWH(inner_right - pill_w, row_rc.top + 92.0f, pill_w, 26.0f);
}

RectF WifiSubView::GetHiddenAutoConnectCheckboxRectForRow(const RectF& row_rc) const noexcept {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool needs_pw = (hidden_security_ != HiddenWifiSecurity::Open);
    const float inner_left = row_rc.left + 46.0f;
    const float cb_w = is_en ? 168.0f : 96.0f;
    const float cb_y = row_rc.top + (needs_pw ? 158.0f : 122.0f);
    return RectF::FromXYWH(inner_left, cb_y, cb_w, 24.0f);
}

std::optional<RectF> WifiSubView::GetKnownAutoConnectCheckboxRectForRow(
    const SavedWifiProfileEntry& entry,
    const RectF& row_rc) const noexcept {
    if (selected_known_profile_.empty() || entry.profile_name != selected_known_profile_) {
        return std::nullopt;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const float inner_left = row_rc.left + 46.0f;
    const float cb_w = is_en ? 168.0f : 96.0f;
    return RectF::FromXYWH(inner_left, row_rc.top + 60.0f, cb_w, 24.0f);
}

std::optional<RectF> WifiSubView::GetActiveAutoConnectCheckboxRectLocal() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    if (view_mode_ == ViewMode::NetworkList) {
        if (!HasHiddenNetworkRow()) {
            return std::nullopt;
        }
        if (hidden_row_selected_) {
            if (!hidden_connecting_ssid_.empty() && snapshot_.wifi_connecting_ssid == hidden_connecting_ssid_) {
                return std::nullopt;
            }
            const RectF row_rc = GetNetworkRowRectLocal(snapshot_.wifi_networks.size());
            return GetHiddenAutoConnectCheckboxRectForRow(row_rc);
        }
        if (selected_ssid_.empty()) {
            return std::nullopt;
        }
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

    if (view_mode_ == ViewMode::KnownNetworks) {
        if (selected_known_profile_.empty()) {
            return std::nullopt;
        }
        float cursor_y = vp.top - scroll_offset_y_;
        for (const auto& entry : snapshot_.saved_wifi_profiles) {
            const float row_h = GetKnownProfileRowHeight(entry);
            if (entry.profile_name == selected_known_profile_) {
                if (entry.is_group_policy) {
                    return std::nullopt;
                }
                const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
                return GetKnownAutoConnectCheckboxRectForRow(entry, row_rc);
            }
            cursor_y += row_h + kRowGapDip;
        }
    }
    return std::nullopt;
}

std::optional<RectF> WifiSubView::GetActiveHiddenSecurityPillRectLocal() const noexcept {
    if (view_mode_ != ViewMode::NetworkList || !HasHiddenNetworkRow() || !hidden_row_selected_) {
        return std::nullopt;
    }
    if (!hidden_connecting_ssid_.empty() && snapshot_.wifi_connecting_ssid == hidden_connecting_ssid_) {
        return std::nullopt;
    }
    const RectF row_rc = GetNetworkRowRectLocal(snapshot_.wifi_networks.size());
    if (row_rc.IsEmpty()) {
        return std::nullopt;
    }
    return GetHiddenSecurityPillRectForRow(row_rc);
}

float WifiSubView::GetHiddenRowHeight() const noexcept {
    if (!hidden_row_selected_) {
        return kCollapsedRowHeightDip;
    }
    const bool needs_pw = (hidden_security_ != HiddenWifiSecurity::Open);
    const float after_inputs_y = needs_pw ? 158.0f : 122.0f;
    float total = after_inputs_y + 28.0f + 28.0f + 10.0f;
    if (!GetHiddenRowErrorMessage().empty()) {
        total += kErrorRowHeightDip;
    }
    return total;
}

float WifiSubView::GetRowHeightForEntry(const WifiNetworkEntry& entry) const noexcept {
    if (entry.ssid != selected_ssid_) {
        return kCollapsedRowHeightDip;
    }
    float base_h = kExpandedSimpleHeightDip;
    if (NeedsEnterpriseCredentialsForEntry(entry)) {
        base_h = ShouldShowAutoConnectForEntry(entry)
            ? kExpandedEnterpriseAutoHeightDip
            : kExpandedEnterpriseHeightDip;
    } else if (NeedsPasswordInputForEntry(entry)) {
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
    float cursor_y = vp.top - scroll_offset_y_ + GetLocationBannerOffset();
    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        const float row_h = GetRowHeightForEntry(snapshot_.wifi_networks[i]);
        if (i == index) {
            return RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        }
        cursor_y += row_h + kRowGapDip;
    }
    if (HasHiddenNetworkRow() && index == snapshot_.wifi_networks.size()) {
        return RectF::FromXYWH(vp.left, cursor_y, vp.Width(), GetHiddenRowHeight());
    }
    return RectF{};
}

float WifiSubView::GetKnownProfileRowHeight(const SavedWifiProfileEntry& entry) const noexcept {
    return (!selected_known_profile_.empty() && entry.profile_name == selected_known_profile_)
        ? kExpandedSimpleHeightDip
        : kCollapsedRowHeightDip;
}

RectF WifiSubView::GetKnownProfileRowRectLocal(size_t index) const noexcept {
    const RectF vp = GetListViewportRectLocal();
    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.saved_wifi_profiles.size(); ++i) {
        const float row_h = GetKnownProfileRowHeight(snapshot_.saved_wifi_profiles[i]);
        if (i == index) {
            return RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        }
        cursor_y += row_h + kRowGapDip;
    }
    return RectF{};
}

std::vector<WifiSubView::DetailPropertyRow> WifiSubView::BuildConnectionDetailRows() const {
    std::vector<DetailPropertyRow> rows;
    if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        return rows;
    }
    const WifiConnectionDetails& d = snapshot_.wifi_connection_details;

    if (!d.protocol_text.empty()) {
        rows.push_back({TrZhEnC(L"协议", L"Protocol"), d.protocol_text});
    }

    std::wstring band_val;
    if (!d.band_text.empty() && d.channel > 0) {
        band_val = std::format(L"{} (CH {})", d.band_text, d.channel);
    } else if (!d.band_text.empty()) {
        band_val = d.band_text;
    } else if (d.channel > 0) {
        band_val = std::format(L"CH {}", d.channel);
    }
    if (!band_val.empty()) {
        rows.push_back({TrZhEnC(L"频段与信道", L"Band & channel"), std::move(band_val)});
    }

    if (d.rx_rate_mbps > 0 || d.tx_rate_mbps > 0) {
        rows.push_back({
            TrZhEnC(L"链接速度 (接收/传输)", L"Link speed (Rx/Tx)"),
            std::format(L"{} / {} Mbps", d.rx_rate_mbps, d.tx_rate_mbps),
        });
    }

    if (!d.security_text.empty()) {
        rows.push_back({TrZhEnC(L"安全类型", L"Security"), d.security_text});
    }

    if (!d.ipv4_address.empty()) {
        rows.push_back({TrZhEnC(L"IPv4 地址", L"IPv4 address"), d.ipv4_address});
    }

    if (!d.ipv6_address.empty()) {
        rows.push_back({TrZhEnC(L"IPv6 地址", L"IPv6 address"), d.ipv6_address});
    }

    if (!d.gateway.empty()) {
        rows.push_back({TrZhEnC(L"默认网关", L"Default gateway"), d.gateway});
    }

    if (!d.dns_servers.empty()) {
        rows.push_back({TrZhEnC(L"DNS 服务器", L"DNS servers"), d.dns_servers});
    }

    if (!d.mac_address.empty()) {
        rows.push_back({TrZhEnC(L"物理地址 (MAC)", L"Physical address (MAC)"), d.mac_address});
    }

    return rows;
}

void WifiSubView::EnsureSelectedRowVisible() noexcept {
    const RectF vp = GetListViewportRectLocal();
    if (vp.Height() <= 1.0f) {
        return;
    }

    float target_top_in_content = -1.0f;
    float target_h = 0.0f;

    if (view_mode_ == ViewMode::NetworkList) {
        if (!HasHiddenNetworkRow()) {
            return;
        }
        float content_y = GetLocationBannerOffset();
        for (const auto& entry : snapshot_.wifi_networks) {
            const float h = GetRowHeightForEntry(entry);
            if (!hidden_row_selected_ && !selected_ssid_.empty() && entry.ssid == selected_ssid_) {
                target_top_in_content = content_y;
                target_h = h;
                break;
            }
            content_y += h + kRowGapDip;
        }
        if (hidden_row_selected_) {
            target_top_in_content = content_y;
            target_h = GetHiddenRowHeight();
        }
    } else if (view_mode_ == ViewMode::KnownNetworks) {
        if (selected_known_profile_.empty()) {
            return;
        }
        float content_y = 0.0f;
        for (const auto& entry : snapshot_.saved_wifi_profiles) {
            const float h = GetKnownProfileRowHeight(entry);
            if (entry.profile_name == selected_known_profile_) {
                target_top_in_content = content_y;
                target_h = h;
                break;
            }
            content_y += h + kRowGapDip;
        }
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
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
}

float WifiSubView::GetDetailRowsStartOffsetInContent() const noexcept {
    return kDetailsHeaderCardHeightDip + kRowGapDip +
        kDetailSettingRowHeightDip + kRowGapDip +
        kDetailSettingRowHeightDip + kDetailSettingsSeparatorHeightDip;
}

std::optional<RectF> WifiSubView::GetDetailCategoryButtonRectLocal() const noexcept {
    if (view_mode_ != ViewMode::ConnectionDetails ||
        !snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        return std::nullopt;
    }
    const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
    const bool can_toggle = !d.adapter_guid.empty() &&
        (d.network_category == WifiNetworkCategory::Public ||
         d.network_category == WifiNetworkCategory::Private);
    if (!can_toggle) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    const float row_top = vp.top - scroll_offset_y_ + kDetailsHeaderCardHeightDip + kRowGapDip;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const float pill_w = is_en ? 120.0f : 108.0f;
    const float pill_h = 28.0f;
    const float pill_x = vp.right - 10.0f - pill_w;
    const float pill_y = row_top + (kDetailSettingRowHeightDip - pill_h) * 0.5f;
    return RectF::FromXYWH(pill_x, pill_y, pill_w, pill_h);
}

std::optional<RectF> WifiSubView::GetDetailMeteredRowRectLocal() const noexcept {
    if (view_mode_ != ViewMode::ConnectionDetails ||
        !snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        return std::nullopt;
    }
    if (snapshot_.wifi_connection_details.profile_name.empty()) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    const float row_top = vp.top - scroll_offset_y_ +
        kDetailsHeaderCardHeightDip + kRowGapDip +
        kDetailSettingRowHeightDip + kRowGapDip;
    return RectF::FromXYWH(vp.left, row_top, vp.Width(), kDetailSettingRowHeightDip);
}

std::optional<RectF> WifiSubView::GetDetailMeteredSwitchRectLocal() const noexcept {
    const auto row_rc = GetDetailMeteredRowRectLocal();
    if (!row_rc.has_value()) {
        return std::nullopt;
    }
    return RectF::FromXYWH(
        row_rc->right - 10.0f - qs_style::kSwitchWidthDip,
        row_rc->top + (kDetailSettingRowHeightDip - qs_style::kSwitchHeightDip) * 0.5f,
        qs_style::kSwitchWidthDip,
        qs_style::kSwitchHeightDip);
}

float WifiSubView::GetTotalListContentHeight() const noexcept {
    if (view_mode_ == ViewMode::NetworkList) {
        if (!HasHiddenNetworkRow()) {
            return 0.0f;
        }
        float total = GetLocationBannerOffset();
        for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
            total += GetRowHeightForEntry(snapshot_.wifi_networks[i]) + kRowGapDip;
        }
        total += GetHiddenRowHeight();
        return total;
    }

    if (view_mode_ == ViewMode::KnownNetworks) {
        if (snapshot_.saved_wifi_profiles.empty()) {
            return 0.0f;
        }
        float total = 0.0f;
        for (size_t i = 0; i < snapshot_.saved_wifi_profiles.size(); ++i) {
            total += GetKnownProfileRowHeight(snapshot_.saved_wifi_profiles[i]);
            if (i + 1 < snapshot_.saved_wifi_profiles.size()) {
                total += kRowGapDip;
            }
        }
        return total;
    }

    if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        return 0.0f;
    }
    const auto rows = BuildConnectionDetailRows();
    float total = kDetailsHeaderCardHeightDip + kRowGapDip +
        kDetailSettingRowHeightDip + kRowGapDip +
        kDetailSettingRowHeightDip;
    if (!rows.empty()) {
        total += kDetailSettingsSeparatorHeightDip +
            static_cast<float>(rows.size()) * kDetailRowHeightDip +
            static_cast<float>(rows.size() - 1) * kDetailRowGapDip;
    }
    return total;
}

float WifiSubView::GetMaxScrollY() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    return (std::max)(0.0f, GetTotalListContentHeight() - vp.Height());
}

std::optional<size_t> WifiSubView::HitTestNetworkRow(PointF local_pt) const noexcept {
    if (view_mode_ != ViewMode::NetworkList || !HasHiddenNetworkRow()) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    float cursor_y = vp.top - scroll_offset_y_ + GetLocationBannerOffset();
    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        const float row_h = GetRowHeightForEntry(snapshot_.wifi_networks[i]);
        if (local_pt.y >= cursor_y && local_pt.y <= cursor_y + row_h) {
            return i;
        }
        cursor_y += row_h + kRowGapDip;
    }
    const float hidden_h = GetHiddenRowHeight();
    if (local_pt.y >= cursor_y && local_pt.y <= cursor_y + hidden_h) {
        return snapshot_.wifi_networks.size();
    }
    return std::nullopt;
}

std::optional<size_t> WifiSubView::HitTestKnownProfileRow(PointF local_pt) const noexcept {
    if (view_mode_ != ViewMode::KnownNetworks || snapshot_.saved_wifi_profiles.empty()) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.saved_wifi_profiles.size(); ++i) {
        const float row_h = GetKnownProfileRowHeight(snapshot_.saved_wifi_profiles[i]);
        if (local_pt.y >= cursor_y && local_pt.y <= cursor_y + row_h) {
            return i;
        }
        cursor_y += row_h + kRowGapDip;
    }
    return std::nullopt;
}

std::optional<size_t> WifiSubView::HitTestDetailRow(PointF local_pt) const noexcept {
    if (view_mode_ != ViewMode::ConnectionDetails ||
        !snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        return std::nullopt;
    }
    const RectF vp = GetListViewportRectLocal();
    if (!vp.Contains(local_pt)) {
        return std::nullopt;
    }
    const auto rows = BuildConnectionDetailRows();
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
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    UpdateModeChrome();
    ArrangeHeaderAndFooter();
    ArrangeInlineControls();
}

void WifiSubView::ArrangeInlineControls() {
    if (!secondary_edit_ || !password_edit_ || !primary_action_btn_ ||
        !cancel_btn_ || !portal_btn_ || !details_btn_) {
        return;
    }

    const RectF vp = GetListViewportRectLocal();
    const float inner_left = vp.left + 46.0f;
    const float inner_right = vp.right - 10.0f;
    const float inner_w = (std::max)(80.0f, inner_right - inner_left);
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    auto rect_in_vp = [&](const RectF& rc) noexcept -> bool {
        return rc.top >= vp.top - 2.0f && rc.bottom <= vp.bottom + 2.0f;
    };

    bool show_secondary = false;
    bool show_password = false;
    bool show_primary = false;
    bool show_cancel = false;
    bool show_portal = false;
    bool show_details = false;

    RectF secondary_rc{};
    RectF password_rc{};
    RectF primary_rc{};
    RectF cancel_rc{};
    RectF portal_rc{};
    RectF details_rc{};

    if (view_mode_ == ViewMode::NetworkList && HasHiddenNetworkRow()) {
        if (hidden_row_selected_) {
            const RectF row_rc = GetNetworkRowRectLocal(snapshot_.wifi_networks.size());
            const float row_top = row_rc.top;
            const bool needs_pw = (hidden_security_ != HiddenWifiSecurity::Open);
            const bool has_err = !GetHiddenRowErrorMessage().empty();
            const float err_offset = has_err ? kErrorRowHeightDip : 0.0f;
            const bool is_connecting = (!hidden_connecting_ssid_.empty() &&
                snapshot_.wifi_connecting_ssid == hidden_connecting_ssid_);

            secondary_edit_->SetPlaceholderText(TrZhEnC(L"网络名称 (SSID)", L"Network name (SSID)"));
            secondary_edit_->SetMaxLength(64);
            secondary_edit_->SetEnabled(!is_connecting);
            secondary_rc = RectF::FromXYWH(inner_left, row_top + 56.0f, inner_w, 30.0f);
            show_secondary = rect_in_vp(secondary_rc);

            if (needs_pw) {
                password_edit_->SetPlaceholderText(
                    TrZhEnC(L"输入网络安全密钥", L"Enter network security key"));
                password_edit_->SetEnabled(!is_connecting);
                password_rc = RectF::FromXYWH(inner_left, row_top + 124.0f, inner_w, 30.0f);
                show_password = rect_in_vp(password_rc);
            }

            const float after_inputs_y = needs_pw ? 158.0f : 122.0f;
            const float btn_y = row_top + after_inputs_y + 28.0f + err_offset;
            primary_rc = RectF::FromXYWH(inner_right - 132.0f, btn_y, 64.0f, 28.0f);
            cancel_rc = RectF::FromXYWH(inner_right - 62.0f, btn_y, 62.0f, 28.0f);

            primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
            primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Accent);
            primary_action_btn_->SetEnabled(!is_connecting);
            show_primary = rect_in_vp(primary_rc);

            cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
            show_cancel = rect_in_vp(cancel_rc);
        } else if (!selected_ssid_.empty()) {
            float cursor_y = vp.top - scroll_offset_y_;
            const WifiNetworkEntry* target_entry = nullptr;
            float row_top = 0.0f;

            for (const auto& entry : snapshot_.wifi_networks) {
                const float h = GetRowHeightForEntry(entry);
                if (entry.ssid == selected_ssid_) {
                    target_entry = &entry;
                    row_top = cursor_y;
                    break;
                }
                cursor_y += h + kRowGapDip;
            }

            if (target_entry != nullptr) {
                const bool show_ent = NeedsEnterpriseCredentialsForEntry(*target_entry);
                const bool show_pw = NeedsPasswordInputForEntry(*target_entry);
                const bool has_err = !GetErrorMessageForEntry(*target_entry).empty();
                const float err_offset = has_err ? kErrorRowHeightDip : 0.0f;
                const bool is_connecting = (!snapshot_.wifi_connecting_ssid.empty() &&
                    snapshot_.wifi_connecting_ssid == target_entry->ssid);

                secondary_edit_->SetEnabled(!is_connecting);
                password_edit_->SetEnabled(!is_connecting);
                primary_action_btn_->SetEnabled(!is_connecting);

                if (show_ent) {
                    const float base_btn_y = ShouldShowAutoConnectForEntry(*target_entry)
                        ? (row_top + 154.0f)
                        : (row_top + 128.0f);
                    const float btn_y = base_btn_y + err_offset;

                    secondary_edit_->SetPlaceholderText(TrZhEnC(L"用户名", L"Username"));
                    secondary_edit_->SetMaxLength(128);
                    secondary_rc = RectF::FromXYWH(inner_left, row_top + 56.0f, inner_w, 30.0f);
                    show_secondary = rect_in_vp(secondary_rc);

                    password_edit_->SetPlaceholderText(TrZhEnC(L"密码", L"Password"));
                    password_rc = RectF::FromXYWH(inner_left, row_top + 92.0f, inner_w, 30.0f);
                    show_password = rect_in_vp(password_rc);

                    primary_rc = RectF::FromXYWH(inner_right - 132.0f, btn_y, 64.0f, 28.0f);
                    cancel_rc = RectF::FromXYWH(inner_right - 62.0f, btn_y, 62.0f, 28.0f);

                    primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
                    primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Accent);
                    show_primary = rect_in_vp(primary_rc);

                    cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
                    show_cancel = rect_in_vp(cancel_rc);
                } else if (show_pw) {
                    const float base_btn_y = ShouldShowAutoConnectForEntry(*target_entry)
                        ? (row_top + 120.0f)
                        : (row_top + 94.0f);
                    const float btn_y = base_btn_y + err_offset;

                    password_edit_->SetPlaceholderText(
                        TrZhEnC(L"输入网络安全密钥", L"Enter network security key"));
                    password_rc = RectF::FromXYWH(inner_left, row_top + 56.0f, inner_w, 30.0f);
                    show_password = rect_in_vp(password_rc);

                    primary_rc = RectF::FromXYWH(inner_right - 132.0f, btn_y, 64.0f, 28.0f);
                    cancel_rc = RectF::FromXYWH(inner_right - 62.0f, btn_y, 62.0f, 28.0f);

                    primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
                    primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Accent);
                    show_primary = rect_in_vp(primary_rc);

                    cancel_btn_->SetText(TrZhEnC(L"取消", L"Cancel"));
                    show_cancel = rect_in_vp(cancel_rc);
                } else if (target_entry->is_connected) {
                    const float btn_y = row_top + 58.0f;
                    primary_action_btn_->SetText(TrZhEnC(L"断开", L"Disconnect"));
                    primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Standard);
                    details_btn_->SetText(TrZhEnC(L"属性", L"Properties"));
                    details_btn_->SetVisualStyle(ButtonVisualStyle::Subtle);

                    if (snapshot_.wlan_captive_portal) {
                        const float gap = is_en ? 5.0f : 6.0f;
                        float portal_w = is_en ? 104.0f : 108.0f;
                        float details_w = is_en ? 76.0f : 62.0f;
                        float disconnect_w = is_en ? 78.0f : 64.0f;
                        const float total_w = portal_w + details_w + disconnect_w + gap * 2.0f;
                        if (total_w > inner_w && total_w > 1.0f) {
                            const float scale = (inner_w - gap * 2.0f) / (portal_w + details_w + disconnect_w);
                            portal_w *= scale;
                            details_w *= scale;
                            disconnect_w *= scale;
                        }
                        const float disc_x = inner_right - disconnect_w;
                        const float det_x = disc_x - gap - details_w;
                        const float port_x = det_x - gap - portal_w;

                        portal_btn_->SetText(TrZhEnC(L"打开登录页", L"Open sign-in"));
                        portal_rc = RectF::FromXYWH(port_x, btn_y, portal_w, 28.0f);
                        details_rc = RectF::FromXYWH(det_x, btn_y, details_w, 28.0f);
                        primary_rc = RectF::FromXYWH(disc_x, btn_y, disconnect_w, 28.0f);

                        show_portal = rect_in_vp(portal_rc);
                        show_details = rect_in_vp(details_rc);
                        show_primary = rect_in_vp(primary_rc);
                    } else {
                        const float gap = 6.0f;
                        const float disconnect_w = is_en ? 82.0f : 72.0f;
                        const float details_w = is_en ? 78.0f : 66.0f;
                        const float disc_x = inner_right - disconnect_w;
                        const float det_x = disc_x - gap - details_w;

                        details_rc = RectF::FromXYWH(det_x, btn_y, details_w, 28.0f);
                        primary_rc = RectF::FromXYWH(disc_x, btn_y, disconnect_w, 28.0f);

                        show_details = rect_in_vp(details_rc);
                        show_primary = rect_in_vp(primary_rc);
                    }
                } else {
                    primary_rc = RectF::FromXYWH(
                        inner_right - 76.0f,
                        row_top + 58.0f + err_offset,
                        76.0f,
                        28.0f);
                    primary_action_btn_->SetText(TrZhEnC(L"连接", L"Connect"));
                    primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Accent);
                    show_primary = rect_in_vp(primary_rc);
                }
            }
        }
    } else if (view_mode_ == ViewMode::KnownNetworks && !selected_known_profile_.empty()) {
        float cursor_y = vp.top - scroll_offset_y_;
        for (const auto& entry : snapshot_.saved_wifi_profiles) {
            const float h = GetKnownProfileRowHeight(entry);
            if (entry.profile_name == selected_known_profile_) {
                if (!entry.is_group_policy) {
                    const float btn_w = is_en ? 72.0f : 64.0f;
                    primary_rc = RectF::FromXYWH(
                        inner_right - btn_w,
                        cursor_y + 58.0f,
                        btn_w,
                        28.0f);
                    primary_action_btn_->SetText(TrZhEnC(L"忘记", L"Forget"));
                    primary_action_btn_->SetVisualStyle(ButtonVisualStyle::Danger);
                    primary_action_btn_->SetEnabled(true);
                    show_primary = rect_in_vp(primary_rc);
                }
                break;
            }
            cursor_y += h + kRowGapDip;
        }
    }

    secondary_edit_->SetVisible(show_secondary);
    if (show_secondary) {
        secondary_edit_->Arrange(secondary_rc);
    }

    password_edit_->SetVisible(show_password);
    if (show_password) {
        password_edit_->Arrange(password_rc);
    }

    primary_action_btn_->SetVisible(show_primary);
    if (show_primary) {
        primary_action_btn_->Arrange(primary_rc);
    }

    cancel_btn_->SetVisible(show_cancel);
    if (show_cancel) {
        cancel_btn_->Arrange(cancel_rc);
    }

    portal_btn_->SetVisible(show_portal);
    if (show_portal) {
        portal_btn_->Arrange(portal_rc);
    }

    details_btn_->SetVisible(show_details);
    if (show_details) {
        details_btn_->Arrange(details_rc);
    }
}

void WifiSubView::HandlePrimaryActionClicked() {
    if (view_mode_ == ViewMode::KnownNetworks) {
        if (selected_known_profile_.empty() || ctx_.radioService == nullptr) {
            return;
        }
        auto it = std::find_if(
            snapshot_.saved_wifi_profiles.begin(),
            snapshot_.saved_wifi_profiles.end(),
            [this](const SavedWifiProfileEntry& p) {
                return p.profile_name == selected_known_profile_;
            });
        if (it != snapshot_.saved_wifi_profiles.end() && !it->is_group_policy) {
            const std::wstring profile_name = it->profile_name;
            ctx_.radioService->ForgetWifiNetworkAsync(profile_name);
            selected_known_profile_.clear();
            const float max_scroll = GetMaxScrollY();
            scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
            smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
            ArrangeInlineControls();
            Invalidate();
        }
        return;
    }

    if (view_mode_ != ViewMode::NetworkList) {
        return;
    }

    if (hidden_row_selected_) {
        SubmitHiddenNetworkConnect();
    } else {
        SubmitConnectForSelected();
    }
}

void WifiSubView::SubmitHiddenNetworkConnect() {
    if (!hidden_row_selected_ || ctx_.radioService == nullptr) {
        return;
    }
    if (!hidden_connecting_ssid_.empty() && snapshot_.wifi_connecting_ssid == hidden_connecting_ssid_) {
        return;
    }

    const std::wstring ssid = secondary_edit_ ? secondary_edit_->GetText() : std::wstring{};
    if (ssid.empty()) {
        local_error_ssid_ = std::wstring(kHiddenErrorTag);
        local_error_message_ = TrZhEnC(
            L"请输入网络名称 (SSID)",
            L"Please enter the network name (SSID)");
        EnsureSelectedRowVisible();
        ArrangeInlineControls();
        if (secondary_edit_ && secondary_edit_->IsVisible() && secondary_edit_->IsEnabled()) {
            secondary_edit_->RequestFocus();
        }
        Invalidate();
        return;
    }

    std::optional<std::wstring> pw_opt;
    if (hidden_security_ != HiddenWifiSecurity::Open) {
        const std::wstring pw = password_edit_ ? password_edit_->GetText() : std::wstring{};
        if (pw.empty()) {
            local_error_ssid_ = std::wstring(kHiddenErrorTag);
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
        if (pw.size() < 8) {
            local_error_ssid_ = std::wstring(kHiddenErrorTag);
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
        pw_opt = pw;
    }

    local_error_ssid_.clear();
    local_error_message_.clear();
    hidden_connecting_ssid_ = ssid;
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    ArrangeInlineControls();
    Invalidate();
    ctx_.radioService->ConnectHiddenWifiNetworkAsync(
        ssid, std::move(pw_opt), hidden_security_, auto_connect_checked_);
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
    if (NeedsEnterpriseCredentialsForEntry(*it)) {
        const std::wstring username = secondary_edit_ ? secondary_edit_->GetText() : std::wstring{};
        const std::wstring pw = password_edit_ ? password_edit_->GetText() : std::wstring{};
        if (username.empty()) {
            local_error_ssid_ = it->ssid;
            local_error_message_ = TrZhEnC(
                L"请输入用户名",
                L"Please enter your username");
            EnsureSelectedRowVisible();
            ArrangeInlineControls();
            if (secondary_edit_ && secondary_edit_->IsVisible() && secondary_edit_->IsEnabled()) {
                secondary_edit_->RequestFocus();
            }
            Invalidate();
            return;
        }
        if (pw.empty()) {
            local_error_ssid_ = it->ssid;
            local_error_message_ = TrZhEnC(
                L"请输入密码",
                L"Please enter your password");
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
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        ArrangeInlineControls();
        Invalidate();
        ctx_.radioService->ConnectEnterpriseWifiNetworkAsync(
            it->ssid, username, pw, auto_connect_checked_);
    } else if (needs_password_input_) {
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
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        ArrangeInlineControls();
        Invalidate();
        ctx_.radioService->ConnectWifiNetworkAsync(it->ssid, pw, auto_connect_checked_);
    } else {
        local_error_ssid_.clear();
        local_error_message_.clear();
        hide_auto_connect_for_selection_ = true;
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        ArrangeInlineControls();
        Invalidate();
        ctx_.radioService->ConnectWifiNetworkAsync(it->ssid, std::nullopt, auto_connect_checked_);
    }
}

void WifiSubView::ShowNetworkContextMenu(const std::wstring& profile_or_ssid, bool include_properties) {
    if (profile_or_ssid.empty() || ctx_.radioService == nullptr) {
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

    std::vector<ui::PopupMenuItem> items;

    if (include_properties) {
        ui::PopupMenuItem props_item{};
        props_item.label = TrZhEnC(L"属性", L"Properties");
        props_item.icon = FluentIconGlyph::Properties;
        props_item.on_invoke = [this, alive_weak]() {
            if (alive_weak.expired()) {
                return;
            }
            OpenConnectionDetails();
        };
        items.push_back(std::move(props_item));
    }

    ui::PopupMenuItem forget_item{};
    forget_item.label = TrZhEnC(L"忘记", L"Forget");
    forget_item.icon = FluentIconGlyph::Delete;
    forget_item.on_invoke = [this, alive_weak, profile_or_ssid, radio_svc]() {
        if (radio_svc != nullptr) {
            radio_svc->ForgetWifiNetworkAsync(profile_or_ssid);
        }
        if (alive_weak.expired()) {
            return;
        }
        if (selected_ssid_ == profile_or_ssid || selected_known_profile_ == profile_or_ssid) {
            CollapseSelection();
        }
    };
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

bool WifiSubView::CopyTextToClipboard(std::wstring_view text) const noexcept {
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

void WifiSubView::CopyAllConnectionDetails() {
    if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        return;
    }

    const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
    const auto rows = BuildConnectionDetailRows();

    std::vector<std::wstring> lines;
    const std::wstring& ssid = !d.ssid.empty() ? d.ssid : snapshot_.wlan_ssid;
    if (!ssid.empty()) {
        lines.push_back(L"SSID: " + ssid);
    }
    if (d.network_category != WifiNetworkCategory::Unknown) {
        lines.push_back(
            std::wstring(TrZhEn(L"网络配置文件", L"Network profile")) + L": " +
            std::wstring(ResolveNetworkCategoryCopyLabel(d.network_category)));
    }
    if (d.metered_known || !d.profile_name.empty()) {
        lines.push_back(
            std::wstring(TrZhEn(L"按流量计费", L"Metered connection")) + L": " +
            std::wstring(d.is_metered ? TrZhEn(L"开", L"On") : TrZhEn(L"关", L"Off")));
    }
    for (const auto& row : rows) {
        lines.push_back(row.label + L": " + row.value);
    }

    if (lines.empty()) {
        return;
    }

    std::wstring all_text;
    for (size_t i = 0; i < lines.size(); ++i) {
        all_text.append(lines[i]);
        if (i + 1 < lines.size()) {
            all_text.append(L"\r\n");
        }
    }

    if (CopyTextToClipboard(all_text)) {
        copied_detail_index_.reset();
        copied_all_ = true;
        copied_until_tick_ms_ = ::GetTickCount64() + kCopiedFeedbackDurationMs;
        UpdateModeChrome();
        ScheduleCopiedFeedbackReset();
        Invalidate();
    }
}

void WifiSubView::ScheduleCopiedFeedbackReset() {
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

void WifiSubView::ClearCopiedFeedback(bool update_button) {
    if (copied_anim_handle_ != kInvalidAnimationHandle) {
        if (auto* host = GetHost()) {
            host->GetAnimations().Cancel(copied_anim_handle_);
        }
        copied_anim_handle_ = kInvalidAnimationHandle;
    }
    copied_detail_index_.reset();
    copied_all_ = false;
    copied_until_tick_ms_ = 0;
    if (update_button) {
        UpdateModeChrome();
    }
}

void WifiSubView::PaintAutoConnectCheckbox(
    const PaintContext& ctx,
    const RectF& cb_rc,
    bool checked,
    bool hovered,
    bool pressed,
    bool disabled,
    float opacity) const {
    const float eff_op = opacity * (disabled ? 0.45f : 1.0f);
    auto mod_brush = [&](ThemeBrushRole role, float extra_a = 1.0f) -> ID2D1SolidColorBrush* {
        if (eff_op >= 0.999f && extra_a >= 0.999f) {
            return ctx.brushes->GetBrush(role);
        }
        ColorRgba c = ctx.brushes->GetBrushColor(role);
        c.a *= (eff_op * extra_a);
        return ctx.brushes->GetOrCreateSolidBrush(c);
    };

    const float box_sz = 16.0f;
    const RectF box_rc = RectF::FromXYWH(
        cb_rc.left,
        cb_rc.top + (cb_rc.Height() - box_sz) * 0.5f,
        box_sz,
        box_sz);
    const D2D1_ROUNDED_RECT box_rr = D2D1::RoundedRect(
        D2D1::RectF(box_rc.left, box_rc.top, box_rc.right, box_rc.bottom),
        4.0f,
        4.0f);

    if (checked) {
        const ThemeBrushRole fill_role = (!disabled && pressed)
            ? ThemeBrushRole::AccentDark
            : ((!disabled && hovered) ? ThemeBrushRole::AccentLight : ThemeBrushRole::Accent);
        if (auto* cb_fill = mod_brush(fill_role)) {
            ctx.dc->FillRoundedRectangle(box_rr, cb_fill);
        }
        if (auto* cb_mark = mod_brush(ThemeBrushRole::AccentText)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, box_rc, cb_mark, 10.5f);
        }
    } else {
        if (auto* cb_bg = mod_brush(ThemeBrushRole::BgSurface, (!disabled && hovered) ? 0.95f : 0.72f)) {
            ctx.dc->FillRoundedRectangle(box_rr, cb_bg);
        }
        if (auto* cb_bd = mod_brush(ThemeBrushRole::TextSecondary, (!disabled && hovered) ? 0.88f : 0.68f)) {
            ctx.dc->DrawRoundedRectangle(box_rr, cb_bd, 1.2f);
        }
    }

    if (auto* label_br = mod_brush(ThemeBrushRole::TextPrimary)) {
        const std::wstring_view cb_label = TrZhEn(L"自动连接", L"Connect automatically");
        const float lbl_x = box_rc.right + 7.0f;
        const float lbl_w = (std::max)(40.0f, cb_rc.right - lbl_x + 8.0f);
        if (auto cb_l = ctx.brushes->CreateTextLayout(
                cb_label, TextFormatRole::Caption, lbl_w, cb_rc.Height(), true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(lbl_x, cb_rc.top), cb_l.Get(), label_br);
        }
    }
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
    ID2D1SolidColorBrush* danger_brush = mod_brush(ThemeBrushRole::Danger);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // 1. Header Title (always Regular TextFormatRole::Body) + Mode-specific controls
    const float title_x = kHorizontalPaddingDip + 34.0f;
    std::wstring_view header_title = Tr(StringId::QuickSettingsWlan);
    float title_max_w = 90.0f;
    if (view_mode_ == ViewMode::KnownNetworks) {
        header_title = TrZhEn(L"已知网络", L"Known networks");
        title_max_w = (std::max)(80.0f, local.Width() - title_x - kHorizontalPaddingDip);
    } else if (view_mode_ == ViewMode::ConnectionDetails) {
        header_title = TrZhEn(L"网络属性", L"Network properties");
        title_max_w = (std::max)(80.0f, local.Width() - title_x - kHorizontalPaddingDip - 36.0f);
    }

    if (text_primary != nullptr) {
        if (auto tl = ctx.brushes->CreateTextLayout(
                header_title, TextFormatRole::Body, title_max_w, kHeaderHeightDip, true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), tl.Get(), text_primary);
        }
    }

    if (view_mode_ == ViewMode::NetworkList) {
        const bool error_shown_on_hidden =
            hidden_row_selected_ &&
            !hidden_connecting_ssid_.empty() &&
            snapshot_.wifi_status_is_error &&
            snapshot_.wifi_error_ssid == hidden_connecting_ssid_;
        const bool error_shown_on_row =
            error_shown_on_hidden ||
            (snapshot_.wifi_status_is_error &&
             !snapshot_.wifi_error_ssid.empty() &&
             snapshot_.wlan_enabled &&
             std::any_of(
                 snapshot_.wifi_networks.begin(),
                 snapshot_.wifi_networks.end(),
                 [this](const WifiNetworkEntry& e) {
                     return e.ssid == snapshot_.wifi_error_ssid && !e.is_connected;
                 }));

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
            if (auto sl = ctx.brushes->CreateTextLayout(
                    hdr_status, TextFormatRole::Caption, st_w, kHeaderHeightDip, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(st_x, 0.0f), sl.Get(), hdr_status_brush);
            }
        }

        // Unified Fill-only Pill Toggle Switch in Header
        const RectF sw_rc = GetToggleSwitchRectLocal();
        const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
        qs_style::DrawToggleSwitch(
            ctx.dc, ctx.brushes, sw_rc, snapshot_.wlan_enabled, snapshot_.wlan_supported,
            is_dark_theme, switch_hovered_, switch_pressed_, op);
        if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::HeaderToggle && snapshot_.wlan_supported) {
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

    // 2. Body by Active ViewMode
    const RectF vp = GetListViewportRectLocal();
    if (view_mode_ == ViewMode::NetworkList) {
        PaintNetworkListBody(ctx, vp);
    } else if (view_mode_ == ViewMode::KnownNetworks) {
        PaintKnownNetworksBody(ctx, vp);
    } else {
        PaintConnectionDetailsBody(ctx, vp);
    }

    // 3. Unified Modern Scrollbar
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

void WifiSubView::PaintNetworkListBody(const PaintContext& ctx, const RectF& vp) {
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
    ID2D1SolidColorBrush* danger_brush = mod_brush(ThemeBrushRole::Danger);

    if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled) {
        const std::wstring_view msg = !snapshot_.wlan_supported
            ? TrZhEn(L"未检测到 WLAN 适配器", L"No Wi-Fi adapter detected")
            : TrZhEn(L"WLAN 已关闭", L"Wi-Fi is turned off");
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
        (std::max)(10.5f, base_font - 1.5f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    float cursor_y = vp.top - scroll_offset_y_;

    if (ShowLocationPermissionBanner()) {
        const RectF hint_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), kLocationBannerHeightDip);
        cursor_y += kLocationBannerHeightDip + kRowGapDip;

        if (hint_rc.bottom >= vp.top - 2.0f && hint_rc.top <= vp.bottom + 2.0f && text_secondary != nullptr) {
            if (auto hint_l = ctx.brushes->CreateTextLayout(
                    TrZhEn(L"需要位置权限以扫描 WLAN", L"Location permission required to scan Wi-Fi"),
                    TextFormatRole::Caption,
                    hint_rc.Width(),
                    hint_rc.Height(),
                    true)) {
                hint_l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(hint_rc.left, hint_rc.top), hint_l.Get(), text_secondary);
            }
        }
    }

    for (size_t i = 0; i < snapshot_.wifi_networks.size(); ++i) {
        const WifiNetworkEntry& entry = snapshot_.wifi_networks[i];
        const float row_h = GetRowHeightForEntry(entry);
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        cursor_y += row_h + kRowGapDip;

        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const bool is_selected = (!hidden_row_selected_ && entry.ssid == selected_ssid_);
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
        if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::NetworkRow && kb_focus_index_ == i) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
        }

        // Left Accent indicator pill for connected network
        if (entry.is_connected && accent_brush != nullptr) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(row_rc.left + 3.5f, row_rc.top + 18.0f, row_rc.left + 6.5f, row_rc.top + 38.0f),
                    1.5f, 1.5f),
                accent_brush);
        }

        // Wi-Fi Signal Strength Icon + Security Lock Badge
        const RectF icon_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top + 12.0f, 28.0f, 32.0f);
        ID2D1SolidColorBrush* icon_br = entry.is_connected && accent_brush != nullptr
            ? accent_brush
            : text_primary;
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                core::ResolveWifiSignalGlyph(entry.signal_quality),
                icon_rc,
                icon_br,
                18.0f);
        }
        if ((entry.is_secured || entry.is_enterprise) && text_secondary != nullptr) {
            const RectF lock_rc = RectF::FromXYWH(icon_rc.right - 10.5f, icon_rc.bottom - 12.5f, 12.0f, 12.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Lock, lock_rc, text_secondary, 10.0f);
        }

        // SSID & Connection / Security Subtitle
        const float text_x = row_rc.left + 46.0f;
        const float text_w = (std::max)(60.0f, row_rc.right - 12.0f - text_x);
        if (text_primary != nullptr) {
            auto name_l = list_title_fmt != nullptr
                ? ctx.brushes->GetOrCreateTextLayout(entry.ssid, list_title_fmt, text_w, 22.0f, true)
                : ctx.brushes->GetOrCreateTextLayout(entry.ssid, TextFormatRole::Body, text_w, 22.0f, true);
            if (name_l) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 7.0f), name_l.Get(), text_primary);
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
            if (snapshot_.wlan_captive_portal) {
                sub_text = TrZhEn(L"需要登录 · 打开认证页", L"Action needed · Sign in");
                sub_br = accent_brush != nullptr ? accent_brush : text_secondary;
            } else if (entry.has_internet) {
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
        } else if (entry.is_enterprise) {
            sub_text = TrZhEn(L"企业网络 (802.1X)", L"Enterprise (802.1X)");
        } else {
            sub_text = entry.is_secured
                ? TrZhEn(L"安全", L"Secured")
                : TrZhEn(L"开放", L"Open");
        }

        if (sub_br != nullptr) {
            auto sub_l = list_sub_fmt != nullptr
                ? ctx.brushes->GetOrCreateTextLayout(sub_text, list_sub_fmt, text_w, 18.0f, true)
                : ctx.brushes->GetOrCreateTextLayout(sub_text, TextFormatRole::Caption, text_w, 18.0f, true);
            if (sub_l) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 31.0f), sub_l.Get(), sub_br);
            }
        }

        // Inline validation / connection error message when expanded
        if (is_selected && !err_msg.empty() && danger_brush != nullptr) {
            const float inner_left = row_rc.left + 46.0f;
            const float inner_right = row_rc.right - 10.0f;
            const float err_w = (std::max)(60.0f, inner_right - inner_left);
            float err_y = row_rc.top + 56.0f;
            if (NeedsEnterpriseCredentialsForEntry(entry)) {
                err_y = ShouldShowAutoConnectForEntry(entry)
                    ? (row_rc.top + 152.0f)
                    : (row_rc.top + 126.0f);
            } else if (NeedsPasswordInputForEntry(entry)) {
                const float base_btn_y = ShouldShowAutoConnectForEntry(entry)
                    ? (row_rc.top + 120.0f)
                    : (row_rc.top + 94.0f);
                err_y = base_btn_y - 4.0f;
            }
            if (auto err_l = ctx.brushes->CreateTextLayout(
                    err_msg, TextFormatRole::Caption, err_w, kErrorRowHeightDip, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, err_y), err_l.Get(), danger_brush);
            }
        }

        // Inline "Auto-connect" checkbox when expanded & not yet connecting/connected
        if (const auto cb_rc = GetAutoConnectCheckboxRectForRow(entry, row_rc)) {
            PaintAutoConnectCheckbox(
                ctx, *cb_rc, auto_connect_checked_, auto_connect_hovered_, auto_connect_pressed_, false, op);
            if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, cb_rc->Inflate(2.0f, 1.0f), 4.0f, op);
            }
        }
    }

    // Virtual Hidden Network Row (index == snapshot_.wifi_networks.size())
    {
        const size_t hidden_idx = snapshot_.wifi_networks.size();
        const float hidden_h = GetHiddenRowHeight();
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), hidden_h);

        if (row_rc.bottom >= vp.top - 2.0f && row_rc.top <= vp.bottom + 2.0f) {
            const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == hidden_idx);
            const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == hidden_idx);

            const D2D1_ROUNDED_RECT row_rr = D2D1::RoundedRect(
                D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom), 6.0f, 6.0f);

            if (hidden_row_selected_) {
                if (auto* surf_br = mod_brush(ThemeBrushRole::BgSurface, 0.90f)) {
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
            if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::NetworkRow && kb_focus_index_ == hidden_idx) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
            }

            const RectF icon_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top + 12.0f, 28.0f, 32.0f);
            if (text_secondary != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Add, icon_rc, text_secondary, 17.0f);
            }

            const float text_x = row_rc.left + 46.0f;
            const float text_w = (std::max)(60.0f, row_rc.right - 12.0f - text_x);
            if (text_primary != nullptr) {
                auto name_l = list_title_fmt != nullptr
                    ? ctx.brushes->CreateTextLayout(
                          TrZhEn(L"隐藏的网络", L"Hidden network"), list_title_fmt, text_w, 22.0f, true)
                    : ctx.brushes->CreateTextLayout(
                          TrZhEn(L"隐藏的网络", L"Hidden network"), TextFormatRole::Body, text_w, 22.0f, true);
                if (name_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 7.0f), name_l.Get(), text_primary);
                }
            }

            const bool is_hidden_connecting = (!hidden_connecting_ssid_.empty() &&
                snapshot_.wifi_connecting_ssid == hidden_connecting_ssid_);
            const std::wstring_view hidden_sub = is_hidden_connecting
                ? TrZhEn(L"正在连接...", L"Connecting...")
                : TrZhEn(L"手动输入名称连接", L"Enter SSID manually");
            if (text_secondary != nullptr) {
                auto sub_l = list_sub_fmt != nullptr
                    ? ctx.brushes->CreateTextLayout(hidden_sub, list_sub_fmt, text_w, 18.0f, true)
                    : ctx.brushes->CreateTextLayout(hidden_sub, TextFormatRole::Caption, text_w, 18.0f, true);
                if (sub_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 31.0f), sub_l.Get(), text_secondary);
                }
            }

            if (hidden_row_selected_) {
                const float inner_left = row_rc.left + 46.0f;
                const float inner_right = row_rc.right - 10.0f;
                const RectF pill_rc = GetHiddenSecurityPillRectForRow(row_rc);

                // Security label on left
                if (text_secondary != nullptr) {
                    const float lbl_w = (std::max)(40.0f, pill_rc.left - 8.0f - inner_left);
                    if (auto sec_l = ctx.brushes->CreateTextLayout(
                            TrZhEn(L"安全类型", L"Security"), TextFormatRole::Caption, lbl_w, pill_rc.Height(), true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, pill_rc.top), sec_l.Get(), text_secondary);
                    }
                }

                // Security cycle pill on right
                const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                    D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom), 6.0f, 6.0f);
                if (auto* pill_bg = mod_brush(ThemeBrushRole::BgSurface, 0.85f)) {
                    ctx.dc->FillRoundedRectangle(pill_rr, pill_bg);
                }
                if (security_pill_pressed_) {
                    if (auto* pr_br = mod_brush(ThemeBrushRole::PressedOverlay)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, pr_br);
                    }
                } else if (security_pill_hovered_) {
                    if (auto* hv_br = mod_brush(ThemeBrushRole::HoverOverlay)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, hv_br);
                    }
                }
                if (auto* pill_bd = mod_brush(ThemeBrushRole::BorderSubtle)) {
                    ctx.dc->DrawRoundedRectangle(pill_rr, pill_bd, 1.0f);
                }
                if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::HiddenSecurityPill) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, pill_rc, 6.0f, op);
                }
                if (text_primary != nullptr) {
                    if (auto val_l = ctx.brushes->CreateTextLayout(
                            ResolveHiddenSecurityLabel(hidden_security_),
                            TextFormatRole::Caption,
                            pill_rc.Width() - 8.0f,
                            pill_rc.Height(),
                            true)) {
                        val_l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(pill_rc.left + 4.0f, pill_rc.top), val_l.Get(), text_primary);
                    }
                }

                // Auto-connect checkbox
                const RectF cb_rc = GetHiddenAutoConnectCheckboxRectForRow(row_rc);
                PaintAutoConnectCheckbox(
                    ctx, cb_rc, auto_connect_checked_, auto_connect_hovered_, auto_connect_pressed_,
                    is_hidden_connecting, op);
                if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox && !is_hidden_connecting) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, cb_rc.Inflate(2.0f, 1.0f), 4.0f, op);
                }

                // Validation / connection error message
                const std::wstring err_msg = GetHiddenRowErrorMessage();
                if (!err_msg.empty() && danger_brush != nullptr) {
                    const float err_w = (std::max)(60.0f, inner_right - inner_left);
                    const float err_y = cb_rc.top + 26.0f;
                    if (auto err_l = ctx.brushes->CreateTextLayout(
                            err_msg, TextFormatRole::Caption, err_w, kErrorRowHeightDip, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, err_y), err_l.Get(), danger_brush);
                    }
                }
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

void WifiSubView::PaintKnownNetworksBody(const PaintContext& ctx, const RectF& vp) {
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

    if (snapshot_.saved_wifi_profiles.empty()) {
        if (text_secondary != nullptr) {
            if (auto el = ctx.brushes->CreateTextLayout(
                    TrZhEn(L"暂无已保存的网络", L"No known networks"),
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
        (std::max)(10.5f, base_font - 1.5f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    float cursor_y = vp.top - scroll_offset_y_;
    for (size_t i = 0; i < snapshot_.saved_wifi_profiles.size(); ++i) {
        const SavedWifiProfileEntry& entry = snapshot_.saved_wifi_profiles[i];
        const float row_h = GetKnownProfileRowHeight(entry);
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), row_h);
        cursor_y += row_h + kRowGapDip;

        if (row_rc.bottom < vp.top - 2.0f || row_rc.top > vp.bottom + 2.0f) {
            continue;
        }

        const bool is_selected = (!selected_known_profile_.empty() && entry.profile_name == selected_known_profile_);
        const bool is_hovered = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_pressed = (pressed_index_.has_value() && *pressed_index_ == i);
        const bool is_connected_profile = snapshot_.wlan_connected &&
            !snapshot_.wlan_ssid.empty() &&
            (entry.ssid == snapshot_.wlan_ssid || entry.profile_name == snapshot_.wlan_ssid);

        const D2D1_ROUNDED_RECT row_rr = D2D1::RoundedRect(
            D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom), 6.0f, 6.0f);

        if (is_selected || is_connected_profile) {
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
        if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::KnownRow && kb_focus_index_ == i) {
            qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
        }

        const RectF icon_rc = RectF::FromXYWH(row_rc.left + 12.0f, row_rc.top + 12.0f, 28.0f, 32.0f);
        ID2D1SolidColorBrush* icon_br = (is_connected_profile && accent_brush != nullptr)
            ? accent_brush
            : text_primary;
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Wifi, icon_rc, icon_br, 18.0f);
        }
        if (!entry.auth_display.empty() && entry.auth_display != L"Open" && text_secondary != nullptr) {
            const RectF lock_rc = RectF::FromXYWH(icon_rc.right - 10.5f, icon_rc.bottom - 12.5f, 12.0f, 12.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Lock, lock_rc, text_secondary, 10.0f);
        }

        const float text_x = row_rc.left + 46.0f;
        const float text_w = (std::max)(60.0f, row_rc.right - 12.0f - text_x);
        const std::wstring& title_str = !entry.ssid.empty() ? entry.ssid : entry.profile_name;
        if (text_primary != nullptr) {
            auto name_l = list_title_fmt != nullptr
                ? ctx.brushes->GetOrCreateTextLayout(title_str, list_title_fmt, text_w, 22.0f, true)
                : ctx.brushes->GetOrCreateTextLayout(title_str, TextFormatRole::Body, text_w, 22.0f, true);
            if (name_l) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 7.0f), name_l.Get(), text_primary);
            }
        }

        std::wstring sub_str = entry.is_auto_connect
            ? TrZhEnC(L"自动连接", L"Auto-connect")
            : TrZhEnC(L"手动连接", L"Manual");
        if (!entry.auth_display.empty()) {
            sub_str.append(L" \u00B7 ");
            if (entry.auth_display == L"Open") {
                sub_str.append(TrZhEn(L"开放", L"Open"));
            } else {
                sub_str.append(entry.auth_display);
            }
        }
        if (entry.is_hidden) {
            sub_str.append(L" \u00B7 ");
            sub_str.append(TrZhEn(L"隐藏", L"Hidden"));
        }
        if (entry.is_group_policy) {
            sub_str.append(L" \u00B7 ");
            sub_str.append(TrZhEn(L"组策略", L"Group Policy"));
        }

        if (text_secondary != nullptr) {
            auto sub_l = list_sub_fmt != nullptr
                ? ctx.brushes->GetOrCreateTextLayout(sub_str, list_sub_fmt, text_w, 18.0f, true)
                : ctx.brushes->GetOrCreateTextLayout(sub_str, TextFormatRole::Caption, text_w, 18.0f, true);
            if (sub_l) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 31.0f), sub_l.Get(), text_secondary);
            }
        }

        if (const auto cb_rc = GetKnownAutoConnectCheckboxRectForRow(entry, row_rc)) {
            PaintAutoConnectCheckbox(
                ctx,
                *cb_rc,
                entry.is_auto_connect,
                !entry.is_group_policy && auto_connect_hovered_,
                !entry.is_group_policy && auto_connect_pressed_,
                entry.is_group_policy,
                op);
            if (!entry.is_group_policy && IsKbFocusRingVisible() &&
                kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, cb_rc->Inflate(2.0f, 1.0f), 4.0f, op);
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

void WifiSubView::PaintConnectionDetailsBody(const PaintContext& ctx, const RectF& vp) {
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

    if (!snapshot_.wlan_supported || !snapshot_.wlan_enabled || !snapshot_.wlan_connected) {
        if (text_secondary != nullptr) {
            if (auto el = ctx.brushes->CreateTextLayout(
                    TrZhEn(L"未连接到 WLAN", L"Not connected to Wi-Fi"),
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
        (std::max)(10.5f, base_font - 1.5f),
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

    // Top Summary Card: SSID + Security Subtitle
    {
        const RectF card_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), kDetailsHeaderCardHeightDip);
        cursor_y += kDetailsHeaderCardHeightDip + kRowGapDip;

        if (card_rc.bottom >= vp.top - 2.0f && card_rc.top <= vp.bottom + 2.0f) {
            const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
                D2D1::RectF(card_rc.left, card_rc.top, card_rc.right, card_rc.bottom), 6.0f, 6.0f);
            if (auto* surf_br = mod_brush(ThemeBrushRole::BgSurface, 0.75f)) {
                ctx.dc->FillRoundedRectangle(card_rr, surf_br);
            }
            if (accent_brush != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(card_rc.left + 3.5f, card_rc.top + 18.0f, card_rc.left + 6.5f, card_rc.top + 38.0f),
                        1.5f, 1.5f),
                    accent_brush);
            }

            const RectF icon_rc = RectF::FromXYWH(card_rc.left + 12.0f, card_rc.top + 12.0f, 28.0f, 32.0f);
            if (ID2D1SolidColorBrush* icon_br = accent_brush != nullptr ? accent_brush : text_primary) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::ResolveWifiSignalGlyph(snapshot_.wlan_signal_quality),
                    icon_rc,
                    icon_br,
                    18.0f);
            }

            const float text_x = card_rc.left + 46.0f;
            const float text_w = (std::max)(60.0f, card_rc.right - 12.0f - text_x);
            const std::wstring& ssid = !snapshot_.wifi_connection_details.ssid.empty()
                ? snapshot_.wifi_connection_details.ssid
                : snapshot_.wlan_ssid;
            if (text_primary != nullptr) {
                auto name_l = list_title_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(ssid, list_title_fmt, text_w, 22.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(ssid, TextFormatRole::Body, text_w, 22.0f, true);
                if (name_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, card_rc.top + 7.0f), name_l.Get(), text_primary);
                }
            }

            const std::wstring_view sec_sub = !snapshot_.wifi_connection_details.security_text.empty()
                ? std::wstring_view(snapshot_.wifi_connection_details.security_text)
                : (snapshot_.wlan_has_internet
                       ? TrZhEn(L"已连接", L"Connected")
                       : TrZhEn(L"无 Internet", L"No internet"));
            if (text_secondary != nullptr) {
                auto sub_l = list_sub_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(sec_sub, list_sub_fmt, text_w, 18.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(sec_sub, TextFormatRole::Caption, text_w, 18.0f, true);
                if (sub_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, card_rc.top + 31.0f), sub_l.Get(), text_secondary);
                }
            }
        }
    }

    // Interactive Settings Row A: Network Profile (Public / Private / Domain)
    {
        const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), kDetailSettingRowHeightDip);
        cursor_y += kDetailSettingRowHeightDip + kRowGapDip;

        if (row_rc.bottom >= vp.top - 2.0f && row_rc.top <= vp.bottom + 2.0f) {
            const D2D1_ROUNDED_RECT row_rr = D2D1::RoundedRect(
                D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom), 6.0f, 6.0f);
            if (auto* surf_br = mod_brush(ThemeBrushRole::BgSurface, 0.52f)) {
                ctx.dc->FillRoundedRectangle(row_rr, surf_br);
            }

            const bool can_toggle = !d.adapter_guid.empty() &&
                (d.network_category == WifiNetworkCategory::Public ||
                 d.network_category == WifiNetworkCategory::Private);
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            const float pill_w = is_en ? 120.0f : 108.0f;
            const float pill_h = 28.0f;
            const RectF pill_rc = RectF::FromXYWH(
                row_rc.right - 10.0f - pill_w,
                row_rc.top + (kDetailSettingRowHeightDip - pill_h) * 0.5f,
                pill_w,
                pill_h);

            const float text_x = row_rc.left + 12.0f;
            const float text_right = can_toggle ? (pill_rc.left - 8.0f) : (row_rc.right - 12.0f);
            const float text_w = (std::max)(60.0f, text_right - text_x);

            if (text_primary != nullptr) {
                if (auto title_l = ctx.brushes->GetOrCreateTextLayout(
                        TrZhEn(L"网络配置文件", L"Network profile"),
                        TextFormatRole::Body,
                        text_w,
                        20.0f,
                        true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 7.0f), title_l.Get(), text_primary);
                }
            }

            if (text_secondary != nullptr) {
                const std::wstring_view cat_sub = ResolveNetworkCategoryLabel(d.network_category);
                auto sub_l = list_sub_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(cat_sub, list_sub_fmt, text_w, 18.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(cat_sub, TextFormatRole::Caption, text_w, 18.0f, true);
                if (sub_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 29.0f), sub_l.Get(), text_secondary);
                }
            }

            if (can_toggle) {
                const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                    D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom), 6.0f, 6.0f);
                if (auto* pill_bg = mod_brush(ThemeBrushRole::BgSurface, 0.85f)) {
                    ctx.dc->FillRoundedRectangle(pill_rr, pill_bg);
                }
                if (detail_category_pressed_) {
                    if (auto* pr_br = mod_brush(ThemeBrushRole::PressedOverlay)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, pr_br);
                    }
                } else if (detail_category_hovered_) {
                    if (auto* hv_br = mod_brush(ThemeBrushRole::HoverOverlay)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, hv_br);
                    }
                }
                if (auto* pill_bd = mod_brush(ThemeBrushRole::BorderSubtle)) {
                    ctx.dc->DrawRoundedRectangle(pill_rr, pill_bd, 1.0f);
                }
                if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::DetailCategory) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, pill_rc, 6.0f, op);
                }

                const RectF shield_rc = RectF::FromXYWH(
                    pill_rc.left + 8.0f,
                    pill_rc.top + (pill_rc.Height() - 16.0f) * 0.5f,
                    14.0f,
                    16.0f);
                if (text_secondary != nullptr) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc, FluentIconGlyph::ShieldAdmin, shield_rc, text_secondary, 12.0f);
                }

                const std::wstring_view action_lbl = (d.network_category == WifiNetworkCategory::Public)
                    ? TrZhEn(L"切换为专用", L"Set Private")
                    : TrZhEn(L"切换为公用", L"Set Public");
                if (text_primary != nullptr) {
                    const float lbl_x = shield_rc.right + 3.0f;
                    const float lbl_w = (std::max)(40.0f, pill_rc.right - 6.0f - lbl_x);
                    if (auto lbl_l = ctx.brushes->CreateTextLayout(
                            action_lbl, TextFormatRole::Caption, lbl_w, pill_rc.Height(), true)) {
                        lbl_l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(D2D1::Point2F(lbl_x, pill_rc.top), lbl_l.Get(), text_primary);
                    }
                }
            }
        }
    }

    // Interactive Settings Row B: Metered Connection
    {
        const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
        const RectF row_rc = RectF::FromXYWH(vp.left, cursor_y, vp.Width(), kDetailSettingRowHeightDip);
        cursor_y += kDetailSettingRowHeightDip;

        if (row_rc.bottom >= vp.top - 2.0f && row_rc.top <= vp.bottom + 2.0f) {
            const bool can_toggle = !d.profile_name.empty();
            ColorRgba surf_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgSurface);
            surf_col.a *= (op * 0.52f);
            ctx.brushes->FillRoundedRectZeroCurve(
                ctx.dc,
                ctx.scale_factor,
                D2D1::RectF(row_rc.left, row_rc.top, row_rc.right, row_rc.bottom),
                6.0f,
                surf_col);

            const float sw_w = qs_style::kSwitchWidthDip;
            const float sw_h = qs_style::kSwitchHeightDip;
            const RectF sw_rc = RectF::FromXYWH(
                row_rc.right - 10.0f - sw_w,
                row_rc.top + (kDetailSettingRowHeightDip - sw_h) * 0.5f,
                sw_w,
                sw_h);
            const RectF shield_rc = RectF::FromXYWH(
                sw_rc.left - 18.0f,
                row_rc.top + (kDetailSettingRowHeightDip - 16.0f) * 0.5f,
                14.0f,
                16.0f);

            const float text_x = row_rc.left + 12.0f;
            const float text_right = can_toggle ? (shield_rc.left - 8.0f) : (row_rc.right - 12.0f);
            const float text_w = (std::max)(60.0f, text_right - text_x);

            if (text_primary != nullptr) {
                if (auto title_l = ctx.brushes->GetOrCreateTextLayout(
                        TrZhEn(L"按流量计费", L"Metered connection"),
                        TextFormatRole::Body,
                        text_w,
                        20.0f,
                        true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 7.0f), title_l.Get(), text_primary);
                }
            }

            if (text_secondary != nullptr) {
                const std::wstring_view met_sub = TrZhEn(L"帮助减少后台数据流量", L"Limit background data");
                auto sub_l = list_sub_fmt != nullptr
                    ? ctx.brushes->GetOrCreateTextLayout(met_sub, list_sub_fmt, text_w, 18.0f, true)
                    : ctx.brushes->GetOrCreateTextLayout(met_sub, TextFormatRole::Caption, text_w, 18.0f, true);
                if (sub_l) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, row_rc.top + 29.0f), sub_l.Get(), text_secondary);
                }
            }

            if (can_toggle) {
                if (text_secondary != nullptr) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc, FluentIconGlyph::ShieldAdmin, shield_rc, text_secondary, 12.0f);
                }
                const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
                qs_style::DrawToggleSwitch(
                    ctx.dc, ctx.brushes, sw_rc, d.is_metered, true,
                    is_dark_theme, detail_metered_hovered_, detail_metered_pressed_, op);
                if (IsKbFocusRingVisible() && kb_focus_kind_ == KbFocusKind::DetailMetered) {
                    qs_style::DrawKeyboardFocusRing(
                        ctx.dc, ctx.brushes, sw_rc.Inflate(3.0f, 3.0f), sw_rc.Height() * 0.5f + 3.0f, op);
                }
            }
        }
    }

    const auto rows = BuildConnectionDetailRows();
    if (rows.empty()) {
        if (text_secondary != nullptr) {
            if (auto el = ctx.brushes->CreateTextLayout(
                    TrZhEn(L"正在获取网络属性...", L"Loading network properties..."),
                    TextFormatRole::Caption, vp.Width(), 28.0f, true)) {
                el->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(D2D1::Point2F(vp.left, cursor_y + 16.0f), el.Get(), text_secondary);
            }
        }
        ctx.dc->PopAxisAlignedClip();
        return;
    }

    // Subtle 1px horizontal divider separating interactive settings from read-only info rows
    {
        const float sep_y = LayoutEngine::SnapDipToPixel(cursor_y + kDetailSettingsSeparatorHeightDip * 0.5f, ctx.dpi);
        if (sep_y >= vp.top - 2.0f && sep_y <= vp.bottom + 2.0f) {
            if (auto* sep_br = mod_brush(ThemeBrushRole::BorderSubtle)) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(vp.left + 8.0f, sep_y),
                    D2D1::Point2F(vp.right - 8.0f, sep_y),
                    sep_br,
                    1.0f);
            }
        }
        cursor_y += kDetailSettingsSeparatorHeightDip;
    }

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
        const bool is_copied = (feedback_active && copied_detail_index_.has_value() && *copied_detail_index_ == i);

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

    ctx.dc->PopAxisAlignedClip();
}

RectF WifiSubView::GetScrollbarTrackRectLocal() const noexcept {
    const RectF vp = GetListViewportRectLocal();
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        GetLocalBounds().Width(), vp.top + 2.0f, vp.bottom - 2.0f);
}

CursorType WifiSubView::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (view_mode_ == ViewMode::NetworkList &&
        snapshot_.wlan_supported &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(local_pos_dip)) {
        return CursorType::Hand;
    }
    const RectF vp = GetListViewportRectLocal();
    if (const auto met_sw = GetDetailMeteredSwitchRectLocal();
        met_sw.has_value() && vp.Contains(local_pos_dip) &&
        qs_style::ExpandToggleHitRect(*met_sw).Contains(local_pos_dip)) {
        return CursorType::Hand;
    }
    return Widget::GetCursorAt(local_pos_dip);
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
            smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
            ArrangeInlineControls();
            Invalidate();
        }
        event.handled = true;
        return;
    }

    const bool sb_hov_changed =
        scrollbar_.UpdateHover(GetMaxScrollY() > 1.0f, sb_track, event.local_pos_dip);
    const bool sw_hov = (view_mode_ == ViewMode::NetworkList) &&
        snapshot_.wlan_supported &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(event.local_pos_dip);

    const auto cb_rc = GetActiveAutoConnectCheckboxRectLocal();
    const bool cb_hov = !scrollbar_.hovered &&
        cb_rc.has_value() && vp.Contains(event.local_pos_dip) && cb_rc->Contains(event.local_pos_dip);

    const auto pill_rc = GetActiveHiddenSecurityPillRectLocal();
    const bool pill_hov = !scrollbar_.hovered &&
        pill_rc.has_value() && vp.Contains(event.local_pos_dip) && pill_rc->Contains(event.local_pos_dip);

    const auto cat_rc = GetDetailCategoryButtonRectLocal();
    const bool cat_hov = !scrollbar_.hovered &&
        cat_rc.has_value() && vp.Contains(event.local_pos_dip) && cat_rc->Contains(event.local_pos_dip);

    const auto met_sw = GetDetailMeteredSwitchRectLocal();
    const bool met_hov = !scrollbar_.hovered && !cat_hov &&
        met_sw.has_value() && vp.Contains(event.local_pos_dip) &&
        qs_style::ExpandToggleHitRect(*met_sw).Contains(event.local_pos_dip);

    std::optional<size_t> row_hit;
    if (!scrollbar_.hovered && !cb_hov && !pill_hov && !cat_hov && !met_hov) {
        if (view_mode_ == ViewMode::NetworkList) {
            row_hit = HitTestNetworkRow(event.local_pos_dip);
            if (row_hit.has_value()) {
                const bool is_hidden = (*row_hit == snapshot_.wifi_networks.size());
                const bool is_expanded = is_hidden
                    ? hidden_row_selected_
                    : (!hidden_row_selected_ && *row_hit < snapshot_.wifi_networks.size() &&
                       snapshot_.wifi_networks[*row_hit].ssid == selected_ssid_);
                if (is_expanded) {
                    const RectF row_rc = GetNetworkRowRectLocal(*row_hit);
                    if (event.local_pos_dip.y > row_rc.top + kCollapsedRowHeightDip) {
                        row_hit.reset();
                    }
                }
            }
        } else if (view_mode_ == ViewMode::KnownNetworks) {
            row_hit = HitTestKnownProfileRow(event.local_pos_dip);
            if (row_hit.has_value() && *row_hit < snapshot_.saved_wifi_profiles.size()) {
                const auto& entry = snapshot_.saved_wifi_profiles[*row_hit];
                if (!selected_known_profile_.empty() && entry.profile_name == selected_known_profile_) {
                    const RectF row_rc = GetKnownProfileRowRectLocal(*row_hit);
                    if (event.local_pos_dip.y > row_rc.top + kCollapsedRowHeightDip) {
                        row_hit.reset();
                    }
                }
            }
        } else if (view_mode_ == ViewMode::ConnectionDetails) {
            row_hit = HitTestDetailRow(event.local_pos_dip);
        }
    }

    if (sb_hov_changed ||
        sw_hov != switch_hovered_ ||
        cb_hov != auto_connect_hovered_ ||
        pill_hov != security_pill_hovered_ ||
        cat_hov != detail_category_hovered_ ||
        met_hov != detail_metered_hovered_ ||
        row_hit != hovered_index_) {
        switch_hovered_ = sw_hov;
        auto_connect_hovered_ = cb_hov;
        security_pill_hovered_ = pill_hov;
        detail_category_hovered_ = cat_hov;
        detail_metered_hovered_ = met_hov;
        hovered_index_ = row_hit;
        Invalidate();
    }
}

void WifiSubView::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (scrollbar_.hovered || switch_hovered_ || switch_pressed_ ||
        auto_connect_hovered_ || auto_connect_pressed_ ||
        security_pill_hovered_ || security_pill_pressed_ ||
        detail_category_hovered_ || detail_category_pressed_ ||
        detail_metered_hovered_ || detail_metered_pressed_ ||
        hovered_index_.has_value() || pressed_index_.has_value() || right_pressed_index_.has_value()) {
        scrollbar_.hovered = false;
        switch_hovered_ = false;
        switch_pressed_ = false;
        auto_connect_hovered_ = false;
        auto_connect_pressed_ = false;
        security_pill_hovered_ = false;
        security_pill_pressed_ = false;
        detail_category_hovered_ = false;
        detail_category_pressed_ = false;
        detail_metered_hovered_ = false;
        detail_metered_pressed_ = false;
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
        if (view_mode_ == ViewMode::NetworkList) {
            const auto hit = HitTestNetworkRow(event.local_pos_dip);
            if (hit.has_value() && *hit < snapshot_.wifi_networks.size()) {
                const WifiNetworkEntry& entry = snapshot_.wifi_networks[*hit];
                if (entry.is_connected || entry.has_saved_profile) {
                    right_pressed_index_ = hit;
                    CaptureMouse();
                    event.handled = true;
                }
            }
        } else if (view_mode_ == ViewMode::KnownNetworks) {
            const auto hit = HitTestKnownProfileRow(event.local_pos_dip);
            if (hit.has_value() && *hit < snapshot_.saved_wifi_profiles.size()) {
                if (!snapshot_.saved_wifi_profiles[*hit].is_group_policy) {
                    right_pressed_index_ = hit;
                    CaptureMouse();
                    event.handled = true;
                }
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
            smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
            pressed_index_.reset();
            CaptureMouse();
            ArrangeInlineControls();
            Invalidate();
            event.handled = true;
            return;
        }
    }

    if (view_mode_ == ViewMode::NetworkList &&
        snapshot_.wlan_supported &&
        qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(event.local_pos_dip)) {
        switch_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    const RectF vp = GetListViewportRectLocal();

    if (const auto pill_rc = GetActiveHiddenSecurityPillRectLocal();
        pill_rc.has_value() && vp.Contains(event.local_pos_dip) && pill_rc->Contains(event.local_pos_dip)) {
        pressed_index_.reset();
        security_pill_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    if (const auto cb_rc = GetActiveAutoConnectCheckboxRectLocal();
        cb_rc.has_value() && vp.Contains(event.local_pos_dip) && cb_rc->Contains(event.local_pos_dip)) {
        pressed_index_.reset();
        auto_connect_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    if (const auto cat_rc = GetDetailCategoryButtonRectLocal();
        cat_rc.has_value() && vp.Contains(event.local_pos_dip) && cat_rc->Contains(event.local_pos_dip)) {
        pressed_index_.reset();
        detail_category_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    if (const auto met_sw = GetDetailMeteredSwitchRectLocal();
        met_sw.has_value() && vp.Contains(event.local_pos_dip) &&
        qs_style::ExpandToggleHitRect(*met_sw).Contains(event.local_pos_dip)) {
        pressed_index_.reset();
        detail_metered_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    if (view_mode_ == ViewMode::NetworkList) {
        const auto hit = HitTestNetworkRow(event.local_pos_dip);
        if (hit.has_value() && *hit < GetNetworkListRowCount()) {
            const bool is_hidden = (*hit == snapshot_.wifi_networks.size());
            const bool is_expanded = is_hidden
                ? hidden_row_selected_
                : (!hidden_row_selected_ && snapshot_.wifi_networks[*hit].ssid == selected_ssid_);
            if (is_expanded) {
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
    } else if (view_mode_ == ViewMode::KnownNetworks) {
        const auto hit = HitTestKnownProfileRow(event.local_pos_dip);
        if (hit.has_value() && *hit < snapshot_.saved_wifi_profiles.size()) {
            const auto& entry = snapshot_.saved_wifi_profiles[*hit];
            if (!selected_known_profile_.empty() && entry.profile_name == selected_known_profile_) {
                const RectF row_rc = GetKnownProfileRowRectLocal(*hit);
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
    } else if (view_mode_ == ViewMode::ConnectionDetails) {
        const auto hit = HitTestDetailRow(event.local_pos_dip);
        if (hit.has_value()) {
            pressed_index_ = hit;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
    }
}

void WifiSubView::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Right) {
        if (right_pressed_index_.has_value()) {
            const size_t idx = *right_pressed_index_;
            right_pressed_index_.reset();
            ReleaseMouseCapture();

            if (view_mode_ == ViewMode::NetworkList) {
                const auto released = HitTestNetworkRow(event.local_pos_dip);
                if (released.has_value() && *released == idx && idx < snapshot_.wifi_networks.size()) {
                    const WifiNetworkEntry& entry = snapshot_.wifi_networks[idx];
                    if (entry.is_connected || entry.has_saved_profile) {
                        const std::wstring target = !entry.profile_name.empty() ? entry.profile_name : entry.ssid;
                        ShowNetworkContextMenu(target, entry.is_connected);
                    }
                }
            } else if (view_mode_ == ViewMode::KnownNetworks) {
                const auto released = HitTestKnownProfileRow(event.local_pos_dip);
                if (released.has_value() && *released == idx && idx < snapshot_.saved_wifi_profiles.size()) {
                    const auto& entry = snapshot_.saved_wifi_profiles[idx];
                    if (!entry.is_group_policy) {
                        ShowNetworkContextMenu(entry.profile_name, false);
                    }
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
        if (view_mode_ == ViewMode::NetworkList &&
            snapshot_.wlan_supported &&
            qs_style::ExpandToggleHitRect(GetToggleSwitchRectLocal()).Contains(event.local_pos_dip) &&
            ctx_.radioService != nullptr) {
            ctx_.radioService->ToggleWlanAsync();
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (security_pill_pressed_) {
        security_pill_pressed_ = false;
        ReleaseMouseCapture();
        const auto pill_rc = GetActiveHiddenSecurityPillRectLocal();
        if (pill_rc.has_value() &&
            GetListViewportRectLocal().Contains(event.local_pos_dip) &&
            pill_rc->Contains(event.local_pos_dip)) {
            hidden_security_ = NextHiddenSecurity(hidden_security_);
            local_error_ssid_.clear();
            local_error_message_.clear();
            if (hidden_security_ == HiddenWifiSecurity::Open && password_edit_ && password_edit_->IsFocused()) {
                if (secondary_edit_ && secondary_edit_->IsVisible()) {
                    secondary_edit_->RequestFocus();
                } else {
                    RequestFocus();
                }
            }
            EnsureSelectedRowVisible();
            ArrangeInlineControls();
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
            if (view_mode_ == ViewMode::KnownNetworks) {
                auto it = std::find_if(
                    snapshot_.saved_wifi_profiles.begin(),
                    snapshot_.saved_wifi_profiles.end(),
                    [this](const SavedWifiProfileEntry& p) {
                        return p.profile_name == selected_known_profile_;
                    });
                if (it != snapshot_.saved_wifi_profiles.end() && !it->is_group_policy) {
                    it->is_auto_connect = !it->is_auto_connect;
                    if (ctx_.radioService != nullptr) {
                        ctx_.radioService->SetWifiProfileAutoConnectAsync(
                            it->profile_name, it->is_auto_connect);
                    }
                }
            } else {
                auto_connect_checked_ = !auto_connect_checked_;
            }
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (detail_category_pressed_) {
        detail_category_pressed_ = false;
        ReleaseMouseCapture();
        const auto cat_rc = GetDetailCategoryButtonRectLocal();
        if (cat_rc.has_value() &&
            GetListViewportRectLocal().Contains(event.local_pos_dip) &&
            cat_rc->Contains(event.local_pos_dip) &&
            ctx_.radioService != nullptr) {
            const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
            const WifiNetworkCategory target_cat = (d.network_category == WifiNetworkCategory::Public)
                ? WifiNetworkCategory::Private
                : WifiNetworkCategory::Public;
            ctx_.radioService->SetWifiNetworkCategoryAsync(d.adapter_guid, target_cat);
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (detail_metered_pressed_) {
        detail_metered_pressed_ = false;
        ReleaseMouseCapture();
        const auto met_sw = GetDetailMeteredSwitchRectLocal();
        if (met_sw.has_value() &&
            GetListViewportRectLocal().Contains(event.local_pos_dip) &&
            qs_style::ExpandToggleHitRect(*met_sw).Contains(event.local_pos_dip) &&
            ctx_.radioService != nullptr) {
            const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
            ctx_.radioService->SetWifiMeteredAsync(d.profile_name, !d.is_metered, d.adapter_guid);
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (pressed_index_.has_value()) {
        const size_t idx = *pressed_index_;
        pressed_index_.reset();
        ReleaseMouseCapture();

        if (view_mode_ == ViewMode::NetworkList) {
            const auto released = HitTestNetworkRow(event.local_pos_dip);
            if (released.has_value() && *released == idx && idx < GetNetworkListRowCount()) {
                if (idx == snapshot_.wifi_networks.size()) {
                    if (hidden_row_selected_) {
                        const RectF row_rc = GetNetworkRowRectLocal(idx);
                        if (event.local_pos_dip.y >= row_rc.top &&
                            event.local_pos_dip.y <= row_rc.top + kCollapsedRowHeightDip) {
                            CollapseSelection();
                        } else {
                            Invalidate();
                        }
                    } else {
                        selected_ssid_.clear();
                        hidden_row_selected_ = true;
                        hidden_connecting_ssid_.clear();
                        local_error_ssid_.clear();
                        local_error_message_.clear();
                        needs_password_input_ = false;
                        hide_auto_connect_for_selection_ = false;
                        was_selected_connecting_ = false;
                        auto_connect_checked_ = true;
                        if (secondary_edit_) {
                            secondary_edit_->SetText(L"", false);
                        }
                        if (password_edit_) {
                            password_edit_->SetText(L"", false);
                            password_edit_->SetPasswordMode(true);
                        }
                        EnsureSelectedRowVisible();
                        ArrangeInlineControls();
                        if (secondary_edit_ && secondary_edit_->IsVisible() && secondary_edit_->IsEnabled()) {
                            secondary_edit_->RequestFocus();
                        }
                        Invalidate();
                    }
                } else {
                    const WifiNetworkEntry& entry = snapshot_.wifi_networks[idx];
                    if (!hidden_row_selected_ && selected_ssid_ == entry.ssid) {
                        const RectF row_rc = GetNetworkRowRectLocal(idx);
                        if (event.local_pos_dip.y >= row_rc.top &&
                            event.local_pos_dip.y <= row_rc.top + kCollapsedRowHeightDip) {
                            CollapseSelection();
                        } else {
                            Invalidate();
                        }
                    } else {
                        hidden_row_selected_ = false;
                        hidden_connecting_ssid_.clear();
                        selected_ssid_ = entry.ssid;
                        local_error_ssid_.clear();
                        local_error_message_.clear();
                        needs_password_input_ = false;
                        needs_password_input_ = NeedsPasswordInputForEntry(entry);
                        hide_auto_connect_for_selection_ = false;
                        was_selected_connecting_ = (!snapshot_.wifi_connecting_ssid.empty() &&
                            snapshot_.wifi_connecting_ssid == entry.ssid);
                        auto_connect_checked_ = entry.has_saved_profile ? entry.is_auto_connect : true;
                        if (secondary_edit_) {
                            secondary_edit_->SetText(L"", false);
                        }
                        if (password_edit_) {
                            password_edit_->SetText(L"", false);
                            password_edit_->SetPasswordMode(true);
                        }
                        EnsureSelectedRowVisible();
                        ArrangeInlineControls();
                        if (NeedsEnterpriseCredentialsForEntry(entry) && secondary_edit_ &&
                            secondary_edit_->IsVisible() && secondary_edit_->IsEnabled()) {
                            secondary_edit_->RequestFocus();
                        } else if (needs_password_input_ && password_edit_ &&
                                   password_edit_->IsVisible() && password_edit_->IsEnabled()) {
                            password_edit_->RequestFocus();
                        }
                        Invalidate();
                    }
                }
            } else {
                Invalidate();
            }
        } else if (view_mode_ == ViewMode::KnownNetworks) {
            const auto released = HitTestKnownProfileRow(event.local_pos_dip);
            if (released.has_value() && *released == idx && idx < snapshot_.saved_wifi_profiles.size()) {
                const auto& entry = snapshot_.saved_wifi_profiles[idx];
                if (selected_known_profile_ == entry.profile_name) {
                    const RectF row_rc = GetKnownProfileRowRectLocal(idx);
                    if (event.local_pos_dip.y >= row_rc.top &&
                        event.local_pos_dip.y <= row_rc.top + kCollapsedRowHeightDip) {
                        CollapseSelection();
                    } else {
                        Invalidate();
                    }
                } else {
                    selected_known_profile_ = entry.profile_name;
                    EnsureSelectedRowVisible();
                    ArrangeInlineControls();
                    Invalidate();
                }
            } else {
                Invalidate();
            }
        } else if (view_mode_ == ViewMode::ConnectionDetails) {
            const auto released = HitTestDetailRow(event.local_pos_dip);
            const auto rows = BuildConnectionDetailRows();
            if (released.has_value() && *released == idx && idx < rows.size()) {
                if (CopyTextToClipboard(rows[idx].value)) {
                    copied_detail_index_ = idx;
                    copied_all_ = false;
                    copied_until_tick_ms_ = ::GetTickCount64() + kCopiedFeedbackDurationMs;
                    UpdateModeChrome();
                    ScheduleCopiedFeedbackReset();
                }
            }
            Invalidate();
        }
        event.handled = true;
        return;
    }

    if (view_mode_ == ViewMode::NetworkList) {
        if (const auto hit = HitTestNetworkRow(event.local_pos_dip); hit.has_value()) {
            const bool is_expanded = (*hit == snapshot_.wifi_networks.size())
                ? hidden_row_selected_
                : (!hidden_row_selected_ && *hit < snapshot_.wifi_networks.size() &&
                   snapshot_.wifi_networks[*hit].ssid == selected_ssid_);
            if (is_expanded) {
                event.handled = true;
            }
        }
    } else if (view_mode_ == ViewMode::KnownNetworks) {
        if (const auto hit = HitTestKnownProfileRow(event.local_pos_dip);
            hit.has_value() && *hit < snapshot_.saved_wifi_profiles.size() &&
            snapshot_.saved_wifi_profiles[*hit].profile_name == selected_known_profile_) {
            event.handled = true;
        }
    }
}

void WifiSubView::OnMouseWheel(MouseEvent& event) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            20.0f, GetListViewportRectLocal().Height());
        smooth_scroll_.HandleWheel(
            this,
            scroll_offset_y_,
            max_scroll,
            event.wheel_delta,
            notch_dist,
            [this](float new_y) {
                if (std::abs(new_y - scroll_offset_y_) > 0.05f) {
                    scroll_offset_y_ = new_y;
                    ArrangeInlineControls();
                    Invalidate();
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }
}

void WifiSubView::OnMouseCaptureLost() {
    if (scrollbar_.dragging || switch_pressed_ || auto_connect_pressed_ || security_pill_pressed_ ||
        detail_category_pressed_ || detail_metered_pressed_ ||
        pressed_index_.has_value() || right_pressed_index_.has_value()) {
        scrollbar_.dragging = false;
        switch_pressed_ = false;
        auto_connect_pressed_ = false;
        security_pill_pressed_ = false;
        detail_category_pressed_ = false;
        detail_metered_pressed_ = false;
        pressed_index_.reset();
        right_pressed_index_.reset();
        Invalidate();
    }
}

void WifiSubView::OnFocusGained() {
    EnsureValidKbFocus();
    Invalidate();
}

void WifiSubView::OnFocusLost() {
    Invalidate();
}

bool WifiSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

void WifiSubView::ScrollRectIntoView(const RectF& rc) {
    const RectF vp = GetListViewportRectLocal();
    if (rc.bottom > vp.bottom) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ + (rc.bottom - vp.bottom), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
        ArrangeInlineControls();
    } else if (rc.top < vp.top) {
        scroll_offset_y_ = std::clamp(scroll_offset_y_ - (vp.top - rc.top), 0.0f, GetMaxScrollY());
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
        ArrangeInlineControls();
    }
}

void WifiSubView::ScrollNetworkRowIntoView(size_t idx) {
    if (idx < GetNetworkListRowCount()) {
        ScrollRectIntoView(GetNetworkRowRectLocal(idx));
    }
}

void WifiSubView::ScrollKnownRowIntoView(size_t idx) {
    if (idx < snapshot_.saved_wifi_profiles.size()) {
        ScrollRectIntoView(GetKnownProfileRowRectLocal(idx));
    }
}

void WifiSubView::ScrollDetailRowIntoView(size_t idx) {
    const RectF vp = GetListViewportRectLocal();
    const float row_top =
        vp.top + GetDetailRowsStartOffsetInContent() - scroll_offset_y_ +
        static_cast<float>(idx) * (kDetailRowHeightDip + kDetailRowGapDip);
    ScrollRectIntoView(RectF::FromXYWH(vp.left, row_top, vp.Width(), kDetailRowHeightDip));
}

void WifiSubView::EnsureValidKbFocus() noexcept {
    if (view_mode_ == ViewMode::ConnectionDetails) {
        const auto rows = BuildConnectionDetailRows();
        if (kb_focus_kind_ == KbFocusKind::DetailCategory && GetDetailCategoryButtonRectLocal().has_value()) {
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::DetailMetered && GetDetailMeteredRowRectLocal().has_value()) {
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::DetailRow && !rows.empty()) {
            if (kb_focus_index_ >= rows.size()) {
                kb_focus_index_ = rows.size() - 1;
            }
            return;
        }
        if (GetDetailCategoryButtonRectLocal().has_value()) {
            kb_focus_kind_ = KbFocusKind::DetailCategory;
        } else if (GetDetailMeteredRowRectLocal().has_value()) {
            kb_focus_kind_ = KbFocusKind::DetailMetered;
        } else if (!rows.empty()) {
            kb_focus_kind_ = KbFocusKind::DetailRow;
            kb_focus_index_ = 0;
        } else {
            kb_focus_kind_ = KbFocusKind::None;
        }
        return;
    }

    if (view_mode_ == ViewMode::KnownNetworks) {
        const size_t count = snapshot_.saved_wifi_profiles.size();
        if (kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox && GetActiveAutoConnectCheckboxRectLocal().has_value()) {
            return;
        }
        if (count == 0) {
            kb_focus_kind_ = KbFocusKind::None;
            kb_focus_index_ = 0;
            return;
        }
        kb_focus_kind_ = KbFocusKind::KnownRow;
        if (kb_focus_index_ >= count) {
            kb_focus_index_ = count - 1;
        }
        return;
    }

    // NetworkList
    if (kb_focus_kind_ == KbFocusKind::HeaderToggle && snapshot_.wlan_supported) {
        return;
    }
    if (kb_focus_kind_ == KbFocusKind::HiddenSecurityPill && GetActiveHiddenSecurityPillRectLocal().has_value()) {
        return;
    }
    if (kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox && GetActiveAutoConnectCheckboxRectLocal().has_value()) {
        return;
    }
    const size_t count = HasHiddenNetworkRow() ? GetNetworkListRowCount() : 0;
    if (kb_focus_kind_ == KbFocusKind::NetworkRow && count > 0) {
        if (kb_focus_index_ >= count) {
            kb_focus_index_ = count - 1;
        }
        return;
    }
    if (count > 0) {
        kb_focus_kind_ = KbFocusKind::NetworkRow;
        kb_focus_index_ = 0;
    } else if (snapshot_.wlan_supported) {
        kb_focus_kind_ = KbFocusKind::HeaderToggle;
    } else {
        kb_focus_kind_ = KbFocusKind::None;
    }
}

void WifiSubView::FocusCustomTarget(KbFocusKind kind, size_t idx, bool from_kb) {
    kb_focus_kind_ = kind;
    kb_focus_index_ = idx;
    EnsureValidKbFocus();
    RequestFocus(from_kb);
    switch (kb_focus_kind_) {
        case KbFocusKind::NetworkRow:
            ScrollNetworkRowIntoView(kb_focus_index_);
            break;
        case KbFocusKind::HiddenSecurityPill:
            if (auto rc = GetActiveHiddenSecurityPillRectLocal()) ScrollRectIntoView(*rc);
            break;
        case KbFocusKind::AutoConnectCheckbox:
            if (auto rc = GetActiveAutoConnectCheckboxRectLocal()) ScrollRectIntoView(*rc);
            break;
        case KbFocusKind::KnownRow:
            ScrollKnownRowIntoView(kb_focus_index_);
            break;
        case KbFocusKind::DetailCategory:
            if (auto rc = GetDetailCategoryButtonRectLocal()) ScrollRectIntoView(*rc);
            break;
        case KbFocusKind::DetailMetered:
            if (auto rc = GetDetailMeteredRowRectLocal()) ScrollRectIntoView(*rc);
            break;
        case KbFocusKind::DetailRow:
            ScrollDetailRowIntoView(kb_focus_index_);
            break;
        default:
            break;
    }
    Invalidate();
}

void WifiSubView::OnKeyDown(KeyEvent& event) {
    auto is_usable = [](const auto& w) -> bool {
        return w && w->IsVisible() && w->IsEnabled();
    };
    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const bool focus_in_edit =
        (cur_focus != nullptr &&
         (cur_focus == secondary_edit_.get() || cur_focus == password_edit_.get()));

    if (event.virtual_key == VK_TAB) {
        struct Stop {
            Widget* widget{nullptr};
            KbFocusKind kind{KbFocusKind::None};
            size_t idx{0};
        };
        std::vector<Stop> stops;
        if (view_mode_ == ViewMode::ConnectionDetails) {
            if (is_usable(back_btn_)) stops.push_back({back_btn_.get()});
            if (is_usable(copy_all_btn_)) stops.push_back({copy_all_btn_.get()});
            if (GetDetailCategoryButtonRectLocal().has_value()) {
                stops.push_back({nullptr, KbFocusKind::DetailCategory, 0});
            }
            if (GetDetailMeteredRowRectLocal().has_value()) {
                stops.push_back({nullptr, KbFocusKind::DetailMetered, 0});
            }
            const auto rows = BuildConnectionDetailRows();
            if (!rows.empty()) {
                const size_t idx = (kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ < rows.size())
                    ? kb_focus_index_ : 0;
                stops.push_back({nullptr, KbFocusKind::DetailRow, idx});
            }
        } else if (view_mode_ == ViewMode::KnownNetworks) {
            if (is_usable(back_btn_)) stops.push_back({back_btn_.get()});
            const size_t count = snapshot_.saved_wifi_profiles.size();
            if (count > 0) {
                const size_t idx = (kb_focus_kind_ == KbFocusKind::KnownRow && kb_focus_index_ < count)
                    ? kb_focus_index_ : 0;
                stops.push_back({nullptr, KbFocusKind::KnownRow, idx});
                if (GetActiveAutoConnectCheckboxRectLocal().has_value()) {
                    bool gp = false;
                    for (const auto& p : snapshot_.saved_wifi_profiles) {
                        if (p.profile_name == selected_known_profile_) {
                            gp = p.is_group_policy;
                            break;
                        }
                    }
                    if (!gp) {
                        stops.push_back({nullptr, KbFocusKind::AutoConnectCheckbox, idx});
                    }
                }
                if (is_usable(primary_action_btn_)) stops.push_back({primary_action_btn_.get()});
            }
        } else {
            if (is_usable(back_btn_)) stops.push_back({back_btn_.get()});
            if (snapshot_.wlan_supported) stops.push_back({nullptr, KbFocusKind::HeaderToggle, 0});
            if (is_usable(refresh_btn_)) stops.push_back({refresh_btn_.get()});
            const size_t count = HasHiddenNetworkRow() ? GetNetworkListRowCount() : 0;
            if (count > 0) {
                const size_t idx = (kb_focus_kind_ == KbFocusKind::NetworkRow && kb_focus_index_ < count)
                    ? kb_focus_index_ : 0;
                stops.push_back({nullptr, KbFocusKind::NetworkRow, idx});
                if (GetActiveHiddenSecurityPillRectLocal().has_value()) {
                    stops.push_back({nullptr, KbFocusKind::HiddenSecurityPill, idx});
                }
                if (is_usable(secondary_edit_)) stops.push_back({secondary_edit_.get()});
                if (is_usable(password_edit_)) stops.push_back({password_edit_.get()});
                if (GetActiveAutoConnectCheckboxRectLocal().has_value()) {
                    const bool hidden_conn = hidden_row_selected_ && !hidden_connecting_ssid_.empty() &&
                        snapshot_.wifi_connecting_ssid == hidden_connecting_ssid_;
                    if (!hidden_conn) {
                        stops.push_back({nullptr, KbFocusKind::AutoConnectCheckbox, idx});
                    }
                }
                if (is_usable(primary_action_btn_)) stops.push_back({primary_action_btn_.get()});
                if (is_usable(cancel_btn_)) stops.push_back({cancel_btn_.get()});
                if (is_usable(portal_btn_)) stops.push_back({portal_btn_.get()});
                if (is_usable(details_btn_)) stops.push_back({details_btn_.get()});
            }
            if (is_usable(known_networks_btn_)) stops.push_back({known_networks_btn_.get()});
            if (is_usable(more_settings_btn_)) stops.push_back({more_settings_btn_.get()});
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
                dst.widget->RequestFocus(true);
            } else {
                FocusCustomTarget(dst.kind, dst.idx, true);
            }
        }
        event.handled = true;
        return;
    }

    // Never steal arrow/backspace/space/enter from active text inputs!
    if (focus_in_edit) {
        if (event.virtual_key == VK_ESCAPE) {
            CollapseSelection();
            FocusCustomTarget(KbFocusKind::NetworkRow, kb_focus_index_, true);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (view_mode_ == ViewMode::KnownNetworks) {
            if (!selected_known_profile_.empty()) {
                CollapseSelection();
                FocusCustomTarget(KbFocusKind::KnownRow, kb_focus_index_, true);
                event.handled = true;
                return;
            }
            SwitchViewMode(ViewMode::NetworkList, true);
            event.handled = true;
            return;
        }
        if (view_mode_ != ViewMode::NetworkList) {
            SwitchViewMode(ViewMode::NetworkList, true);
            event.handled = true;
            return;
        }
        if (!selected_ssid_.empty() || hidden_row_selected_) {
            CollapseSelection();
            FocusCustomTarget(KbFocusKind::NetworkRow, kb_focus_index_, true);
            event.handled = true;
            return;
        }
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    if (view_mode_ == ViewMode::ConnectionDetails) {
        const auto rows = BuildConnectionDetailRows();
        const bool has_cat = GetDetailCategoryButtonRectLocal().has_value();
        const bool has_met = GetDetailMeteredRowRectLocal().has_value();

        if (cur_focus == back_btn_.get() || cur_focus == copy_all_btn_.get()) {
            if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
                if (cur_focus == back_btn_.get() && is_usable(copy_all_btn_)) {
                    copy_all_btn_->RequestFocus(true);
                } else if (cur_focus == copy_all_btn_.get() && is_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_DOWN) {
                if (has_cat) FocusCustomTarget(KbFocusKind::DetailCategory, 0, true);
                else if (has_met) FocusCustomTarget(KbFocusKind::DetailMetered, 0, true);
                else if (!rows.empty()) FocusCustomTarget(KbFocusKind::DetailRow, 0, true);
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_UP) {
                event.handled = true;
            }
            return;
        }

        EnsureValidKbFocus();
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
            if (event.virtual_key == VK_HOME) {
                if (has_cat) FocusCustomTarget(KbFocusKind::DetailCategory, 0, true);
                else if (has_met) FocusCustomTarget(KbFocusKind::DetailMetered, 0, true);
                else if (!rows.empty()) FocusCustomTarget(KbFocusKind::DetailRow, 0, true);
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_END) {
                if (!rows.empty()) FocusCustomTarget(KbFocusKind::DetailRow, rows.size() - 1, true);
                else if (has_met) FocusCustomTarget(KbFocusKind::DetailMetered, 0, true);
                else if (has_cat) FocusCustomTarget(KbFocusKind::DetailCategory, 0, true);
                event.handled = true;
                return;
            }
            if (kb_focus_kind_ == KbFocusKind::DetailCategory) {
                if (event.virtual_key == VK_UP && is_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                } else if (event.virtual_key == VK_DOWN) {
                    if (has_met) FocusCustomTarget(KbFocusKind::DetailMetered, 0, true);
                    else if (!rows.empty()) FocusCustomTarget(KbFocusKind::DetailRow, 0, true);
                }
            } else if (kb_focus_kind_ == KbFocusKind::DetailMetered) {
                if (event.virtual_key == VK_UP) {
                    if (has_cat) FocusCustomTarget(KbFocusKind::DetailCategory, 0, true);
                    else if (is_usable(back_btn_)) back_btn_->RequestFocus(true);
                } else if (event.virtual_key == VK_DOWN && !rows.empty()) {
                    FocusCustomTarget(KbFocusKind::DetailRow, 0, true);
                }
            } else if (kb_focus_kind_ == KbFocusKind::DetailRow && !rows.empty()) {
                if (event.virtual_key == VK_UP) {
                    if (kb_focus_index_ > 0) {
                        FocusCustomTarget(KbFocusKind::DetailRow, kb_focus_index_ - 1, true);
                    } else if (has_met) {
                        FocusCustomTarget(KbFocusKind::DetailMetered, 0, true);
                    } else if (has_cat) {
                        FocusCustomTarget(KbFocusKind::DetailCategory, 0, true);
                    } else if (is_usable(back_btn_)) {
                        back_btn_->RequestFocus(true);
                    }
                } else if (kb_focus_index_ + 1 < rows.size()) {
                    FocusCustomTarget(KbFocusKind::DetailRow, kb_focus_index_ + 1, true);
                }
            }
            event.handled = true;
            return;
        }

        if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
            if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
            if (kb_focus_kind_ == KbFocusKind::DetailCategory && has_cat && ctx_.radioService != nullptr) {
                const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
                const WifiNetworkCategory target_cat = (d.network_category == WifiNetworkCategory::Public)
                    ? WifiNetworkCategory::Private
                    : WifiNetworkCategory::Public;
                ctx_.radioService->SetWifiNetworkCategoryAsync(d.adapter_guid, target_cat);
            } else if (kb_focus_kind_ == KbFocusKind::DetailMetered && has_met && ctx_.radioService != nullptr) {
                const WifiConnectionDetails& d = snapshot_.wifi_connection_details;
                ctx_.radioService->SetWifiMeteredAsync(d.profile_name, !d.is_metered, d.adapter_guid);
            } else if (kb_focus_kind_ == KbFocusKind::DetailRow && kb_focus_index_ < rows.size()) {
                if (CopyTextToClipboard(rows[kb_focus_index_].value)) {
                    copied_detail_index_ = kb_focus_index_;
                    copied_all_ = false;
                    ScheduleCopiedFeedbackReset();
                }
            }
            Invalidate();
            event.handled = true;
        }
        return;
    }

    if (view_mode_ == ViewMode::KnownNetworks) {
        const size_t count = snapshot_.saved_wifi_profiles.size();
        if (cur_focus == back_btn_.get()) {
            if (event.virtual_key == VK_DOWN && count > 0) {
                FocusCustomTarget(KbFocusKind::KnownRow, 0, true);
                event.handled = true;
            } else if (event.virtual_key == VK_UP || event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
                event.handled = true;
            }
            return;
        }
        if (cur_focus == primary_action_btn_.get()) {
            if (event.virtual_key == VK_UP && count > 0) {
                FocusCustomTarget(KbFocusKind::KnownRow, (std::min)(kb_focus_index_, count - 1), true);
                event.handled = true;
            } else if (event.virtual_key == VK_DOWN && kb_focus_index_ + 1 < count) {
                FocusCustomTarget(KbFocusKind::KnownRow, kb_focus_index_ + 1, true);
                event.handled = true;
            }
            return;
        }
        if (count == 0) {
            return;
        }
        EnsureValidKbFocus();
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
            event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT) {
            const bool was_row =
                (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
                 kb_focus_kind_ == KbFocusKind::KnownRow);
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
                if (!was_row && kb_focus_kind_ != KbFocusKind::AutoConnectCheckbox) {
                    next = count - 1;
                } else if (kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox) {
                    next = (std::min)(kb_focus_index_, count - 1);
                } else if (kb_focus_index_ == 0) {
                    if (is_usable(back_btn_)) back_btn_->RequestFocus(true);
                    event.handled = true;
                    return;
                } else {
                    next = kb_focus_index_ - 1;
                }
            } else {
                if (!was_row && kb_focus_kind_ != KbFocusKind::AutoConnectCheckbox) {
                    next = 0;
                } else {
                    next = (std::min)(count - 1, kb_focus_index_ + 1);
                }
            }
            FocusCustomTarget(KbFocusKind::KnownRow, next, true);
            event.handled = true;
            return;
        }
        const bool shift_held = HasKeyModifier(event.modifiers, KeyModifiers::Shift);
        if ((event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift_held)) &&
            cur_focus == this && kb_focus_index_ < count) {
            if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
            const auto& entry = snapshot_.saved_wifi_profiles[kb_focus_index_];
            if (!entry.is_group_policy) {
                ShowNetworkContextMenu(entry.profile_name, false);
            }
            event.handled = true;
            return;
        }
        if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
            if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
            if (kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox) {
                auto it = std::find_if(
                    snapshot_.saved_wifi_profiles.begin(),
                    snapshot_.saved_wifi_profiles.end(),
                    [this](const SavedWifiProfileEntry& p) {
                        return p.profile_name == selected_known_profile_;
                    });
                if (it != snapshot_.saved_wifi_profiles.end() && !it->is_group_policy) {
                    it->is_auto_connect = !it->is_auto_connect;
                    if (ctx_.radioService != nullptr) {
                        ctx_.radioService->SetWifiProfileAutoConnectAsync(it->profile_name, it->is_auto_connect);
                    }
                    Invalidate();
                }
            } else if (kb_focus_index_ < count) {
                const auto& entry = snapshot_.saved_wifi_profiles[kb_focus_index_];
                if (selected_known_profile_ == entry.profile_name) {
                    CollapseSelection();
                } else {
                    selected_known_profile_ = entry.profile_name;
                    EnsureSelectedRowVisible();
                    ArrangeInlineControls();
                    if (is_usable(primary_action_btn_)) {
                        primary_action_btn_->RequestFocus(true);
                    }
                    Invalidate();
                }
            }
            event.handled = true;
        }
        return;
    }

    // NetworkList mode
    const size_t count = HasHiddenNetworkRow() ? GetNetworkListRowCount() : 0;
    const bool focus_on_header_btn = (cur_focus == back_btn_.get() || cur_focus == refresh_btn_.get());
    const bool focus_on_footer_btn = (cur_focus == known_networks_btn_.get() || cur_focus == more_settings_btn_.get());
    const bool focus_on_inline_btn =
        (cur_focus == primary_action_btn_.get() || cur_focus == cancel_btn_.get() ||
         cur_focus == portal_btn_.get() || cur_focus == details_btn_.get());

    if (focus_on_header_btn || focus_on_footer_btn) {
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            const bool go_right = (event.virtual_key == VK_RIGHT);
            if (focus_on_header_btn) {
                if (cur_focus == back_btn_.get() && go_right) {
                    if (snapshot_.wlan_supported) {
                        FocusCustomTarget(KbFocusKind::HeaderToggle, 0, true);
                    } else if (is_usable(refresh_btn_)) {
                        refresh_btn_->RequestFocus(true);
                    }
                } else if (cur_focus == refresh_btn_.get() && !go_right) {
                    if (snapshot_.wlan_supported) {
                        FocusCustomTarget(KbFocusKind::HeaderToggle, 0, true);
                    } else if (is_usable(back_btn_)) {
                        back_btn_->RequestFocus(true);
                    }
                }
            } else {
                if (cur_focus == known_networks_btn_.get() && go_right && is_usable(more_settings_btn_)) {
                    more_settings_btn_->RequestFocus(true);
                } else if (cur_focus == more_settings_btn_.get() && !go_right && is_usable(known_networks_btn_)) {
                    known_networks_btn_->RequestFocus(true);
                }
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN && focus_on_header_btn) {
            if (count > 0) {
                FocusCustomTarget(KbFocusKind::NetworkRow, 0, true);
            } else if (is_usable(known_networks_btn_)) {
                known_networks_btn_->RequestFocus(true);
            } else if (is_usable(more_settings_btn_)) {
                more_settings_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP && focus_on_footer_btn) {
            if (count > 0) {
                FocusCustomTarget(KbFocusKind::NetworkRow, count - 1, true);
            } else if (snapshot_.wlan_supported) {
                FocusCustomTarget(KbFocusKind::HeaderToggle, 0, true);
            } else if (is_usable(back_btn_)) {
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

    if (focus_on_inline_btn) {
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            std::vector<Widget*> inline_btns;
            if (is_usable(primary_action_btn_)) inline_btns.push_back(primary_action_btn_.get());
            if (is_usable(cancel_btn_)) inline_btns.push_back(cancel_btn_.get());
            if (is_usable(portal_btn_)) inline_btns.push_back(portal_btn_.get());
            if (is_usable(details_btn_)) inline_btns.push_back(details_btn_.get());
            for (size_t i = 0; i < inline_btns.size(); ++i) {
                if (inline_btns[i] == cur_focus) {
                    if (event.virtual_key == VK_RIGHT && i + 1 < inline_btns.size()) {
                        inline_btns[i + 1]->RequestFocus(true);
                    } else if (event.virtual_key == VK_LEFT && i > 0) {
                        inline_btns[i - 1]->RequestFocus(true);
                    }
                    break;
                }
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP && count > 0) {
            FocusCustomTarget(KbFocusKind::NetworkRow, (std::min)(kb_focus_index_, count - 1), true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN) {
            if (kb_focus_index_ + 1 < count) {
                FocusCustomTarget(KbFocusKind::NetworkRow, kb_focus_index_ + 1, true);
            } else if (is_usable(known_networks_btn_)) {
                known_networks_btn_->RequestFocus(true);
            } else if (is_usable(more_settings_btn_)) {
                more_settings_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        return;
    }

    EnsureValidKbFocus();
    if (kb_focus_kind_ == KbFocusKind::HeaderToggle) {
        if (event.virtual_key == VK_LEFT && is_usable(back_btn_)) {
            back_btn_->RequestFocus(true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RIGHT && is_usable(refresh_btn_)) {
            refresh_btn_->RequestFocus(true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN) {
            if (count > 0) {
                FocusCustomTarget(KbFocusKind::NetworkRow, 0, true);
            } else if (is_usable(known_networks_btn_)) {
                known_networks_btn_->RequestFocus(true);
            } else if (is_usable(more_settings_btn_)) {
                more_settings_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
            if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
            if (snapshot_.wlan_supported && ctx_.radioService != nullptr) {
                ctx_.radioService->ToggleWlanAsync();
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

    if (count == 0) {
        return;
    }

    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
        event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT) {
        const bool was_row =
            (cur_focus == this && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
             kb_focus_kind_ == KbFocusKind::NetworkRow);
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
            if (kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox ||
                kb_focus_kind_ == KbFocusKind::HiddenSecurityPill) {
                next = (std::min)(kb_focus_index_, count - 1);
            } else if (!was_row) {
                next = count - 1;
            } else if (kb_focus_index_ == 0) {
                if (snapshot_.wlan_supported) {
                    FocusCustomTarget(KbFocusKind::HeaderToggle, 0, true);
                } else if (is_usable(back_btn_)) {
                    back_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            } else {
                next = kb_focus_index_ - 1;
            }
        } else {
            if (!was_row && kb_focus_kind_ == KbFocusKind::NetworkRow) {
                next = 0;
            } else if (kb_focus_index_ + 1 >= count) {
                if (is_usable(known_networks_btn_)) {
                    known_networks_btn_->RequestFocus(true);
                } else if (is_usable(more_settings_btn_)) {
                    more_settings_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            } else {
                next = kb_focus_index_ + 1;
            }
        }
        FocusCustomTarget(KbFocusKind::NetworkRow, next, true);
        event.handled = true;
        return;
    }

    const bool shift_held = HasKeyModifier(event.modifiers, KeyModifiers::Shift);
    if ((event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift_held)) &&
        cur_focus == this && kb_focus_kind_ == KbFocusKind::NetworkRow &&
        kb_focus_index_ < snapshot_.wifi_networks.size()) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        const WifiNetworkEntry& entry = snapshot_.wifi_networks[kb_focus_index_];
        if (entry.is_connected || entry.has_saved_profile) {
            const std::wstring target = !entry.profile_name.empty() ? entry.profile_name : entry.ssid;
            ShowNetworkContextMenu(target, entry.is_connected);
        }
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && cur_focus == this) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        if (kb_focus_kind_ == KbFocusKind::HiddenSecurityPill) {
            hidden_security_ = NextHiddenSecurity(hidden_security_);
            local_error_ssid_.clear();
            local_error_message_.clear();
            EnsureSelectedRowVisible();
            ArrangeInlineControls();
            Invalidate();
            event.handled = true;
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::AutoConnectCheckbox) {
            auto_connect_checked_ = !auto_connect_checked_;
            Invalidate();
            event.handled = true;
            return;
        }
        if (kb_focus_kind_ == KbFocusKind::NetworkRow && kb_focus_index_ < count) {
            const size_t idx = kb_focus_index_;
            if (idx == snapshot_.wifi_networks.size()) {
                if (hidden_row_selected_) {
                    SubmitHiddenNetworkConnect();
                } else {
                    selected_ssid_.clear();
                    hidden_row_selected_ = true;
                    hidden_connecting_ssid_.clear();
                    local_error_ssid_.clear();
                    local_error_message_.clear();
                    needs_password_input_ = false;
                    hide_auto_connect_for_selection_ = false;
                    was_selected_connecting_ = false;
                    auto_connect_checked_ = true;
                    if (secondary_edit_) {
                        secondary_edit_->SetText(L"", false);
                    }
                    if (password_edit_) {
                        password_edit_->SetText(L"", false);
                        password_edit_->SetPasswordMode(true);
                    }
                    EnsureSelectedRowVisible();
                    ArrangeInlineControls();
                    if (is_usable(secondary_edit_)) {
                        secondary_edit_->RequestFocus(true);
                    }
                    Invalidate();
                }
            } else {
                const WifiNetworkEntry& entry = snapshot_.wifi_networks[idx];
                if (!hidden_row_selected_ && selected_ssid_ == entry.ssid) {
                    SubmitConnectForSelected();
                } else {
                    hidden_row_selected_ = false;
                    hidden_connecting_ssid_.clear();
                    selected_ssid_ = entry.ssid;
                    local_error_ssid_.clear();
                    local_error_message_.clear();
                    needs_password_input_ = NeedsPasswordInputForEntry(entry);
                    hide_auto_connect_for_selection_ = false;
                    was_selected_connecting_ = (!snapshot_.wifi_connecting_ssid.empty() &&
                        snapshot_.wifi_connecting_ssid == entry.ssid);
                    auto_connect_checked_ = entry.has_saved_profile ? entry.is_auto_connect : true;
                    if (secondary_edit_) {
                        secondary_edit_->SetText(L"", false);
                    }
                    if (password_edit_) {
                        password_edit_->SetText(L"", false);
                        password_edit_->SetPasswordMode(true);
                    }
                    EnsureSelectedRowVisible();
                    ArrangeInlineControls();
                    if (NeedsEnterpriseCredentialsForEntry(entry) && is_usable(secondary_edit_)) {
                        secondary_edit_->RequestFocus(true);
                    } else if (needs_password_input_ && is_usable(password_edit_)) {
                        password_edit_->RequestFocus(true);
                    } else if (is_usable(primary_action_btn_)) {
                        primary_action_btn_->RequestFocus(true);
                    }
                    Invalidate();
                }
            }
            event.handled = true;
        }
    }
}

} // namespace liteshell::modules
