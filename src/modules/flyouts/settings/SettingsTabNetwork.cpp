#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

std::wstring SettingsDialogWindow::SettingsRootWidget::ResolveActiveWifiConnectError() const {
    if (!owner_) return {};
    if (!owner_->wifi_connect_error_.empty()) {
        return owner_->wifi_connect_error_;
    }
    const auto& net = owner_->radio_snapshot_;
    if (net.wifi_status_is_error && !net.wifi_status_message.empty() &&
        !owner_->wifi_connect_ssid_.empty() && net.wifi_error_ssid == owner_->wifi_connect_ssid_) {
        return net.wifi_status_message;
    }
    return {};
}

SettingsDialogWindow::SettingsRootWidget::WifiConnectCardMetrics SettingsDialogWindow::SettingsRootWidget::ComputeWifiConnectCardMetrics() const {
    WifiConnectCardMetrics m{};
    const auto mode = owner_ ? owner_->wifi_connect_mode_ : SettingsDialogWindow::WifiConnectMode::None;
    const bool has_err = !ResolveActiveWifiConnectError().empty();
    float y = 10.0f;
    if (mode == SettingsDialogWindow::WifiConnectMode::Hidden ||
        mode == SettingsDialogWindow::WifiConnectMode::Enterprise) {
        m.has_primary = true;
        m.primary_label_y = y;
        m.primary_edit_y = y + 20.0f;
        y += 58.0f;
    }
    if (mode == SettingsDialogWindow::WifiConnectMode::Hidden) {
        m.has_security_pills = true;
        m.sec_label_y = y;
        m.sec_pills_y = y + 20.0f;
        y += 56.0f;
    }
    const bool need_pwd =
        (mode == SettingsDialogWindow::WifiConnectMode::Password) ||
        (mode == SettingsDialogWindow::WifiConnectMode::Enterprise) ||
        (mode == SettingsDialogWindow::WifiConnectMode::Hidden &&
         owner_ != nullptr &&
         owner_->wifi_hidden_security_ != os::HiddenWifiSecurity::Open);
    if (need_pwd) {
        m.has_password = true;
        m.pwd_label_y = y;
        m.pwd_edit_y = y + 20.0f;
        y += 58.0f;
    }
    if (has_err) {
        m.error_y = y;
        y += 22.0f;
    }
    m.action_y = y + 4.0f;
    m.total_h = m.action_y + 28.0f + 12.0f;
    return m;
}

void SettingsDialogWindow::SettingsRootWidget::InitWifiConnectInputs() {
    wifi_connect_host_ = std::make_shared<ui::Widget>();
    wifi_connect_host_->SetId("flyouts.settings_wifi_connect_host");
    wifi_connect_host_->SetClipToBounds(true);
    wifi_connect_host_->SetHitTestVisible(false);
    wifi_connect_host_->SetVisible(false);

    wifi_primary_edit_ = std::make_shared<ui::InlineEditBox>();
    wifi_primary_edit_->SetId("flyouts.settings_wifi_primary");
    wifi_primary_edit_->SetMaxLength(64);
    wifi_primary_edit_->SetTextFormatRole(core::TextFormatRole::Body);
    wifi_primary_edit_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    wifi_primary_edit_->SetShowClearButton(true);
    wifi_primary_edit_->SetPasswordMode(false);
    wifi_primary_edit_->SetCancelOnFocusLost(false);
    wifi_primary_edit_->SetCommitOnFocusLost(false);
    wifi_primary_edit_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
        if (owner_ != nullptr && !owner_->wifi_connect_error_.empty()) {
            owner_->wifi_connect_error_.clear();
            RebuildRows();
        }
    });
    wifi_primary_edit_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        CommitWifiConnect();
    });
    wifi_primary_edit_->SetOnCancel([this](ui::InlineEditBox*) {
        ExitWifiConnectMode();
    });
    wifi_connect_host_->AddChild(wifi_primary_edit_);

    wifi_password_edit_ = std::make_shared<ui::InlineEditBox>();
    wifi_password_edit_->SetId("flyouts.settings_wifi_password");
    wifi_password_edit_->SetMaxLength(64);
    wifi_password_edit_->SetTextFormatRole(core::TextFormatRole::Body);
    wifi_password_edit_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    wifi_password_edit_->SetShowClearButton(false);
    wifi_password_edit_->SetShowPasswordRevealButton(true);
    wifi_password_edit_->SetPasswordMode(true);
    wifi_password_edit_->SetCancelOnFocusLost(false);
    wifi_password_edit_->SetCommitOnFocusLost(false);
    wifi_password_edit_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
        if (owner_ != nullptr && !owner_->wifi_connect_error_.empty()) {
            owner_->wifi_connect_error_.clear();
            RebuildRows();
        }
    });
    wifi_password_edit_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        CommitWifiConnect();
    });
    wifi_password_edit_->SetOnCancel([this](ui::InlineEditBox*) {
        ExitWifiConnectMode();
    });
    wifi_connect_host_->AddChild(wifi_password_edit_);

    AddChild(wifi_connect_host_);
}

void SettingsDialogWindow::SettingsRootWidget::EnterWifiPasswordConnectMode(const std::wstring& ssid, uint32_t auth_algo) {
    if (!owner_ || ssid.empty()) return;
    if (owner_->hotspot_editing_) {
        ExitHotspotEditMode(false);
    }
    if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None && !owner_->net_edit_busy_) {
        ExitNetIpDnsEditMode(false);
    }
    if (owner_->vpn_adding_ && !owner_->vpn_create_busy_) {
        ExitVpnAddMode(false);
    }
    owner_->wifi_networks_expanded_ = true;
    owner_->wifi_connect_mode_ = SettingsDialogWindow::WifiConnectMode::Password;
    owner_->wifi_connect_ssid_ = ssid;
    owner_->wifi_connect_auth_algo_ = auth_algo;
    owner_->wifi_connect_auto_ = true;
    owner_->wifi_connect_error_.clear();

    if (wifi_primary_edit_) {
        wifi_primary_edit_->CancelActiveImeComposition();
        wifi_primary_edit_->SetText(L"", false);
    }
    if (wifi_password_edit_) {
        wifi_password_edit_->CancelActiveImeComposition();
        wifi_password_edit_->SetPasswordMode(true);
        wifi_password_edit_->SetText(L"", false);
    }
    RebuildRows();
    if (wifi_password_edit_ && wifi_connect_host_ && wifi_connect_host_->IsVisible()) {
        wifi_password_edit_->RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::EnterWifiEnterpriseConnectMode(const std::wstring& ssid) {
    if (!owner_ || ssid.empty()) return;
    if (owner_->hotspot_editing_) {
        ExitHotspotEditMode(false);
    }
    if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None && !owner_->net_edit_busy_) {
        ExitNetIpDnsEditMode(false);
    }
    if (owner_->vpn_adding_ && !owner_->vpn_create_busy_) {
        ExitVpnAddMode(false);
    }
    owner_->wifi_networks_expanded_ = true;
    owner_->wifi_connect_mode_ = SettingsDialogWindow::WifiConnectMode::Enterprise;
    owner_->wifi_connect_ssid_ = ssid;
    owner_->wifi_connect_auth_algo_ = 0;
    owner_->wifi_connect_auto_ = true;
    owner_->wifi_connect_error_.clear();

    if (wifi_primary_edit_) {
        wifi_primary_edit_->CancelActiveImeComposition();
        wifi_primary_edit_->SetMaxLength(128);
        wifi_primary_edit_->SetText(L"", false);
    }
    if (wifi_password_edit_) {
        wifi_password_edit_->CancelActiveImeComposition();
        wifi_password_edit_->SetPasswordMode(true);
        wifi_password_edit_->SetText(L"", false);
    }
    RebuildRows();
    if (wifi_primary_edit_ && wifi_connect_host_ && wifi_connect_host_->IsVisible()) {
        wifi_primary_edit_->RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::EnterWifiHiddenConnectMode() {
    if (!owner_) return;
    if (owner_->hotspot_editing_) {
        ExitHotspotEditMode(false);
    }
    if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None && !owner_->net_edit_busy_) {
        ExitNetIpDnsEditMode(false);
    }
    if (owner_->vpn_adding_ && !owner_->vpn_create_busy_) {
        ExitVpnAddMode(false);
    }
    owner_->wifi_networks_expanded_ = true;
    owner_->wifi_connect_mode_ = SettingsDialogWindow::WifiConnectMode::Hidden;
    owner_->wifi_connect_ssid_.clear();
    owner_->wifi_connect_auth_algo_ = 0;
    owner_->wifi_connect_auto_ = true;
    owner_->wifi_hidden_security_ = os::HiddenWifiSecurity::Wpa2Personal;
    owner_->wifi_connect_error_.clear();

    if (wifi_primary_edit_) {
        wifi_primary_edit_->CancelActiveImeComposition();
        wifi_primary_edit_->SetMaxLength(32);
        wifi_primary_edit_->SetText(L"", false);
    }
    if (wifi_password_edit_) {
        wifi_password_edit_->CancelActiveImeComposition();
        wifi_password_edit_->SetPasswordMode(true);
        wifi_password_edit_->SetText(L"", false);
    }
    RebuildRows();
    if (wifi_primary_edit_ && wifi_connect_host_ && wifi_connect_host_->IsVisible()) {
        wifi_primary_edit_->RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::ExitWifiConnectMode(bool rebuild_and_focus) {
    if (wifi_primary_edit_) wifi_primary_edit_->CancelActiveImeComposition();
    if (wifi_password_edit_) wifi_password_edit_->CancelActiveImeComposition();
    if (!owner_) return;
    const bool was_active = (owner_->wifi_connect_mode_ != SettingsDialogWindow::WifiConnectMode::None);
    owner_->wifi_connect_mode_ = SettingsDialogWindow::WifiConnectMode::None;
    owner_->wifi_connect_ssid_.clear();
    owner_->wifi_connect_error_.clear();
    if (wifi_connect_host_) {
        wifi_connect_host_->SetVisible(false);
    }
    if (was_active && rebuild_and_focus) {
        RebuildRows();
        RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::CommitWifiConnect() {
    if (!owner_ || owner_->ctx_.radioService == nullptr) return;
    const auto mode = owner_->wifi_connect_mode_;
    if (mode == SettingsDialogWindow::WifiConnectMode::None) return;

    const auto& net = owner_->radio_snapshot_;
    if (!owner_->wifi_connect_ssid_.empty() &&
        net.wifi_connecting_ssid == owner_->wifi_connect_ssid_) {
        return;
    }

    if (mode == SettingsDialogWindow::WifiConnectMode::Hidden) {
        const std::wstring ssid = wifi_primary_edit_ ? wifi_primary_edit_->GetText() : std::wstring{};
        if (ssid.empty()) {
            owner_->wifi_connect_error_ = std::wstring(TrZhEn(
                L"请输入网络名称 (SSID)", L"Please enter the network name (SSID)"));
            RebuildRows();
            if (wifi_primary_edit_ && wifi_primary_edit_->IsVisible()) {
                wifi_primary_edit_->RequestFocus();
            }
            return;
        }
        if (!ValidateHotspotSsidUtf8(ssid)) {
            owner_->wifi_connect_error_ = std::wstring(TrZhEn(
                L"网络名称需为 1-32 字节（中文约 10 字内）",
                L"Name must be 1\u201332 UTF-8 bytes"));
            RebuildRows();
            if (wifi_primary_edit_ && wifi_primary_edit_->IsVisible()) {
                wifi_primary_edit_->RequestFocus();
            }
            return;
        }
        std::optional<std::wstring> pw_opt;
        if (owner_->wifi_hidden_security_ != os::HiddenWifiSecurity::Open) {
            const std::wstring pw = wifi_password_edit_ ? wifi_password_edit_->GetText() : std::wstring{};
            if (pw.empty()) {
                owner_->wifi_connect_error_ = std::wstring(TrZhEn(
                    L"请输入网络安全密钥", L"Please enter the security key"));
                RebuildRows();
                if (wifi_password_edit_ && wifi_password_edit_->IsVisible()) {
                    wifi_password_edit_->RequestFocus();
                }
                return;
            }
            if (pw.size() < 8) {
                owner_->wifi_connect_error_ = std::wstring(TrZhEn(
                    L"密码长度至少为 8 个字符", L"Password must be at least 8 characters"));
                RebuildRows();
                if (wifi_password_edit_ && wifi_password_edit_->IsVisible()) {
                    wifi_password_edit_->RequestFocus();
                }
                return;
            }
            pw_opt = pw;
        }
        if (wifi_primary_edit_) wifi_primary_edit_->CancelActiveImeComposition();
        if (wifi_password_edit_) wifi_password_edit_->CancelActiveImeComposition();
        owner_->wifi_connect_error_.clear();
        owner_->wifi_connect_ssid_ = ssid;
        owner_->ctx_.radioService->ConnectHiddenWifiNetworkAsync(
            ssid, std::move(pw_opt), owner_->wifi_hidden_security_, owner_->wifi_connect_auto_);
        RebuildRows();
        return;
    }

    if (mode == SettingsDialogWindow::WifiConnectMode::Enterprise) {
        const std::wstring username = wifi_primary_edit_ ? wifi_primary_edit_->GetText() : std::wstring{};
        const std::wstring pw = wifi_password_edit_ ? wifi_password_edit_->GetText() : std::wstring{};
        if (username.empty()) {
            owner_->wifi_connect_error_ = std::wstring(TrZhEn(
                L"请输入用户名", L"Please enter your username"));
            RebuildRows();
            if (wifi_primary_edit_ && wifi_primary_edit_->IsVisible()) {
                wifi_primary_edit_->RequestFocus();
            }
            return;
        }
        if (pw.empty()) {
            owner_->wifi_connect_error_ = std::wstring(TrZhEn(
                L"请输入密码", L"Please enter your password"));
            RebuildRows();
            if (wifi_password_edit_ && wifi_password_edit_->IsVisible()) {
                wifi_password_edit_->RequestFocus();
            }
            return;
        }
        if (wifi_primary_edit_) wifi_primary_edit_->CancelActiveImeComposition();
        if (wifi_password_edit_) wifi_password_edit_->CancelActiveImeComposition();
        owner_->wifi_connect_error_.clear();
        owner_->ctx_.radioService->ConnectEnterpriseWifiNetworkAsync(
            owner_->wifi_connect_ssid_, username, pw, owner_->wifi_connect_auto_);
        RebuildRows();
        return;
    }

    // WifiConnectMode::Password
    const std::wstring pw = wifi_password_edit_ ? wifi_password_edit_->GetText() : std::wstring{};
    if (pw.empty()) {
        owner_->wifi_connect_error_ = std::wstring(TrZhEn(
            L"请输入网络安全密钥", L"Please enter the security key"));
        RebuildRows();
        if (wifi_password_edit_ && wifi_password_edit_->IsVisible()) {
            wifi_password_edit_->RequestFocus();
        }
        return;
    }
    if (owner_->wifi_connect_auth_algo_ != 1u && owner_->wifi_connect_auth_algo_ != 2u && pw.size() < 8) {
        owner_->wifi_connect_error_ = std::wstring(TrZhEn(
            L"密码长度至少为 8 个字符", L"Password must be at least 8 characters"));
        RebuildRows();
        if (wifi_password_edit_ && wifi_password_edit_->IsVisible()) {
            wifi_password_edit_->RequestFocus();
        }
        return;
    }
    if (wifi_password_edit_) wifi_password_edit_->CancelActiveImeComposition();
    owner_->wifi_connect_error_.clear();
    owner_->ctx_.radioService->ConnectWifiNetworkAsync(
        owner_->wifi_connect_ssid_, pw, owner_->wifi_connect_auto_);
    RebuildRows();
}

void SettingsDialogWindow::SettingsRootWidget::ArrangeWifiConnectInputs() {
    if (!wifi_connect_host_) return;
    if (!owner_ ||
        owner_->mode_ != DialogMode::FullSettings ||
        owner_->active_tab_ != NavTab::Network ||
        owner_->active_modal_ != OverlayModalKind::None ||
        owner_->wifi_connect_mode_ == SettingsDialogWindow::WifiConnectMode::None) {
        wifi_connect_host_->SetVisible(false);
        return;
    }

    const SettingRow* card_row = nullptr;
    for (const auto& row : rows_) {
        if (row.kind == RowKind::WifiConnectCard) {
            card_row = &row;
            break;
        }
    }
    if (card_row == nullptr) {
        wifi_connect_host_->SetVisible(false);
        return;
    }

    const RectF vp = GetContentViewportRect();
    if (vp.IsEmpty()) {
        wifi_connect_host_->SetVisible(false);
        return;
    }

    wifi_connect_host_->SetBounds(vp);
    wifi_connect_host_->SetVisible(true);

    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const float inner_left = card_left + 60.0f;
    const float inner_right = card_right - 16.0f;
    const float inner_w = (std::max)(120.0f, inner_right - inner_left);
    const float row_y_vp = card_row->top_dip - scroll_y_dip_;
    const WifiConnectCardMetrics m = ComputeWifiConnectCardMetrics();

    if (wifi_primary_edit_) {
        if (m.has_primary) {
            wifi_primary_edit_->SetPlaceholderText(
                (owner_->wifi_connect_mode_ == SettingsDialogWindow::WifiConnectMode::Hidden)
                    ? TrZhEnC(L"输入网络名称 (SSID)", L"Enter network name (SSID)")
                    : TrZhEnC(L"输入用户名", L"Enter username"));
            wifi_primary_edit_->SetVisible(true);
            wifi_primary_edit_->SetBounds(RectF::FromXYWH(
                inner_left, row_y_vp + m.primary_edit_y, inner_w, 30.0f));
        } else {
            wifi_primary_edit_->SetVisible(false);
        }
    }
    if (wifi_password_edit_) {
        if (m.has_password) {
            wifi_password_edit_->SetPlaceholderText(
                (owner_->wifi_connect_mode_ == SettingsDialogWindow::WifiConnectMode::Enterprise)
                    ? TrZhEnC(L"输入密码", L"Enter password")
                    : TrZhEnC(L"输入网络安全密钥", L"Enter security key"));
            wifi_password_edit_->SetVisible(true);
            wifi_password_edit_->SetBounds(RectF::FromXYWH(
                inner_left, row_y_vp + m.pwd_edit_y, inner_w, 30.0f));
        } else {
            wifi_password_edit_->SetVisible(false);
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::InitHotspotEditInputs() {
    hotspot_edit_host_ = std::make_shared<ui::Widget>();
    hotspot_edit_host_->SetId("flyouts.settings_hotspot_edit_host");
    hotspot_edit_host_->SetClipToBounds(true);
    hotspot_edit_host_->SetHitTestVisible(false);
    hotspot_edit_host_->SetVisible(false);

    hotspot_ssid_edit_ = std::make_shared<ui::InlineEditBox>();
    hotspot_ssid_edit_->SetId("flyouts.settings_hotspot_ssid");
    hotspot_ssid_edit_->SetMaxLength(32);
    hotspot_ssid_edit_->SetTextFormatRole(core::TextFormatRole::Body);
    hotspot_ssid_edit_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    hotspot_ssid_edit_->SetShowClearButton(true);
    hotspot_ssid_edit_->SetPasswordMode(false);
    hotspot_ssid_edit_->SetCancelOnFocusLost(false);
    hotspot_ssid_edit_->SetCommitOnFocusLost(false);
    hotspot_ssid_edit_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
        if (owner_ != nullptr && !owner_->hotspot_validation_error_.empty()) {
            owner_->hotspot_validation_error_.clear();
            RebuildRows();
        }
    });
    hotspot_ssid_edit_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        CommitHotspotEdit();
    });
    hotspot_ssid_edit_->SetOnCancel([this](ui::InlineEditBox*) {
        ExitHotspotEditMode();
    });
    hotspot_edit_host_->AddChild(hotspot_ssid_edit_);

    hotspot_pwd_edit_ = std::make_shared<ui::InlineEditBox>();
    hotspot_pwd_edit_->SetId("flyouts.settings_hotspot_pwd");
    hotspot_pwd_edit_->SetMaxLength(64);
    hotspot_pwd_edit_->SetTextFormatRole(core::TextFormatRole::Body);
    hotspot_pwd_edit_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    hotspot_pwd_edit_->SetShowClearButton(false);
    hotspot_pwd_edit_->SetShowPasswordRevealButton(true);
    hotspot_pwd_edit_->SetPasswordMode(true);
    hotspot_pwd_edit_->SetCancelOnFocusLost(false);
    hotspot_pwd_edit_->SetCommitOnFocusLost(false);
    hotspot_pwd_edit_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
        if (owner_ != nullptr && !owner_->hotspot_validation_error_.empty()) {
            owner_->hotspot_validation_error_.clear();
            RebuildRows();
        }
    });
    hotspot_pwd_edit_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        CommitHotspotEdit();
    });
    hotspot_pwd_edit_->SetOnCancel([this](ui::InlineEditBox*) {
        ExitHotspotEditMode();
    });
    hotspot_edit_host_->AddChild(hotspot_pwd_edit_);

    AddChild(hotspot_edit_host_);
}

bool SettingsDialogWindow::SettingsRootWidget::ValidateHotspotSsidUtf8(std::wstring_view ssid) noexcept {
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

bool SettingsDialogWindow::SettingsRootWidget::ValidateHotspotWpa2Passphrase(std::wstring_view passphrase) noexcept {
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

std::vector<os::HotspotBand> SettingsDialogWindow::SettingsRootWidget::GetEditableHotspotBands(
    const os::RadioNetworkSnapshot& net,
    os::HotspotBand editing_band) {
    constexpr size_t kMaxBands = 4;
    std::vector<os::HotspotBand> bands;
    if (!net.hotspot_supported_bands.empty()) {
        for (os::HotspotBand b : net.hotspot_supported_bands) {
            if (std::find(bands.begin(), bands.end(), b) == bands.end() &&
                bands.size() < kMaxBands) {
                bands.push_back(b);
            }
        }
    } else {
        bands = {os::HotspotBand::Auto, os::HotspotBand::Band2_4GHz, os::HotspotBand::Band5GHz};
    }
    if (std::find(bands.begin(), bands.end(), editing_band) == bands.end()) {
        if (bands.size() < kMaxBands) {
            bands.push_back(editing_band);
        } else if (!bands.empty()) {
            bands.back() = editing_band;
        }
    }
    return bands;
}

std::wstring_view SettingsDialogWindow::SettingsRootWidget::FormatHotspotBandDisplay(os::HotspotBand band) noexcept {
    switch (band) {
        case os::HotspotBand::Band2_4GHz: return L"2.4 GHz";
        case os::HotspotBand::Band5GHz:   return L"5 GHz";
        case os::HotspotBand::Band6GHz:   return L"6 GHz";
        case os::HotspotBand::Auto:
        default:                          return TrZhEn(L"任何可用频段", L"Any available");
    }
}

std::wstring_view SettingsDialogWindow::SettingsRootWidget::FormatHotspotBandShort(os::HotspotBand band) noexcept {
    switch (band) {
        case os::HotspotBand::Band2_4GHz: return L"2.4 GHz";
        case os::HotspotBand::Band5GHz:   return L"5 GHz";
        case os::HotspotBand::Band6GHz:   return L"6 GHz";
        case os::HotspotBand::Auto:
        default:                          return TrZhEn(L"自动", L"Auto");
    }
}

void SettingsDialogWindow::SettingsRootWidget::EnterHotspotEditMode() {
    if (!owner_) return;
    const auto& net = owner_->radio_snapshot_;
    if (!net.hotspot_supported || net.hotspot_busy) return;
    if (owner_->wifi_connect_mode_ != SettingsDialogWindow::WifiConnectMode::None) {
        ExitWifiConnectMode(false);
    }
    if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None && !owner_->net_edit_busy_) {
        ExitNetIpDnsEditMode(false);
    }
    if (owner_->vpn_adding_ && !owner_->vpn_create_busy_) {
        ExitVpnAddMode(false);
    }
    owner_->hotspot_details_expanded_ = true;
    owner_->hotspot_editing_ = true;
    owner_->hotspot_editing_band_ = net.hotspot_band;
    owner_->hotspot_validation_error_.clear();

    if (hotspot_ssid_edit_) {
        hotspot_ssid_edit_->CancelActiveImeComposition();
        hotspot_ssid_edit_->SetPlaceholderText(TrZhEnC(L"请输入网络名称", L"1\u201332 UTF-8 bytes"));
        hotspot_ssid_edit_->SetText(net.hotspot_ssid, false);
    }
    if (hotspot_pwd_edit_) {
        hotspot_pwd_edit_->CancelActiveImeComposition();
        hotspot_pwd_edit_->SetPlaceholderText(TrZhEnC(L"请输入至少 8 位密码", L"8\u201363 ASCII characters"));
        hotspot_pwd_edit_->SetPasswordMode(!owner_->hotspot_show_password_);
        hotspot_pwd_edit_->SetText(net.hotspot_passphrase, false);
    }
    RebuildRows();
    if (hotspot_ssid_edit_ && hotspot_edit_host_ && hotspot_edit_host_->IsVisible()) {
        hotspot_ssid_edit_->RequestFocus();
        hotspot_ssid_edit_->SelectAll();
    }
}

void SettingsDialogWindow::SettingsRootWidget::ExitHotspotEditMode(bool rebuild_and_focus) {
    if (hotspot_ssid_edit_) hotspot_ssid_edit_->CancelActiveImeComposition();
    if (hotspot_pwd_edit_) hotspot_pwd_edit_->CancelActiveImeComposition();
    if (!owner_) return;
    const bool was_editing = owner_->hotspot_editing_;
    owner_->hotspot_editing_ = false;
    owner_->hotspot_validation_error_.clear();
    if (hotspot_edit_host_) {
        hotspot_edit_host_->SetVisible(false);
    }
    if (was_editing && rebuild_and_focus) {
        RebuildRows();
        RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::CommitHotspotEdit() {
    if (!owner_ || !owner_->hotspot_editing_ ||
        owner_->radio_snapshot_.hotspot_busy ||
        owner_->ctx_.radioService == nullptr) {
        return;
    }
    const std::wstring ssid = hotspot_ssid_edit_ ? hotspot_ssid_edit_->GetText() : std::wstring{};
    const std::wstring passphrase = hotspot_pwd_edit_ ? hotspot_pwd_edit_->GetText() : std::wstring{};

    if (!ValidateHotspotSsidUtf8(ssid)) {
        owner_->hotspot_validation_error_ = std::wstring(TrZhEn(
            L"网络名称需为 1-32 字节（中文约 10 字内）",
            L"Name must be 1\u201332 UTF-8 bytes"));
        RebuildRows();
        if (hotspot_ssid_edit_ && hotspot_edit_host_ && hotspot_edit_host_->IsVisible()) {
            hotspot_ssid_edit_->RequestFocus();
        }
        return;
    }
    if (!ValidateHotspotWpa2Passphrase(passphrase)) {
        owner_->hotspot_validation_error_ = std::wstring(TrZhEn(
            L"密码需为 8-63 个英文/符号/数字字符",
            L"Password must be 8\u201363 ASCII characters"));
        RebuildRows();
        if (hotspot_pwd_edit_ && hotspot_edit_host_ && hotspot_edit_host_->IsVisible()) {
            hotspot_pwd_edit_->RequestFocus();
        }
        return;
    }

    if (hotspot_ssid_edit_) hotspot_ssid_edit_->CancelActiveImeComposition();
    if (hotspot_pwd_edit_) hotspot_pwd_edit_->CancelActiveImeComposition();

    const os::HotspotBand target_band = owner_->hotspot_editing_band_;
    owner_->hotspot_editing_ = false;
    owner_->hotspot_validation_error_.clear();
    if (hotspot_edit_host_) {
        hotspot_edit_host_->SetVisible(false);
    }
    RebuildRows();

    owner_->ctx_.radioService->ConfigureHotspotAsync(ssid, passphrase, target_band);
    RequestFocus();
}

void SettingsDialogWindow::SettingsRootWidget::ArrangeHotspotEditInputs() {
    ArrangeWifiConnectInputs();
    ArrangeNetAdvEditInputs();
    ArrangeVpnAddInputs();
    if (!hotspot_edit_host_) return;
    if (!owner_ ||
        owner_->mode_ != DialogMode::FullSettings ||
        owner_->active_tab_ != NavTab::Network ||
        owner_->active_modal_ != OverlayModalKind::None ||
        !owner_->hotspot_editing_) {
        hotspot_edit_host_->SetVisible(false);
        return;
    }

    const SettingRow* edit_row = nullptr;
    for (const auto& row : rows_) {
        if (row.kind == RowKind::HotspotEditCard) {
            edit_row = &row;
            break;
        }
    }
    if (edit_row == nullptr) {
        hotspot_edit_host_->SetVisible(false);
        return;
    }

    const RectF vp = GetContentViewportRect();
    if (vp.IsEmpty()) {
        hotspot_edit_host_->SetVisible(false);
        return;
    }

    hotspot_edit_host_->SetBounds(vp);
    hotspot_edit_host_->SetVisible(true);

    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const float inner_left = card_left + 26.0f;
    const float inner_right = card_right - 16.0f;
    const float inner_w = (std::max)(120.0f, inner_right - inner_left);
    const float row_y_vp = edit_row->top_dip - scroll_y_dip_;

    if (hotspot_ssid_edit_) {
        hotspot_ssid_edit_->SetPlaceholderText(TrZhEnC(L"请输入网络名称", L"1\u201332 UTF-8 bytes"));
        hotspot_ssid_edit_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 30.0f, inner_w, 30.0f));
    }
    if (hotspot_pwd_edit_) {
        hotspot_pwd_edit_->SetPlaceholderText(TrZhEnC(L"请输入至少 8 位密码", L"8\u201363 ASCII characters"));
        hotspot_pwd_edit_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 88.0f, inner_w, 30.0f));
    }
}

void SettingsDialogWindow::SettingsRootWidget::InitNetAdvEditInputs() {
    net_adv_edit_host_ = std::make_shared<ui::Widget>();
    net_adv_edit_host_->SetId("flyouts.settings_net_adv_edit_host");
    net_adv_edit_host_->SetClipToBounds(true);
    net_adv_edit_host_->SetHitTestVisible(false);
    net_adv_edit_host_->SetVisible(false);

    auto make_box = [this](const char* id, size_t max_len) -> std::shared_ptr<ui::InlineEditBox> {
        auto box = std::make_shared<ui::InlineEditBox>();
        box->SetId(id);
        box->SetMaxLength(max_len);
        box->SetTextFormatRole(core::TextFormatRole::Monospace);
        box->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        box->SetShowClearButton(true);
        box->SetPasswordMode(false);
        box->SetCancelOnFocusLost(false);
        box->SetCommitOnFocusLost(false);
        box->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
            if (owner_ != nullptr && !owner_->net_edit_error_.empty()) {
                owner_->net_edit_error_.clear();
                RebuildRows();
            }
        });
        box->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
            CommitNetIpDnsEdit();
        });
        box->SetOnCancel([this](ui::InlineEditBox*) {
            if (owner_ != nullptr && !owner_->net_edit_busy_) {
                ExitNetIpDnsEditMode();
            }
        });
        net_adv_edit_host_->AddChild(box);
        return box;
    };

    net_edit_f1_ = make_box("flyouts.settings_net_edit_f1", 45);
    net_edit_f2_ = make_box("flyouts.settings_net_edit_f2", 45);
    net_edit_f3_ = make_box("flyouts.settings_net_edit_f3", 45);
    AddChild(net_adv_edit_host_);
}

void SettingsDialogWindow::SettingsRootWidget::EnterNetIpDnsEditMode(
    SettingsDialogWindow::NetEditMode mode,
    const os::AdapterNetDetails& d,
    bool is_wifi) {
    if (!owner_ || owner_->net_edit_busy_ ||
        mode == SettingsDialogWindow::NetEditMode::None || d.if_index == 0) {
        return;
    }
    if (owner_->hotspot_editing_) ExitHotspotEditMode(false);
    if (owner_->vpn_adding_ && !owner_->vpn_create_busy_) ExitVpnAddMode(false);
    if (owner_->wifi_connect_mode_ != SettingsDialogWindow::WifiConnectMode::None) {
        ExitWifiConnectMode(false);
    }

    owner_->net_edit_mode_ = mode;
    owner_->net_edit_adapter_guid_ = d.adapter_guid;
    owner_->net_edit_if_index_ = d.if_index;
    owner_->net_edit_is_wifi_ = is_wifi;
    owner_->net_edit_error_.clear();

    if (net_edit_f1_) net_edit_f1_->CancelActiveImeComposition();
    if (net_edit_f2_) net_edit_f2_->CancelActiveImeComposition();
    if (net_edit_f3_) net_edit_f3_->CancelActiveImeComposition();

    if (mode == SettingsDialogWindow::NetEditMode::Ip) {
        owner_->net_edit_dhcp_ = d.ipv4_dhcp_enabled;
        if (net_edit_f1_) net_edit_f1_->SetText(d.ipv4_address, false);
        if (net_edit_f2_) {
            net_edit_f2_->SetText(
                d.ipv4_subnet_mask.empty() ? L"255.255.255.0" : d.ipv4_subnet_mask, false);
        }
        if (net_edit_f3_) net_edit_f3_->SetText(d.ipv4_gateway, false);
    } else {
        owner_->net_edit_dhcp_ = d.dns_dhcp_enabled;
        if (net_edit_f1_) net_edit_f1_->SetText(d.dns_primary, false);
        if (net_edit_f2_) net_edit_f2_->SetText(d.dns_secondary, false);
        if (net_edit_f3_) net_edit_f3_->SetText(L"", false);
    }

    RebuildRows();
    if (!owner_->net_edit_dhcp_ && net_edit_f1_ && net_adv_edit_host_ && net_adv_edit_host_->IsVisible()) {
        net_edit_f1_->RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::ExitNetIpDnsEditMode(bool rebuild) {
    if (net_edit_f1_) net_edit_f1_->CancelActiveImeComposition();
    if (net_edit_f2_) net_edit_f2_->CancelActiveImeComposition();
    if (net_edit_f3_) net_edit_f3_->CancelActiveImeComposition();
    if (!owner_) return;
    const bool was_editing = (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None);
    owner_->net_edit_mode_ = SettingsDialogWindow::NetEditMode::None;
    owner_->net_edit_adapter_guid_.clear();
    owner_->net_edit_if_index_ = 0;
    owner_->net_edit_error_.clear();
    if (net_adv_edit_host_) {
        net_adv_edit_host_->SetVisible(false);
    }
    if (was_editing && rebuild) {
        RebuildRows();
        RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::CommitNetIpDnsEdit() {
    if (!owner_ || owner_->net_edit_busy_ ||
        owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::None) {
        return;
    }
    if (net_edit_f1_) net_edit_f1_->CancelActiveImeComposition();
    if (net_edit_f2_) net_edit_f2_->CancelActiveImeComposition();
    if (net_edit_f3_) net_edit_f3_->CancelActiveImeComposition();

    const auto mode = owner_->net_edit_mode_;
    const std::wstring guid = owner_->net_edit_adapter_guid_;
    const uint32_t if_index = owner_->net_edit_if_index_;
    const bool is_wifi = owner_->net_edit_is_wifi_;
    const bool dhcp = owner_->net_edit_dhcp_;
    const std::wstring f1 = net_edit_f1_ ? net_edit_f1_->GetText() : std::wstring{};
    const std::wstring f2 = net_edit_f2_ ? net_edit_f2_->GetText() : std::wstring{};
    const std::wstring f3 = net_edit_f3_ ? net_edit_f3_->GetText() : std::wstring{};

    auto focus_if_visible = [this](const std::shared_ptr<ui::InlineEditBox>& box) {
        if (box && net_adv_edit_host_ && net_adv_edit_host_->IsVisible()) {
            box->RequestFocus();
        }
    };
    auto trim_ws = [](std::wstring s) {
        while (!s.empty() && std::iswspace(s.front())) s.erase(s.begin());
        while (!s.empty() && std::iswspace(s.back())) s.pop_back();
        return s;
    };

    if (!dhcp) {
        const std::wstring f1_trim = trim_ws(f1);
        const std::wstring f2_trim = trim_ws(f2);
        const std::wstring f3_trim = trim_ws(f3);
        if (mode == SettingsDialogWindow::NetEditMode::Ip) {
            auto is_loopback = [](std::wstring_view s) {
                return s.starts_with(L"127.");
            };
            if (!os::IsValidIpv4Address(f1_trim) || is_loopback(f1_trim)) {
                owner_->net_edit_error_ = std::wstring(TrZhEn(L"IPv4 地址格式无效", L"Invalid IPv4 address"));
                RebuildRows();
                focus_if_visible(net_edit_f1_);
                return;
            }
            if (!os::IsValidIpv4SubnetMask(f2_trim)) {
                owner_->net_edit_error_ = std::wstring(TrZhEn(L"子网掩码格式无效", L"Invalid subnet mask"));
                RebuildRows();
                focus_if_visible(net_edit_f2_);
                return;
            }
            if (!f3_trim.empty() && (!os::IsValidIpv4Address(f3_trim) || is_loopback(f3_trim))) {
                owner_->net_edit_error_ = std::wstring(TrZhEn(L"默认网关格式无效", L"Invalid default gateway"));
                RebuildRows();
                focus_if_visible(net_edit_f3_);
                return;
            }
        } else {
            if (!os::IsValidIpv4Address(f1_trim)) {
                owner_->net_edit_error_ = std::wstring(TrZhEn(L"首选 DNS 格式无效", L"Invalid primary DNS"));
                RebuildRows();
                focus_if_visible(net_edit_f1_);
                return;
            }
            if (!f2_trim.empty() && !os::IsValidIpv4Address(f2_trim)) {
                owner_->net_edit_error_ = std::wstring(TrZhEn(L"备用 DNS 格式无效", L"Invalid secondary DNS"));
                RebuildRows();
                focus_if_visible(net_edit_f2_);
                return;
            }
            if (!f2_trim.empty() && ::_wcsicmp(f1_trim.c_str(), f2_trim.c_str()) == 0) {
                owner_->net_edit_error_ = std::wstring(TrZhEn(
                    L"备用 DNS 不能与首选 DNS 相同", L"Alternate DNS cannot match preferred DNS"));
                RebuildRows();
                focus_if_visible(net_edit_f2_);
                return;
            }
        }
    }

    owner_->net_edit_error_.clear();
    if (mode == SettingsDialogWindow::NetEditMode::Ip) {
        owner_->RequestApplyAdapterIpConfig(guid, if_index, is_wifi, dhcp, f1, f2, f3);
    } else {
        owner_->RequestApplyAdapterDnsConfig(guid, if_index, is_wifi, dhcp, f1, f2);
    }
}

void SettingsDialogWindow::SettingsRootWidget::ArrangeNetAdvEditInputs() {
    if (!net_adv_edit_host_) return;
    if (!owner_ ||
        owner_->mode_ != DialogMode::FullSettings ||
        owner_->active_tab_ != NavTab::Network ||
        owner_->active_modal_ != OverlayModalKind::None ||
        owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::None ||
        owner_->net_edit_dhcp_) {
        net_adv_edit_host_->SetVisible(false);
        return;
    }
    const SettingRow* edit_row = nullptr;
    for (const auto& row : rows_) {
        if (row.kind == RowKind::AdapterIpDnsEditCard) {
            edit_row = &row;
            break;
        }
    }
    if (edit_row == nullptr) {
        net_adv_edit_host_->SetVisible(false);
        return;
    }
    const RectF vp = GetContentViewportRect();
    if (vp.IsEmpty()) {
        net_adv_edit_host_->SetVisible(false);
        return;
    }
    net_adv_edit_host_->SetBounds(vp);
    net_adv_edit_host_->SetVisible(true);

    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const float inner_left = card_left + 26.0f;
    const float inner_right = card_right - 16.0f;
    const float inner_w = (std::max)(120.0f, inner_right - inner_left);
    const float row_y_vp = edit_row->top_dip - scroll_y_dip_;

    const bool is_ip = (owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::Ip);
    if (net_edit_f1_) {
        net_edit_f1_->SetPlaceholderText(is_ip ? L"192.168.1.100" : L"223.5.5.5");
        net_edit_f1_->SetVisible(true);
        net_edit_f1_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 70.0f, inner_w, 30.0f));
    }
    if (net_edit_f2_) {
        net_edit_f2_->SetPlaceholderText(is_ip ? L"255.255.255.0" : L"119.29.29.29");
        net_edit_f2_->SetVisible(true);
        net_edit_f2_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 128.0f, inner_w, 30.0f));
    }
    if (net_edit_f3_) {
        net_edit_f3_->SetPlaceholderText(L"192.168.1.1");
        net_edit_f3_->SetVisible(is_ip);
        if (is_ip) {
            net_edit_f3_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 186.0f, inner_w, 30.0f));
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::InitVpnAddInputs() {
    vpn_add_host_ = std::make_shared<ui::Widget>();
    vpn_add_host_->SetId("flyouts.settings_vpn_add_host");
    vpn_add_host_->SetClipToBounds(true);
    vpn_add_host_->SetHitTestVisible(false);
    vpn_add_host_->SetVisible(false);

    auto make_box = [this](const char* id, size_t max_len, bool is_pwd) -> std::shared_ptr<ui::InlineEditBox> {
        auto box = std::make_shared<ui::InlineEditBox>();
        box->SetId(id);
        box->SetMaxLength(max_len);
        box->SetTextFormatRole(core::TextFormatRole::Body);
        box->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        box->SetShowClearButton(!is_pwd);
        box->SetShowPasswordRevealButton(is_pwd);
        box->SetPasswordMode(is_pwd);
        box->SetCancelOnFocusLost(false);
        box->SetCommitOnFocusLost(false);
        box->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
            if (owner_ != nullptr && !owner_->vpn_add_error_.empty()) {
                owner_->vpn_add_error_.clear();
                RebuildRows();
            }
        });
        box->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
            CommitVpnAdd();
        });
        box->SetOnCancel([this](ui::InlineEditBox*) {
            if (owner_ != nullptr && !owner_->vpn_create_busy_) {
                ExitVpnAddMode();
            }
        });
        vpn_add_host_->AddChild(box);
        return box;
    };

    vpn_name_edit_ = make_box("flyouts.settings_vpn_name", 64, false);
    vpn_server_edit_ = make_box("flyouts.settings_vpn_server", 128, false);
    vpn_user_edit_ = make_box("flyouts.settings_vpn_user", 128, false);
    vpn_pwd_edit_ = make_box("flyouts.settings_vpn_pwd", 128, true);
    vpn_psk_edit_ = make_box("flyouts.settings_vpn_psk", 128, true);
    AddChild(vpn_add_host_);
}

void SettingsDialogWindow::SettingsRootWidget::EnterVpnAddMode() {
    if (!owner_ || owner_->vpn_create_busy_) return;
    if (owner_->hotspot_editing_) ExitHotspotEditMode(false);
    if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None && !owner_->net_edit_busy_) {
        ExitNetIpDnsEditMode(false);
    }
    if (owner_->wifi_connect_mode_ != SettingsDialogWindow::WifiConnectMode::None) {
        ExitWifiConnectMode(false);
    }
    owner_->vpn_adding_ = true;
    owner_->vpn_add_type_ = os::VpnTunnelType::Auto;
    owner_->vpn_add_error_.clear();
    if (vpn_name_edit_) {
        vpn_name_edit_->CancelActiveImeComposition();
        vpn_name_edit_->SetText(L"", false);
    }
    if (vpn_server_edit_) {
        vpn_server_edit_->CancelActiveImeComposition();
        vpn_server_edit_->SetText(L"", false);
    }
    if (vpn_user_edit_) {
        vpn_user_edit_->CancelActiveImeComposition();
        vpn_user_edit_->SetText(L"", false);
    }
    if (vpn_pwd_edit_) {
        vpn_pwd_edit_->CancelActiveImeComposition();
        vpn_pwd_edit_->SetPasswordMode(true);
        vpn_pwd_edit_->SetText(L"", false);
    }
    if (vpn_psk_edit_) {
        vpn_psk_edit_->CancelActiveImeComposition();
        vpn_psk_edit_->SetPasswordMode(true);
        vpn_psk_edit_->SetText(L"", false);
    }
    RebuildRows();
    if (vpn_name_edit_ && vpn_add_host_ && vpn_add_host_->IsVisible()) {
        vpn_name_edit_->RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::ExitVpnAddMode(bool rebuild) {
    if (vpn_name_edit_) vpn_name_edit_->CancelActiveImeComposition();
    if (vpn_server_edit_) vpn_server_edit_->CancelActiveImeComposition();
    if (vpn_user_edit_) vpn_user_edit_->CancelActiveImeComposition();
    if (vpn_pwd_edit_) vpn_pwd_edit_->CancelActiveImeComposition();
    if (vpn_psk_edit_) vpn_psk_edit_->CancelActiveImeComposition();
    if (!owner_) return;
    const bool was_adding = owner_->vpn_adding_;
    owner_->vpn_adding_ = false;
    owner_->vpn_add_error_.clear();
    if (vpn_add_host_) {
        vpn_add_host_->SetVisible(false);
    }
    if (was_adding && rebuild) {
        RebuildRows();
        RequestFocus();
    }
}

void SettingsDialogWindow::SettingsRootWidget::CommitVpnAdd() {
    if (!owner_ || !owner_->vpn_adding_ || owner_->vpn_create_busy_) {
        return;
    }
    if (vpn_name_edit_) vpn_name_edit_->CancelActiveImeComposition();
    if (vpn_server_edit_) vpn_server_edit_->CancelActiveImeComposition();
    if (vpn_user_edit_) vpn_user_edit_->CancelActiveImeComposition();
    if (vpn_pwd_edit_) vpn_pwd_edit_->CancelActiveImeComposition();
    if (vpn_psk_edit_) vpn_psk_edit_->CancelActiveImeComposition();
    os::VpnCreateRequest req{};
    req.name = vpn_name_edit_ ? vpn_name_edit_->GetText() : std::wstring{};
    req.server_address = vpn_server_edit_ ? vpn_server_edit_->GetText() : std::wstring{};
    req.tunnel_type = owner_->vpn_add_type_;
    req.username = vpn_user_edit_ ? vpn_user_edit_->GetText() : std::wstring{};
    req.password = vpn_pwd_edit_ ? vpn_pwd_edit_->GetText() : std::wstring{};
    req.preshared_key = (req.tunnel_type == os::VpnTunnelType::L2tp && vpn_psk_edit_)
        ? vpn_psk_edit_->GetText()
        : std::wstring{};
    owner_->RequestCreateVpnEntry(req);
}

void SettingsDialogWindow::SettingsRootWidget::ArrangeVpnAddInputs() {
    if (!vpn_add_host_) return;
    if (!owner_ ||
        owner_->mode_ != DialogMode::FullSettings ||
        owner_->active_tab_ != NavTab::Network ||
        owner_->active_modal_ != OverlayModalKind::None ||
        !owner_->vpn_adding_) {
        vpn_add_host_->SetVisible(false);
        return;
    }
    const SettingRow* add_row = nullptr;
    for (const auto& row : rows_) {
        if (row.kind == RowKind::VpnAddCard) {
            add_row = &row;
            break;
        }
    }
    if (add_row == nullptr) {
        vpn_add_host_->SetVisible(false);
        return;
    }
    const RectF vp = GetContentViewportRect();
    if (vp.IsEmpty()) {
        vpn_add_host_->SetVisible(false);
        return;
    }
    vpn_add_host_->SetBounds(vp);
    vpn_add_host_->SetVisible(true);

    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const float inner_left = card_left + 16.0f;
    const float inner_right = card_right - 16.0f;
    const float inner_w = (std::max)(120.0f, inner_right - inner_left);
    const float half_gap = 8.0f;
    const float half_w = (std::max)(80.0f, (inner_w - half_gap) * 0.5f);
    const float row_y_vp = add_row->top_dip - scroll_y_dip_;

    if (vpn_name_edit_) {
        vpn_name_edit_->SetPlaceholderText(TrZhEnC(L"连接名称", L"Connection name"));
        vpn_name_edit_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 30.0f, half_w, 30.0f));
    }
    if (vpn_server_edit_) {
        vpn_server_edit_->SetPlaceholderText(L"vpn.example.com");
        vpn_server_edit_->SetBounds(RectF::FromXYWH(inner_left + half_w + half_gap, row_y_vp + 30.0f, half_w, 30.0f));
    }
    if (vpn_user_edit_) {
        vpn_user_edit_->SetPlaceholderText(TrZhEnC(L"可选", L"Optional"));
        vpn_user_edit_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 146.0f, half_w, 30.0f));
    }
    if (vpn_pwd_edit_) {
        vpn_pwd_edit_->SetPlaceholderText(TrZhEnC(L"可选", L"Optional"));
        vpn_pwd_edit_->SetBounds(RectF::FromXYWH(inner_left + half_w + half_gap, row_y_vp + 146.0f, half_w, 30.0f));
    }
    const bool show_psk = (owner_->vpn_add_type_ == os::VpnTunnelType::L2tp);
    if (vpn_psk_edit_) {
        vpn_psk_edit_->SetPlaceholderText(TrZhEnC(L"L2TP 预共享密钥（可选）", L"Pre-shared key (optional)"));
        vpn_psk_edit_->SetVisible(show_psk);
        if (show_psk) {
            vpn_psk_edit_->SetBounds(RectF::FromXYWH(inner_left, row_y_vp + 204.0f, inner_w, 30.0f));
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::BuildNetworkTab() {
    if (!owner_->radio_snapshot_loaded_) {
        owner_->EnsureRadioNetworkLoaded();
    }
    if (!owner_->proxy_loaded_) {
        owner_->RefreshProxyAsync(false);
    }
    if (!owner_->vpn_loaded_) {
        owner_->RefreshVpnEntriesAsync();
    }
    const auto& net = owner_->radio_snapshot_;
    const auto& px = owner_->proxy_snapshot_;

    auto append_ip_dns_edit_card = [&]() {
        SettingRow card{};
        card.kind = RowKind::AdapterIpDnsEditCard;
        card.is_child_row = true;

        InlineActionBtn dhcp_btn{};
        dhcp_btn.label = std::wstring(TrZhEn(L"自动 (DHCP)", L"Automatic (DHCP)"));
        dhcp_btn.accent = owner_->net_edit_dhcp_;
        dhcp_btn.enabled = !owner_->net_edit_busy_;
        dhcp_btn.on_click = [this](const RectI&) {
            if (!owner_) return;
            if (net_edit_f1_) net_edit_f1_->CancelActiveImeComposition();
            if (net_edit_f2_) net_edit_f2_->CancelActiveImeComposition();
            if (net_edit_f3_) net_edit_f3_->CancelActiveImeComposition();
            owner_->net_edit_dhcp_ = true;
            owner_->net_edit_error_.clear();
            RebuildRows();
        };
        card.buttons.push_back(std::move(dhcp_btn));

        InlineActionBtn manual_btn{};
        manual_btn.label = std::wstring(TrZhEn(L"手动", L"Manual"));
        manual_btn.accent = !owner_->net_edit_dhcp_;
        manual_btn.enabled = !owner_->net_edit_busy_;
        manual_btn.on_click = [this](const RectI&) {
            if (!owner_) return;
            owner_->net_edit_dhcp_ = false;
            owner_->net_edit_error_.clear();
            RebuildRows();
            if (net_edit_f1_ && net_adv_edit_host_ && net_adv_edit_host_->IsVisible()) {
                net_edit_f1_->RequestFocus();
            }
        };
        card.buttons.push_back(std::move(manual_btn));

        InlineActionBtn cancel_btn{};
        cancel_btn.label = std::wstring(Tr(StringId::RunDialogCancel));
        cancel_btn.enabled = !owner_->net_edit_busy_;
        cancel_btn.on_click = [this](const RectI&) {
            ExitNetIpDnsEditMode();
        };
        card.buttons.push_back(std::move(cancel_btn));

        InlineActionBtn save_btn{};
        save_btn.label = owner_->net_edit_busy_
            ? std::wstring(TrZhEn(L"保存中...", L"Saving..."))
            : std::wstring(TrZhEn(L"保存", L"Save"));
        save_btn.icon = core::FluentIconGlyph::ShieldAdmin;
        save_btn.accent = true;
        save_btn.enabled = !owner_->net_edit_busy_;
        save_btn.on_click = [this](const RectI&) {
            CommitNetIpDnsEdit();
        };
        card.buttons.push_back(std::move(save_btn));
        rows_.push_back(std::move(card));
    };

    auto append_ip_dns_rows = [&](const os::AdapterNetDetails& ad_det, bool is_wifi) {
        if (!ad_det.valid || ad_det.if_index == 0) {
            return;
        }
        const bool editing_this_ip =
            (owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::Ip &&
             owner_->net_edit_adapter_guid_ == ad_det.adapter_guid);
        const bool editing_this_dns =
            (owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::Dns &&
             owner_->net_edit_adapter_guid_ == ad_det.adapter_guid);

        // IP assignment row
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.is_child_row = true;
            r.requires_elevation = true;
            r.title = std::wstring(TrZhEn(L"IP 分配", L"IP assignment"));
            if (ad_det.ipv4_dhcp_enabled) {
                r.subtitle = std::wstring(TrZhEn(L"自动 (DHCP)", L"Automatic (DHCP)"));
            } else {
                r.subtitle = ad_det.ipv4_address.empty()
                    ? std::wstring(TrZhEn(L"手动", L"Manual"))
                    : std::format(L"{} · {}", TrZhEn(L"手动", L"Manual"), ad_det.ipv4_address);
            }
            r.height_dip = kCardRowTallHeightDip;
            InlineActionBtn edit_btn{};
            edit_btn.label = editing_this_ip
                ? std::wstring(Tr(StringId::RunDialogCancel))
                : std::wstring(TrZhEn(L"编辑", L"Edit"));
            edit_btn.icon = editing_this_ip ? core::FluentIconGlyph::None : core::FluentIconGlyph::Rename;
            edit_btn.enabled = !owner_->net_edit_busy_;
            const os::AdapterNetDetails det_copy = ad_det;
            edit_btn.on_click = [this, det_copy, is_wifi, editing_this_ip](const RectI&) {
                if (editing_this_ip) {
                    ExitNetIpDnsEditMode();
                } else {
                    EnterNetIpDnsEditMode(SettingsDialogWindow::NetEditMode::Ip, det_copy, is_wifi);
                }
            };
            r.buttons.push_back(std::move(edit_btn));
            rows_.push_back(std::move(r));
            if (editing_this_ip) {
                append_ip_dns_edit_card();
            }
        }

        // DNS server assignment row
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.is_child_row = true;
            r.requires_elevation = true;
            r.title = std::wstring(TrZhEn(L"DNS 服务器", L"DNS server assignment"));
            if (ad_det.dns_dhcp_enabled) {
                r.subtitle = std::wstring(TrZhEn(L"自动 (DHCP)", L"Automatic (DHCP)"));
            } else {
                r.subtitle = ad_det.dns_primary.empty()
                    ? std::wstring(TrZhEn(L"手动", L"Manual"))
                    : std::format(L"{} · {}", TrZhEn(L"手动", L"Manual"), ad_det.dns_primary);
            }
            r.height_dip = kCardRowTallHeightDip;
            InlineActionBtn edit_btn{};
            edit_btn.label = editing_this_dns
                ? std::wstring(Tr(StringId::RunDialogCancel))
                : std::wstring(TrZhEn(L"编辑", L"Edit"));
            edit_btn.icon = editing_this_dns ? core::FluentIconGlyph::None : core::FluentIconGlyph::Rename;
            edit_btn.enabled = !owner_->net_edit_busy_;
            const os::AdapterNetDetails det_copy = ad_det;
            edit_btn.on_click = [this, det_copy, is_wifi, editing_this_dns](const RectI&) {
                if (editing_this_dns) {
                    ExitNetIpDnsEditMode();
                } else {
                    EnterNetIpDnsEditMode(SettingsDialogWindow::NetEditMode::Dns, det_copy, is_wifi);
                }
            };
            r.buttons.push_back(std::move(edit_btn));
            rows_.push_back(std::move(r));
            if (editing_this_dns) {
                append_ip_dns_edit_card();
            }
        }
    };

    // Group 1: Network status & active/disabled adapters + Airplane mode
    {
        std::vector<InlineActionBtn> status_hdr_btns;
        {
            InlineActionBtn ref_btn{};
            ref_btn.label = std::wstring(TrZhEn(L"刷新", L"Refresh"));
            ref_btn.icon = core::FluentIconGlyph::Refresh;
            ref_btn.on_click = [this](const RectI&) {
                if (!owner_) return;
                owner_->RefreshProxySnapshot();
                owner_->RefreshVpnEntriesAsync();
                if (!owner_->expanded_adapter_guid_.empty()) {
                    owner_->RefreshAdapterDetailsAsync(owner_->expanded_adapter_guid_, true);
                }
                if (owner_->ctx_.radioService != nullptr) {
                    owner_->ctx_.radioService->RequestRefreshAsync();
                    if (owner_->radio_snapshot_.wlan_connected) {
                        owner_->ctx_.radioService->RefreshConnectionDetailsAsync();
                    }
                }
                RebuildRows();
            };
            status_hdr_btns.push_back(std::move(ref_btn));

            InlineActionBtn more_btn{};
            more_btn.label = std::wstring(TrZhEn(L"更多", L"More"));
            more_btn.icon = core::FluentIconGlyph::OpenInNewWindow;
            more_btn.on_click = [](const RectI&) {
                os::LaunchNetworkConnectionsDialog();
            };
            status_hdr_btns.push_back(std::move(more_btn));
        }
        AddSectionHeader(std::wstring(TrZhEn(L"网络状态", L"Network status")), std::move(status_hdr_btns));

        // 1. Standalone list of connected & disabled network adapters (Ethernet, WLAN(SSID), tun0, etc.)
        if (net.airplane_mode_enabled && net.network_adapters.empty()) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.exclude_from_unified_width = true;
            r.title = std::wstring(TrZhEn(L"飞行模式已开启", L"Airplane mode is on"));
            r.badge_text = std::wstring(TrZhEn(L"飞行模式", L"Airplane mode"));
            r.badge_tone = 2;
            r.subtitle = std::wstring(TrZhEn(
                L"无线通信已关闭",
                L"Wireless communications are turned off"));
            r.height_dip = kCardRowTallHeightDip;
            rows_.push_back(std::move(r));
        } else if (net.network_adapters.empty()) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.exclude_from_unified_width = true;
            r.title = std::wstring(TrZhEn(L"未连接网络", L"Not connected"));
            r.badge_text = std::wstring(TrZhEn(L"离线", L"Offline"));
            r.badge_tone = 4;
            r.subtitle = std::wstring(TrZhEn(
                L"未检测到已连接的网络适配器",
                L"No connected network adapters detected"));
            r.height_dip = kCardRowTallHeightDip;
            rows_.push_back(std::move(r));
        } else {
            for (const auto& ad : net.network_adapters) {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.exclude_from_unified_width = true;

                if (ad.kind == os::NetworkAdapterKind::Wifi && ad.is_connected && !net.wlan_ssid.empty()) {
                    r.title = std::format(L"{} ({})", ad.alias, net.wlan_ssid);
                } else {
                    r.title = ad.alias;
                }

                if (!ad.admin_enabled) {
                    r.badge_text = std::wstring(TrZhEn(L"已禁用", L"Disabled"));
                    r.badge_tone = 4;
                } else if (!ad.is_connected) {
                    if (ad.kind == os::NetworkAdapterKind::Wifi && !net.wlan_enabled) {
                        r.badge_text = std::wstring(TrZhEn(L"已关闭", L"Off"));
                    } else {
                        r.badge_text = std::wstring(TrZhEn(L"未连接", L"Disconnected"));
                    }
                    r.badge_tone = 4;
                } else if (ad.has_internet) {
                    r.badge_text = std::wstring(TrZhEn(L"已连接", L"Connected"));
                    r.badge_tone = 1;
                } else {
                    r.badge_text = std::wstring(TrZhEn(L"无 Internet", L"No Internet"));
                    r.badge_tone = 2;
                }

                const bool is_busy = (!owner_->adapter_busy_alias_.empty() &&
                                      owner_->adapter_busy_alias_ == ad.alias);
                if (is_busy) {
                    r.subtitle = ad.admin_enabled
                        ? std::wstring(TrZhEn(L"正在禁用适配器...", L"Disabling adapter..."))
                        : std::wstring(TrZhEn(L"正在启用适配器...", L"Enabling adapter..."));
                } else if (!ad.admin_enabled) {
                    r.subtitle = !ad.description.empty()
                        ? ad.description
                        : std::wstring(TrZhEn(L"网络适配器已禁用", L"Adapter is disabled"));
                } else if (!ad.is_connected) {
                    if (!ad.description.empty()) {
                        r.subtitle = ad.description;
                    } else if (ad.kind == os::NetworkAdapterKind::Wifi && !net.wlan_enabled) {
                        r.subtitle = std::wstring(TrZhEn(L"WLAN 已关闭", L"WLAN is turned off"));
                    } else {
                        r.subtitle = std::wstring(TrZhEn(L"未连接网络", L"Not connected"));
                    }
                } else {
                    std::vector<std::wstring> parts;
                    if (!ad.ipv4_address.empty()) {
                        parts.push_back(ad.ipv4_address);
                    }
                    if (ad.link_speed_mbps > 0 && ad.kind != os::NetworkAdapterKind::VirtualTun) {
                        if (ad.link_speed_mbps >= 1000 && (ad.link_speed_mbps % 1000) == 0) {
                            parts.push_back(std::format(L"{} Gbps", ad.link_speed_mbps / 1000));
                        } else {
                            parts.push_back(std::format(L"{} Mbps", ad.link_speed_mbps));
                        }
                    }
                    if (parts.empty() && !ad.description.empty()) {
                        parts.push_back(ad.description);
                    }
                    for (size_t i = 0; i < parts.size(); ++i) {
                        if (i > 0) r.subtitle += L" · ";
                        r.subtitle += parts[i];
                    }
                }
                r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                InlineActionBtn toggle_btn{};
                toggle_btn.label = ad.admin_enabled
                    ? std::wstring(TrZhEn(L"禁用", L"Disable"))
                    : std::wstring(TrZhEn(L"启用", L"Enable"));
                toggle_btn.icon = core::FluentIconGlyph::ShieldAdmin;
                toggle_btn.enabled = owner_->adapter_busy_alias_.empty();
                const std::wstring alias_copy = ad.alias;
                const bool want_enable = !ad.admin_enabled;
                toggle_btn.on_click = [this, alias_copy, want_enable](const RectI&) {
                    if (owner_) {
                        owner_->RequestToggleNetworkAdapter(alias_copy, want_enable);
                    }
                };
                r.buttons.push_back(std::move(toggle_btn));

                const bool can_expand =
                    (ad.admin_enabled && ad.is_connected && !ad.adapter_guid.empty());
                const bool is_expanded =
                    can_expand &&
                    (!owner_->expanded_adapter_guid_.empty() &&
                     owner_->expanded_adapter_guid_ == ad.adapter_guid);
                if (can_expand) {
                    r.row_clickable = true;
                    r.row_expanded = is_expanded;
                    const std::wstring guid_copy = ad.adapter_guid;
                    const bool is_wifi_ad = (ad.kind == os::NetworkAdapterKind::Wifi);
                    r.on_row_click = [this, guid_copy, is_wifi_ad]() {
                        if (!owner_) return;
                        if (owner_->expanded_adapter_guid_ == guid_copy) {
                            owner_->expanded_adapter_guid_.clear();
                            if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None &&
                                !owner_->net_edit_busy_) {
                                ExitNetIpDnsEditMode(false);
                            }
                        } else {
                            if (owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None &&
                                owner_->net_edit_adapter_guid_ != guid_copy &&
                                !owner_->net_edit_busy_) {
                                ExitNetIpDnsEditMode(false);
                            }
                            owner_->expanded_adapter_guid_ = guid_copy;
                            owner_->RefreshAdapterDetailsAsync(guid_copy, true);
                            if (is_wifi_ad && owner_->ctx_.radioService != nullptr) {
                                owner_->ctx_.radioService->RefreshConnectionDetailsAsync();
                            }
                        }
                        RebuildRows();
                    };
                } else {
                    r.reserve_chevron_indent = true;
                }
                rows_.push_back(std::move(r));

                if (is_expanded) {
                    const auto& ed = owner_->expanded_adapter_details_;
                    const bool has_ed = (ed.valid && ed.adapter_guid == ad.adapter_guid);
                    const bool is_loading = (!has_ed && owner_->adapter_details_inflight_guid_ == ad.adapter_guid);

                    if (ad.kind == os::NetworkAdapterKind::Wifi) {
                        const auto& wd = net.wifi_connection_details;
                        const bool has_wd =
                            net.wlan_connected &&
                            (wd.adapter_guid.empty() || wd.adapter_guid == ad.adapter_guid);
                        const auto cat = (has_wd && wd.network_category != os::WifiNetworkCategory::Unknown)
                            ? wd.network_category
                            : (has_ed ? ed.network_category : os::WifiNetworkCategory::Unknown);

                        if (cat == os::WifiNetworkCategory::Public || cat == os::WifiNetworkCategory::Private) {
                            SettingRow cr{};
                            cr.kind = RowKind::Segmented;
                            cr.is_child_row = true;
                            cr.requires_elevation = true;
                            cr.title = std::wstring(TrZhEn(L"网络配置文件类型", L"Network profile type"));
                            cr.subtitle = std::wstring(TrZhEn(
                                L"专用网络允许局域网设备发现此电脑",
                                L"Private networks allow other devices on the LAN to discover this PC"));
                            cr.height_dip = kCardRowTallHeightDip;
                            cr.segments = {
                                std::wstring(TrZhEn(L"公用", L"Public")),
                                std::wstring(TrZhEn(L"专用", L"Private")),
                            };
                            cr.active_segment = (cat == os::WifiNetworkCategory::Private) ? 1u : 0u;
                            cr.enabled = !owner_->net_category_busy_;
                            const std::wstring guid_copy = ad.adapter_guid;
                            cr.on_segment_selected = [this, guid_copy](size_t idx) {
                                if (!owner_) return;
                                const auto target = (idx == 1u)
                                    ? os::WifiNetworkCategory::Private
                                    : os::WifiNetworkCategory::Public;
                                owner_->RequestSetAdapterNetworkCategory(guid_copy, target);
                            };
                            rows_.push_back(std::move(cr));
                        }

                        if (has_wd && !wd.profile_name.empty()) {
                            SettingRow mr{};
                            mr.kind = RowKind::Toggle;
                            mr.is_child_row = true;
                            mr.requires_elevation = true;
                            mr.title = std::wstring(TrZhEn(L"按流量计费的连接", L"Metered connection"));
                            mr.subtitle = std::wstring(TrZhEn(
                                L"限制部分后台下载以节省流量",
                                L"Limit background downloads to help save data"));
                            mr.height_dip = kCardRowTallHeightDip;
                            mr.toggle_on = wd.is_metered;
                            const std::wstring prof_name = wd.profile_name;
                            const std::wstring guid_copy = ad.adapter_guid;
                            mr.on_toggle = [this, prof_name, guid_copy](bool on) {
                                if (!owner_ || owner_->ctx_.radioService == nullptr || prof_name.empty()) return;
                                owner_->ctx_.radioService->SetWifiMeteredAsync(prof_name, on, guid_copy);
                            };
                            rows_.push_back(std::move(mr));
                        }

                        if (has_ed) {
                            append_ip_dns_rows(ed, true);
                        }

                        SettingRow grid{};
                        grid.kind = RowKind::SpecGrid;
                        grid.is_child_row = true;
                        grid.spec_single_column = true;

                        if (has_wd) {
                            std::wstring proto_band;
                            if (!wd.protocol_text.empty()) proto_band = wd.protocol_text;
                            if (!wd.band_text.empty()) {
                                if (!proto_band.empty()) proto_band += L" · ";
                                proto_band += wd.band_text;
                            }
                            if (wd.channel > 0) {
                                proto_band += I18n::IsEnglish()
                                    ? std::format(L" (Ch {})", wd.channel)
                                    : ZhUiStr(std::format(L"（信道 {}）", wd.channel));
                            }
                            if (!proto_band.empty()) {
                                grid.spec_fields.push_back(SpecField{
                                    std::wstring(TrZhEn(L"协议与频段", L"Protocol & band")),
                                    std::move(proto_band),
                                    false});
                            }
                            if (wd.rx_rate_mbps > 0 || wd.tx_rate_mbps > 0) {
                                grid.spec_fields.push_back(SpecField{
                                    std::wstring(TrZhEn(L"链接速度（接收/传输）", L"Link speed (Rx/Tx)")),
                                    std::format(L"{} / {} Mbps", wd.rx_rate_mbps, wd.tx_rate_mbps),
                                    false});
                            }
                            if (!wd.security_text.empty()) {
                                grid.spec_fields.push_back(SpecField{
                                    std::wstring(TrZhEn(L"安全类型", L"Security")),
                                    wd.security_text,
                                    false});
                            }
                        }
                        const std::wstring ipv4_val = (has_ed && !ed.ipv4_address.empty())
                            ? ed.ipv4_address
                            : (has_wd ? wd.ipv4_address : ad.ipv4_address);
                        const std::wstring mask_val = has_ed ? ed.ipv4_subnet_mask : std::wstring{};
                        const std::wstring gw_val = (has_ed && !ed.ipv4_gateway.empty())
                            ? ed.ipv4_gateway
                            : (has_wd ? wd.gateway : std::wstring{});
                        const std::wstring ipv6_val = (has_ed && !ed.ipv6_address.empty())
                            ? ed.ipv6_address
                            : (has_wd ? wd.ipv6_address : std::wstring{});
                        const std::wstring dns_val = (has_ed && !ed.dns_display.empty())
                            ? ed.dns_display
                            : (has_wd ? wd.dns_servers : std::wstring{});
                        const std::wstring mac_val = (has_ed && !ed.mac_address.empty())
                            ? ed.mac_address
                            : (has_wd ? wd.mac_address : std::wstring{});

                        if (!ipv4_val.empty()) {
                            grid.spec_fields.push_back(SpecField{L"IPv4", ipv4_val, false});
                        }
                        if (!mask_val.empty()) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"子网掩码", L"Subnet mask")), mask_val, false});
                        }
                        if (!gw_val.empty()) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"默认网关", L"Gateway")), gw_val, false});
                        }
                        if (!ipv6_val.empty()) {
                            grid.spec_fields.push_back(SpecField{L"IPv6", ipv6_val, false});
                        }
                        if (!dns_val.empty()) {
                            grid.spec_fields.push_back(SpecField{L"DNS", dns_val, false});
                        }
                        if (!mac_val.empty()) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"物理地址 (MAC)", L"MAC address")), mac_val, false});
                        }
                        if (!grid.spec_fields.empty()) {
                            std::wstring all_text;
                            if (!net.wlan_ssid.empty()) {
                                all_text += std::format(L"SSID: {}\r\n", net.wlan_ssid);
                            }
                            for (const auto& f : grid.spec_fields) {
                                all_text += std::format(L"{}: {}\r\n", f.label, f.value);
                            }
                            InlineActionBtn copy_all{};
                            copy_all.label = std::wstring(TrZhEn(L"复制全部", L"Copy all"));
                            copy_all.icon = core::FluentIconGlyph::Copy;
                            copy_all.on_click = [this, all_text](const RectI&) {
                                if (owner_) {
                                    owner_->CopyTextToClipboardWithToast(
                                        all_text, std::wstring(TrZhEn(L"网络属性", L"Network properties")));
                                }
                            };
                            grid.buttons.push_back(std::move(copy_all));
                            rows_.push_back(std::move(grid));
                        } else if (is_loading) {
                            SettingRow hint{};
                            hint.kind = RowKind::EmptyHint;
                            hint.is_child_row = true;
                            hint.title = std::wstring(TrZhEn(L"正在加载网络属性...", L"Loading network properties..."));
                            hint.height_dip = 40.0f;
                            rows_.push_back(std::move(hint));
                        }
                    } else if (has_ed) {
                        const size_t rows_before = rows_.size();
                        const bool is_virtual_tun = (ad.kind == os::NetworkAdapterKind::VirtualTun);
                        if (!is_virtual_tun) {
                            // Network profile type (Public / Private — shown only when NLM reports a known non-domain category)
                            if (ed.network_category == os::WifiNetworkCategory::Public ||
                                ed.network_category == os::WifiNetworkCategory::Private) {
                                SettingRow cr{};
                                cr.kind = RowKind::Segmented;
                                cr.is_child_row = true;
                                cr.requires_elevation = true;
                                cr.title = std::wstring(TrZhEn(L"网络配置文件类型", L"Network profile type"));
                                cr.height_dip = kCardRowCompactHeightDip;
                                cr.segments = {
                                    std::wstring(TrZhEn(L"公用", L"Public")),
                                    std::wstring(TrZhEn(L"专用", L"Private")),
                                };
                                cr.active_segment = (ed.network_category == os::WifiNetworkCategory::Private) ? 1u : 0u;
                                cr.enabled = !owner_->net_category_busy_;
                                const std::wstring guid_copy = ed.adapter_guid;
                                cr.on_segment_selected = [this, guid_copy](size_t idx) {
                                    if (!owner_) return;
                                    const auto target = (idx == 1u)
                                        ? os::WifiNetworkCategory::Private
                                        : os::WifiNetworkCategory::Public;
                                    owner_->RequestSetAdapterNetworkCategory(guid_copy, target);
                                };
                                rows_.push_back(std::move(cr));
                            }

                            append_ip_dns_rows(ed, false);
                        }

                        // Adapter technical details SpecGrid
                        SettingRow grid{};
                        grid.kind = RowKind::SpecGrid;
                        grid.is_child_row = true;
                        grid.spec_single_column = true;
                        if (is_virtual_tun && !ed.description.empty() && ed.description != ad.alias) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"接口描述", L"Description")), ed.description, false});
                        }
                        if (!ed.ipv4_address.empty()) {
                            grid.spec_fields.push_back(SpecField{L"IPv4", ed.ipv4_address, false});
                        }
                        if (!ed.ipv4_subnet_mask.empty()) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"子网掩码", L"Subnet mask")), ed.ipv4_subnet_mask, false});
                        }
                        if (!ed.ipv4_gateway.empty()) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"默认网关", L"Gateway")), ed.ipv4_gateway, false});
                        }
                        if (!ed.ipv6_address.empty()) {
                            grid.spec_fields.push_back(SpecField{L"IPv6", ed.ipv6_address, false});
                        }
                        if (!ed.dns_display.empty()) {
                            grid.spec_fields.push_back(SpecField{L"DNS", ed.dns_display, false});
                        }
                        if (!ed.mac_address.empty()) {
                            grid.spec_fields.push_back(SpecField{
                                std::wstring(TrZhEn(L"物理地址 (MAC)", L"MAC address")), ed.mac_address, false});
                        }
                        if (!grid.spec_fields.empty()) {
                            std::wstring all_text = std::format(L"{}\r\n", ad.alias);
                            for (const auto& f : grid.spec_fields) {
                                all_text += std::format(L"{}: {}\r\n", f.label, f.value);
                            }
                            InlineActionBtn copy_all{};
                            copy_all.label = std::wstring(TrZhEn(L"复制全部", L"Copy all"));
                            copy_all.icon = core::FluentIconGlyph::Copy;
                            copy_all.on_click = [this, all_text](const RectI&) {
                                if (owner_) {
                                    owner_->CopyTextToClipboardWithToast(
                                        all_text, std::wstring(TrZhEn(L"网络属性", L"Network properties")));
                                }
                            };
                            grid.buttons.push_back(std::move(copy_all));
                            rows_.push_back(std::move(grid));
                        }
                        if (rows_.size() == rows_before) {
                            SettingRow hint{};
                            hint.kind = RowKind::EmptyHint;
                            hint.is_child_row = true;
                            hint.title = std::wstring(TrZhEn(
                                L"暂无可显示的详细网络属性", L"No detailed network properties available"));
                            hint.height_dip = 40.0f;
                            rows_.push_back(std::move(hint));
                        }
                    } else if (is_loading) {
                        SettingRow hint{};
                        hint.kind = RowKind::EmptyHint;
                        hint.is_child_row = true;
                        hint.title = std::wstring(TrZhEn(L"正在加载网络属性...", L"Loading network properties..."));
                        hint.height_dip = 40.0f;
                        rows_.push_back(std::move(hint));
                    } else {
                        SettingRow hint{};
                        hint.kind = RowKind::EmptyHint;
                        hint.is_child_row = true;
                        hint.title = std::wstring(TrZhEn(
                            L"暂无可显示的详细网络属性", L"No detailed network properties available"));
                        hint.height_dip = 40.0f;
                        rows_.push_back(std::move(hint));
                    }
                }
            }
        }
    }

    // Group 2: WLAN (only when WLAN adapter is present)
    if (net.wlan_supported) {
        std::vector<InlineActionBtn> wlan_hdr_btns;
        if (net.wlan_enabled && !net.airplane_mode_enabled) {
            InlineActionBtn scan_btn{};
            scan_btn.label = net.wifi_scanning
                ? std::wstring(TrZhEn(L"扫描中...", L"Scanning..."))
                : std::wstring(TrZhEn(L"刷新", L"Refresh"));
            scan_btn.icon = core::FluentIconGlyph::Refresh;
            scan_btn.enabled = !net.wifi_scanning;
            scan_btn.on_click = [this](const RectI&) {
                if (!owner_ || owner_->ctx_.radioService == nullptr) return;
                owner_->ctx_.radioService->ScanWifiNetworksAsync();
            };
            wlan_hdr_btns.push_back(std::move(scan_btn));
        }
        AddSectionHeader(L"WLAN", std::move(wlan_hdr_btns));

        // 1. WLAN power toggle (click row body to expand inline available networks)
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.row_clickable = net.wlan_enabled;
            r.row_expanded = net.wlan_enabled && owner_->wifi_networks_expanded_;
            r.on_row_click = [this]() {
                if (!owner_ || !owner_->radio_snapshot_.wlan_enabled) return;
                owner_->wifi_networks_expanded_ = !owner_->wifi_networks_expanded_;
                if (owner_->wifi_networks_expanded_) {
                    if (owner_->ctx_.radioService != nullptr) {
                        owner_->ctx_.radioService->ScanWifiNetworksAsync();
                    }
                    RebuildRows();
                } else {
                    owner_->wifi_networks_show_all_ = false;
                    if (owner_->wifi_connect_mode_ != SettingsDialogWindow::WifiConnectMode::None) {
                        ExitWifiConnectMode();
                        return;
                    }
                    RebuildRows();
                }
            };
            r.title = L"WLAN";
            if (net.wlan_connected && !net.wlan_ssid.empty()) {
                r.subtitle = I18n::IsEnglish()
                    ? std::format(L"Connected to {}", net.wlan_ssid)
                    : ZhUiStr(std::format(L"已连接到 {}", net.wlan_ssid));
            } else if (!net.wifi_connecting_ssid.empty()) {
                r.subtitle = I18n::IsEnglish()
                    ? std::format(L"Connecting to {}...", net.wifi_connecting_ssid)
                    : ZhUiStr(std::format(L"正在连接到 {}...", net.wifi_connecting_ssid));
            } else if (net.wlan_enabled) {
                r.subtitle = std::wstring(TrZhEn(L"已开启，未连接网络", L"On, not connected"));
            } else {
                r.subtitle = std::wstring(TrZhEn(L"已关闭", L"Off"));
            }
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = net.wlan_enabled;
            r.on_toggle = [this](bool on) {
                if (!owner_ || owner_->ctx_.radioService == nullptr) return;
                if (!on) {
                    owner_->wifi_networks_expanded_ = false;
                    owner_->wifi_networks_show_all_ = false;
                    ExitWifiConnectMode(false);
                }
                owner_->ctx_.radioService->SetWlanEnabledAsync(on);
            };
            rows_.push_back(std::move(r));
        }

        // 1b. Inline available networks + Hidden network (when WLAN row is expanded)
        if (net.wlan_enabled && owner_->wifi_networks_expanded_) {
            auto append_wifi_connect_card = [&](bool is_connecting) {
                const auto mode = owner_->wifi_connect_mode_;
                SettingRow card{};
                card.kind = RowKind::WifiConnectCard;
                card.is_child_row = true;
                card.checkable = true;
                card.checked = owner_->wifi_connect_auto_;
                card.enabled = !is_connecting;
                card.on_check = [this](bool checked) {
                    if (!owner_) return;
                    owner_->wifi_connect_auto_ = checked;
                    RebuildRows();
                };

                // [0..2] Hidden security pills (Hidden mode only)
                if (mode == SettingsDialogWindow::WifiConnectMode::Hidden) {
                    const std::array<std::pair<os::HiddenWifiSecurity, std::wstring_view>, 3> sec_opts = {{
                        {os::HiddenWifiSecurity::Wpa2Personal, L"WPA2"},
                        {os::HiddenWifiSecurity::Wpa3Personal, L"WPA3"},
                        {os::HiddenWifiSecurity::Open, TrZhEn(L"开放", L"Open")},
                    }};
                    for (const auto& [sec_val, sec_lbl] : sec_opts) {
                        InlineActionBtn sbtn{};
                        sbtn.label = std::wstring(sec_lbl);
                        sbtn.accent = (owner_->wifi_hidden_security_ == sec_val);
                        sbtn.enabled = !is_connecting;
                        sbtn.on_click = [this, sec_val](const RectI&) {
                            if (!owner_) return;
                            owner_->wifi_hidden_security_ = sec_val;
                            owner_->wifi_connect_error_.clear();
                            RebuildRows();
                        };
                        card.buttons.push_back(std::move(sbtn));
                    }
                }

                // [n-2] Cancel button
                InlineActionBtn cancel_btn{};
                cancel_btn.label = std::wstring(TrZhEn(L"取消", L"Cancel"));
                cancel_btn.on_click = [this](const RectI&) {
                    ExitWifiConnectMode();
                };
                card.buttons.push_back(std::move(cancel_btn));

                // [n-1] Connect button
                InlineActionBtn connect_btn{};
                connect_btn.label = is_connecting
                    ? std::wstring(TrZhEn(L"连接中...", L"Connecting..."))
                    : std::wstring(TrZhEn(L"连接", L"Connect"));
                connect_btn.accent = true;
                connect_btn.enabled = !is_connecting;
                connect_btn.on_click = [this](const RectI&) {
                    CommitWifiConnect();
                };
                card.buttons.push_back(std::move(connect_btn));

                rows_.push_back(std::move(card));
            };

            std::vector<const os::WifiNetworkEntry*> sorted_nets;
            sorted_nets.reserve(net.wifi_networks.size());
            for (const auto& entry : net.wifi_networks) {
                if (!entry.ssid.empty()) {
                    sorted_nets.push_back(&entry);
                }
            }
            std::stable_sort(
                sorted_nets.begin(),
                sorted_nets.end(),
                [](const os::WifiNetworkEntry* a, const os::WifiNetworkEntry* b) noexcept {
                    return a->is_connected && !b->is_connected;
                });

            constexpr size_t kWifiPreviewLimit = 5u;
            const size_t visible_count =
                (owner_->wifi_networks_show_all_ || sorted_nets.size() <= kWifiPreviewLimit)
                    ? sorted_nets.size()
                    : kWifiPreviewLimit;

            if (sorted_nets.empty()) {
                SettingRow hint{};
                hint.kind = RowKind::EmptyHint;
                hint.is_child_row = true;
                hint.title = net.wifi_scanning
                    ? std::wstring(TrZhEn(L"正在扫描可用网络...", L"Scanning for networks..."))
                    : std::wstring(TrZhEn(L"未发现可用网络", L"No available networks found"));
                hint.height_dip = 42.0f;
                rows_.push_back(std::move(hint));
            } else {
                for (size_t ni = 0; ni < visible_count; ++ni) {
                    const auto& entry = *sorted_nets[ni];
                    const bool is_connecting =
                        (!net.wifi_connecting_ssid.empty() && net.wifi_connecting_ssid == entry.ssid);
                    const bool is_card_open =
                        (owner_->wifi_connect_mode_ == SettingsDialogWindow::WifiConnectMode::Password ||
                         owner_->wifi_connect_mode_ == SettingsDialogWindow::WifiConnectMode::Enterprise) &&
                        owner_->wifi_connect_ssid_ == entry.ssid;

                    SettingRow nr{};
                    nr.kind = RowKind::ActionPair;
                    nr.is_child_row = true;
                    nr.exclude_from_unified_width = true;
                    nr.leading_icon = core::ResolveWifiSignalGlyph(entry.signal_quality);
                    nr.leading_icon_accent = entry.is_connected;
                    nr.leading_icon_lock_badge = (entry.is_secured || entry.is_enterprise);
                    nr.title = entry.ssid;

                    if (entry.is_connected) {
                        nr.badge_text = entry.has_internet
                            ? std::wstring(TrZhEn(L"已连接", L"Connected"))
                            : std::wstring(TrZhEn(L"无 Internet", L"No Internet"));
                        nr.badge_tone = entry.has_internet ? 1 : 2;
                    } else if (is_connecting) {
                        nr.badge_text = std::wstring(TrZhEn(L"连接中...", L"Connecting..."));
                        nr.badge_tone = 4;
                    }

                    if (!is_card_open && net.wifi_status_is_error &&
                        !net.wifi_status_message.empty() && net.wifi_error_ssid == entry.ssid) {
                        nr.subtitle = net.wifi_status_message;
                    } else if (is_connecting) {
                        nr.subtitle = std::wstring(TrZhEn(L"正在连接...", L"Connecting..."));
                    } else if (entry.is_connected) {
                        if (entry.has_internet) {
                            nr.subtitle = std::wstring(entry.is_secured
                                ? TrZhEn(L"已连接，安全", L"Connected, secured")
                                : TrZhEn(L"已连接，开放", L"Connected, open"));
                        } else {
                            nr.subtitle = std::wstring(entry.is_secured
                                ? TrZhEn(L"无 Internet，安全", L"No internet, secured")
                                : TrZhEn(L"无 Internet，开放", L"No internet, open"));
                        }
                    } else if (entry.has_saved_profile) {
                        nr.subtitle = std::wstring(TrZhEn(L"已保存", L"Saved"));
                    } else if (entry.is_enterprise) {
                        nr.subtitle = std::wstring(TrZhEn(L"企业网络 (802.1X)", L"Enterprise (802.1X)"));
                    } else {
                        nr.subtitle = std::wstring(entry.is_secured
                            ? TrZhEn(L"安全", L"Secured")
                            : TrZhEn(L"开放", L"Open"));
                    }
                    nr.height_dip = kCardRowTallHeightDip;

                    if (entry.is_connected) {
                        InlineActionBtn disc_btn{};
                        disc_btn.label = std::wstring(TrZhEn(L"断开", L"Disconnect"));
                        disc_btn.on_click = [this](const RectI&) {
                            if (!owner_ || owner_->ctx_.radioService == nullptr) return;
                            owner_->ctx_.radioService->DisconnectWifiAsync();
                        };
                        nr.buttons.push_back(std::move(disc_btn));
                    } else if (is_connecting) {
                        InlineActionBtn busy_btn{};
                        busy_btn.label = std::wstring(TrZhEn(L"连接中...", L"Connecting..."));
                        busy_btn.enabled = false;
                        nr.buttons.push_back(std::move(busy_btn));
                    } else if (is_card_open) {
                        InlineActionBtn close_btn{};
                        close_btn.label = std::wstring(TrZhEn(L"收起", L"Close"));
                        close_btn.on_click = [this](const RectI&) {
                            ExitWifiConnectMode();
                        };
                        nr.buttons.push_back(std::move(close_btn));
                    } else {
                        InlineActionBtn conn_btn{};
                        conn_btn.label = std::wstring(TrZhEn(L"连接", L"Connect"));
                        const std::wstring ssid_copy = entry.ssid;
                        const bool needs_pwd =
                            (entry.is_secured || entry.is_enterprise) && !entry.has_saved_profile;
                        const bool is_ent = entry.is_enterprise;
                        const uint32_t auth_algo = entry.auth_algo;
                        conn_btn.on_click = [this, ssid_copy, needs_pwd, is_ent, auth_algo](const RectI&) {
                            if (!owner_ || owner_->ctx_.radioService == nullptr) return;
                            if (!needs_pwd) {
                                ExitWifiConnectMode(false);
                                owner_->ctx_.radioService->ConnectWifiNetworkAsync(
                                    ssid_copy, std::nullopt, true);
                                RebuildRows();
                            } else if (is_ent) {
                                EnterWifiEnterpriseConnectMode(ssid_copy);
                            } else {
                                EnterWifiPasswordConnectMode(ssid_copy, auth_algo);
                            }
                        };
                        nr.buttons.push_back(std::move(conn_btn));
                    }

                    rows_.push_back(std::move(nr));

                    if (is_card_open) {
                        append_wifi_connect_card(is_connecting);
                    }
                }

                if (!owner_->wifi_networks_show_all_ && sorted_nets.size() > kWifiPreviewLimit) {
                    SettingRow more_row{};
                    more_row.kind = RowKind::ActionPair;
                    more_row.is_child_row = true;
                    more_row.exclude_from_unified_width = true;
                    more_row.title = I18n::IsEnglish()
                        ? std::format(L"Show all available networks ({} total)", sorted_nets.size())
                        : ZhUiStr(std::format(L"还有 {} 个可用网络", sorted_nets.size() - kWifiPreviewLimit));
                    more_row.height_dip = kCardRowCompactHeightDip;
                    InlineActionBtn show_all_btn{};
                    show_all_btn.label = std::wstring(TrZhEn(L"显示全部", L"Show all"));
                    show_all_btn.text_link = true;
                    show_all_btn.on_click = [this](const RectI&) {
                        if (!owner_) return;
                        owner_->wifi_networks_show_all_ = true;
                        RebuildRows();
                    };
                    more_row.buttons.push_back(std::move(show_all_btn));
                    rows_.push_back(std::move(more_row));
                }
            }

            // Hidden network entry at the bottom of the expanded WLAN list
            {
                const bool is_hidden_open =
                    (owner_->wifi_connect_mode_ == SettingsDialogWindow::WifiConnectMode::Hidden);
                const bool is_hidden_connecting =
                    is_hidden_open && !owner_->wifi_connect_ssid_.empty() &&
                    net.wifi_connecting_ssid == owner_->wifi_connect_ssid_;

                SettingRow hr{};
                hr.kind = RowKind::ActionPair;
                hr.is_child_row = true;
                hr.exclude_from_unified_width = true;
                hr.leading_icon = core::FluentIconGlyph::Add;
                hr.title = std::wstring(TrZhEn(L"隐藏的网络", L"Hidden network"));
                if (is_hidden_connecting) {
                    hr.subtitle = std::wstring(TrZhEn(L"正在连接...", L"Connecting..."));
                    hr.height_dip = kCardRowTallHeightDip;
                } else {
                    hr.height_dip = kCardRowCompactHeightDip;
                }

                InlineActionBtn hbtn{};
                if (is_hidden_open) {
                    hbtn.label = std::wstring(TrZhEn(L"收起", L"Close"));
                    hbtn.on_click = [this](const RectI&) {
                        ExitWifiConnectMode();
                    };
                } else {
                    hbtn.label = std::wstring(TrZhEn(L"连接", L"Connect"));
                    hbtn.on_click = [this](const RectI&) {
                        EnterWifiHiddenConnectMode();
                    };
                }
                hr.buttons.push_back(std::move(hbtn));
                rows_.push_back(std::move(hr));

                if (is_hidden_open) {
                    append_wifi_connect_card(is_hidden_connecting);
                }
            }
        }

        // 2. Saved networks (only when WLAN is on and saved profiles exist;
        //    connected WLAN properties are unified directly under the WLAN adapter card in Network status)
        if (net.wlan_enabled && !net.saved_wifi_profiles.empty()) {
            SettingRow hdr{};
            hdr.kind = RowKind::Disclosure;
            hdr.title = std::wstring(TrZhEn(L"已保存的网络", L"Saved networks"));
            hdr.badge_text = std::format(L"{}", net.saved_wifi_profiles.size());
            hdr.badge_tone = 4;
            hdr.height_dip = kCardRowCompactHeightDip;
            hdr.toggle_on = owner_->wifi_known_expanded_;
            hdr.on_toggle = [this](bool expanded) {
                if (!owner_) return;
                owner_->wifi_known_expanded_ = expanded;
                RebuildRows();
            };
            rows_.push_back(std::move(hdr));

            if (owner_->wifi_known_expanded_) {
                for (const auto& prof : net.saved_wifi_profiles) {
                    SettingRow r{};
                    r.kind = RowKind::ActionPair;
                    r.is_child_row = true;
                    r.exclude_from_unified_width = true;
                    const std::wstring display_ssid =
                        prof.ssid.empty() ? prof.profile_name : prof.ssid;
                    r.title = display_ssid;
                    std::vector<std::wstring> parts;
                    if (!prof.auth_display.empty()) {
                        parts.push_back(prof.auth_display);
                    }
                    parts.emplace_back(prof.is_auto_connect
                        ? TrZhEn(L"自动连接", L"Auto-connect")
                        : TrZhEn(L"手动连接", L"Manual"));
                    if (prof.is_hidden) {
                        parts.emplace_back(TrZhEn(L"隐藏网络", L"Hidden"));
                    }
                    for (size_t i = 0; i < parts.size(); ++i) {
                        if (i > 0) r.subtitle += L" · ";
                        r.subtitle += parts[i];
                    }
                    r.height_dip = kCardRowTallHeightDip;

                    const std::wstring prof_name = prof.profile_name;
                    {
                        InlineActionBtn qr_btn{};
                        qr_btn.label = std::wstring(TrZhEn(L"密码与二维码", L"Password & QR"));
                        qr_btn.icon = core::FluentIconGlyph::QrCode;
                        qr_btn.enabled = !owner_->wifi_secret_loading_;
                        qr_btn.on_click = [this, prof_name](const RectI&) {
                            if (owner_) {
                                owner_->RequestWifiProfilePasswordModal(prof_name);
                            }
                        };
                        r.buttons.push_back(std::move(qr_btn));
                    }

                    InlineActionBtn auto_btn{};
                    auto_btn.label = prof.is_auto_connect
                        ? std::wstring(TrZhEn(L"关闭自动连接", L"Manual"))
                        : std::wstring(TrZhEn(L"开启自动连接", L"Auto"));
                    auto_btn.enabled = !prof.is_group_policy;
                    const bool next_auto = !prof.is_auto_connect;
                    auto_btn.on_click = [this, prof_name, next_auto](const RectI&) {
                        if (!owner_ || owner_->ctx_.radioService == nullptr) return;
                        owner_->ctx_.radioService->SetWifiProfileAutoConnectAsync(prof_name, next_auto);
                    };
                    r.buttons.push_back(std::move(auto_btn));

                    InlineActionBtn forget_btn{};
                    forget_btn.label = std::wstring(TrZhEn(L"忘记", L"Forget"));
                    forget_btn.danger = true;
                    forget_btn.enabled = !prof.is_group_policy;
                    forget_btn.on_click = [this, display_ssid](const RectI&) {
                        if (!owner_ || owner_->ctx_.radioService == nullptr) return;
                        owner_->ctx_.radioService->ForgetWifiNetworkAsync(display_ssid);
                    };
                    r.buttons.push_back(std::move(forget_btn));

                    rows_.push_back(std::move(r));
                }
            }
        }
    }

    // Group 3: Mobile Hotspot (only when supported by hardware)
    if (net.hotspot_supported) {
        AddSectionHeader(std::wstring(TrZhEn(L"移动热点", L"Mobile hotspot")));

        auto format_band = [](os::HotspotBand band) -> std::wstring_view {
            switch (band) {
                case os::HotspotBand::Band2_4GHz: return L"2.4 GHz";
                case os::HotspotBand::Band5GHz:   return L"5 GHz";
                case os::HotspotBand::Band6GHz:   return L"6 GHz";
                case os::HotspotBand::Auto:
                default:                          return TrZhEn(L"自动频段", L"Auto band");
            }
        };

        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.row_clickable = true;
        r.row_expanded = owner_->hotspot_details_expanded_;
        r.on_row_click = [this]() {
            if (!owner_) return;
            owner_->hotspot_details_expanded_ = !owner_->hotspot_details_expanded_;
            if (!owner_->hotspot_details_expanded_ && owner_->hotspot_editing_) {
                ExitHotspotEditMode();
                return;
            }
            RebuildRows();
        };
        r.title = std::wstring(TrZhEn(L"与其他设备共享网络连接", L"Share my Internet connection"));
        if (!net.hotspot_status_message.empty()) {
            r.subtitle = net.hotspot_status_message;
        } else if (net.hotspot_enabled) {
            const uint32_t max_c = (net.hotspot_max_client_count > 0) ? net.hotspot_max_client_count : 8;
            std::wstring sub = net.hotspot_ssid.empty()
                ? std::wstring(TrZhEn(L"移动热点", L"Mobile hotspot"))
                : net.hotspot_ssid;
            sub += std::format(L" · {} · ", format_band(net.hotspot_band));
            sub += I18n::IsEnglish()
                ? std::format(L"{}/{} connected", net.hotspot_client_count, max_c)
                : ZhUiStr(std::format(L"已连接 {}/{} 台设备", net.hotspot_client_count, max_c));
            r.subtitle = std::move(sub);
        } else if (!net.hotspot_ssid.empty()) {
            r.subtitle = I18n::IsEnglish()
                ? std::format(L"Network name: {} · {}", net.hotspot_ssid, format_band(net.hotspot_band))
                : ZhUiStr(std::format(L"网络名称：{} · {}", net.hotspot_ssid, format_band(net.hotspot_band)));
        } else {
            r.subtitle = std::wstring(TrZhEn(L"已关闭", L"Off"));
        }
        r.height_dip = kCardRowTallHeightDip;
        r.enabled = !net.hotspot_busy && !net.airplane_mode_enabled;
        r.toggle_on = net.hotspot_enabled;
        r.on_toggle = [this](bool on) {
            if (!owner_ || owner_->ctx_.radioService == nullptr) return;
            owner_->ctx_.radioService->SetHotspotEnabledAsync(on);
        };
        rows_.push_back(std::move(r));

        if (owner_->hotspot_details_expanded_) {
            if (!owner_->hotspot_editing_) {
                SettingRow grid{};
                grid.kind = RowKind::SpecGrid;
                grid.is_child_row = true;
                grid.spec_single_column = true;

                grid.spec_fields.push_back(SpecField{
                    std::wstring(TrZhEn(L"网络名称", L"Name")),
                    net.hotspot_ssid.empty() ? std::wstring(L"\u2014") : net.hotspot_ssid,
                    false});

                std::wstring pwd_disp;
                if (net.hotspot_passphrase.empty()) {
                    pwd_disp = L"\u2014";
                } else if (owner_->hotspot_show_password_) {
                    pwd_disp = net.hotspot_passphrase;
                } else {
                    const size_t mask_len = std::clamp<size_t>(net.hotspot_passphrase.size(), 8, 12);
                    pwd_disp.assign(mask_len, L'\u2022');
                }
                grid.spec_fields.push_back(SpecField{
                    std::wstring(TrZhEn(L"网络密码", L"Password")),
                    std::move(pwd_disp),
                    false,
                    net.hotspot_passphrase});

                grid.spec_fields.push_back(SpecField{
                    std::wstring(TrZhEn(L"网络频段", L"Band")),
                    std::wstring(FormatHotspotBandDisplay(net.hotspot_band)),
                    false});

                InlineActionBtn toggle_pwd_btn{};
                toggle_pwd_btn.label = owner_->hotspot_show_password_
                    ? std::wstring(TrZhEn(L"隐藏密码", L"Hide password"))
                    : std::wstring(TrZhEn(L"显示密码", L"Show password"));
                toggle_pwd_btn.enabled = !net.hotspot_passphrase.empty();
                toggle_pwd_btn.on_click = [this](const RectI&) {
                    if (!owner_) return;
                    owner_->hotspot_show_password_ = !owner_->hotspot_show_password_;
                    RebuildRows();
                };
                grid.buttons.push_back(std::move(toggle_pwd_btn));

                InlineActionBtn edit_btn{};
                edit_btn.label = std::wstring(TrZhEn(L"编辑", L"Edit"));
                edit_btn.enabled = !net.hotspot_busy;
                edit_btn.on_click = [this](const RectI&) {
                    EnterHotspotEditMode();
                };
                grid.buttons.push_back(std::move(edit_btn));

                rows_.push_back(std::move(grid));
            } else {
                SettingRow edit_row{};
                edit_row.kind = RowKind::HotspotEditCard;
                edit_row.is_child_row = true;

                // [0..k-1] Band selection pills
                const auto bands = GetEditableHotspotBands(net, owner_->hotspot_editing_band_);
                for (os::HotspotBand b : bands) {
                    InlineActionBtn bbtn{};
                    bbtn.label = std::wstring(FormatHotspotBandShort(b));
                    bbtn.accent = (b == owner_->hotspot_editing_band_);
                    bbtn.enabled = !net.hotspot_busy;
                    bbtn.on_click = [this, b](const RectI&) {
                        if (!owner_) return;
                        owner_->hotspot_editing_band_ = b;
                        RebuildRows();
                    };
                    edit_row.buttons.push_back(std::move(bbtn));
                }

                // [n-2] Cancel button
                InlineActionBtn cancel_btn{};
                cancel_btn.label = std::wstring(TrZhEn(L"取消", L"Cancel"));
                cancel_btn.on_click = [this](const RectI&) {
                    ExitHotspotEditMode();
                };
                edit_row.buttons.push_back(std::move(cancel_btn));

                // [n-1] Save button
                InlineActionBtn save_btn{};
                save_btn.label = std::wstring(TrZhEn(L"保存", L"Save"));
                save_btn.accent = true;
                save_btn.enabled = !net.hotspot_busy;
                save_btn.on_click = [this](const RectI&) {
                    CommitHotspotEdit();
                };
                edit_row.buttons.push_back(std::move(save_btn));

                rows_.push_back(std::move(edit_row));
            }

            if (net.hotspot_enabled && !net.hotspot_clients.empty()) {
                for (const auto& client : net.hotspot_clients) {
                    SettingRow cr{};
                    cr.kind = RowKind::ActionPair;
                    cr.is_child_row = true;
                    cr.title = !client.device_name.empty()
                        ? client.device_name
                        : (!client.ip_address.empty()
                               ? client.ip_address
                               : std::wstring(TrZhEn(L"已连接设备", L"Connected device")));
                    std::wstring sub;
                    if (!client.ip_address.empty() && client.ip_address != cr.title) {
                        sub = client.ip_address;
                    }
                    if (!client.mac_address.empty()) {
                        if (!sub.empty()) sub += L" · ";
                        sub += client.mac_address;
                    }
                    cr.subtitle = std::move(sub);
                    cr.height_dip = cr.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
                    rows_.push_back(std::move(cr));
                }
            }
        }
    }

    // Group 4: Airplane mode (only when supported by hardware)
    if (net.airplane_mode_supported) {
        AddSectionHeader(std::wstring(TrZhEn(L"飞行模式", L"Airplane mode")));
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"飞行模式", L"Airplane mode"));
        r.subtitle = std::wstring(TrZhEn(
            L"关闭 WLAN、蓝牙等所有无线通信",
            L"Turn off all wireless communications"));
        r.height_dip = kCardRowTallHeightDip;
        r.enabled = !net.airplane_mode_busy;
        r.toggle_on = net.airplane_mode_enabled;
        r.on_toggle = [this](bool on) {
            if (!owner_ || owner_->ctx_.radioService == nullptr) return;
            owner_->ctx_.radioService->SetAirplaneModeEnabledAsync(on);
        };
        rows_.push_back(std::move(r));
    }

    // Group 4.5: Built-in VPN (RAS — zero-cost fast path when no .pbk exists)
    {
        std::vector<InlineActionBtn> vpn_hdr_btns;
        {
            InlineActionBtn add_btn{};
            add_btn.label = owner_->vpn_adding_
                ? std::wstring(Tr(StringId::RunDialogCancel))
                : std::wstring(TrZhEn(L"添加", L"Add"));
            add_btn.icon = owner_->vpn_adding_
                ? core::FluentIconGlyph::None
                : core::FluentIconGlyph::Add;
            add_btn.enabled = !owner_->vpn_create_busy_;
            add_btn.on_click = [this](const RectI&) {
                if (!owner_) return;
                if (owner_->vpn_adding_) {
                    ExitVpnAddMode();
                } else {
                    EnterVpnAddMode();
                }
            };
            vpn_hdr_btns.push_back(std::move(add_btn));
        }
        AddSectionHeader(L"VPN", std::move(vpn_hdr_btns));

        if (owner_->vpn_adding_) {
            SettingRow card{};
            card.kind = RowKind::VpnAddCard;
            const std::array<std::pair<os::VpnTunnelType, std::wstring_view>, 5> types = {{
                {os::VpnTunnelType::Auto, TrZhEn(L"自动", L"Auto")},
                {os::VpnTunnelType::Ikev2, L"IKEv2"},
                {os::VpnTunnelType::L2tp, L"L2TP"},
                {os::VpnTunnelType::Sstp, L"SSTP"},
                {os::VpnTunnelType::Pptp, L"PPTP"},
            }};
            for (const auto& [tt, lbl] : types) {
                InlineActionBtn tb{};
                tb.label = std::wstring(lbl);
                tb.accent = (owner_->vpn_add_type_ == tt);
                tb.enabled = !owner_->vpn_create_busy_;
                tb.on_click = [this, tt](const RectI&) {
                    if (!owner_) return;
                    owner_->vpn_add_type_ = tt;
                    owner_->vpn_add_error_.clear();
                    RebuildRows();
                };
                card.buttons.push_back(std::move(tb));
            }
            InlineActionBtn cancel_btn{};
            cancel_btn.label = std::wstring(Tr(StringId::RunDialogCancel));
            cancel_btn.enabled = !owner_->vpn_create_busy_;
            cancel_btn.on_click = [this](const RectI&) {
                ExitVpnAddMode();
            };
            card.buttons.push_back(std::move(cancel_btn));

            InlineActionBtn save_btn{};
            save_btn.label = owner_->vpn_create_busy_
                ? std::wstring(TrZhEn(L"保存中...", L"Saving..."))
                : std::wstring(TrZhEn(L"保存", L"Save"));
            save_btn.accent = true;
            save_btn.enabled = !owner_->vpn_create_busy_;
            save_btn.on_click = [this](const RectI&) {
                CommitVpnAdd();
            };
            card.buttons.push_back(std::move(save_btn));
            rows_.push_back(std::move(card));
        }

        if (owner_->vpn_entries_.empty() && !owner_->vpn_adding_) {
            SettingRow hint{};
            hint.kind = RowKind::EmptyHint;
            hint.title = std::wstring(TrZhEn(L"暂无 VPN 连接", L"No VPN connections"));
            hint.height_dip = kCardRowCompactHeightDip;
            rows_.push_back(std::move(hint));
        } else {
            for (const auto& vpn : owner_->vpn_entries_) {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.exclude_from_unified_width = true;
                r.title = vpn.name;

                const bool is_busy = (!owner_->vpn_busy_name_.empty() &&
                                      owner_->vpn_busy_name_ == vpn.name);
                if (is_busy) {
                    r.badge_text = owner_->vpn_busy_connecting_
                        ? std::wstring(TrZhEn(L"正在连接", L"Connecting"))
                        : std::wstring(TrZhEn(L"正在断开", L"Disconnecting"));
                    r.badge_tone = 2;
                } else if (vpn.is_connected) {
                    r.badge_text = std::wstring(TrZhEn(L"已连接", L"Connected"));
                    r.badge_tone = 1;
                }

                const std::wstring type_str = os::FormatVpnTunnelType(vpn.tunnel_type, I18n::IsEnglish());
                if (vpn.is_connected && !vpn.connected_ip.empty()) {
                    r.subtitle = std::format(L"{} · {}", type_str, vpn.connected_ip);
                } else if (!vpn.server_address.empty()) {
                    r.subtitle = std::format(L"{} · {}", type_str, vpn.server_address);
                } else {
                    r.subtitle = type_str;
                }
                r.height_dip = kCardRowTallHeightDip;

                const std::wstring name_copy = vpn.name;
                const std::wstring pbk_copy = vpn.phonebook_path;

                InlineActionBtn props_btn{};
                props_btn.label = std::wstring(TrZhEn(L"属性", L"Properties"));
                props_btn.enabled = !is_busy && !owner_->vpn_props_busy_;
                props_btn.on_click = [this, name_copy, pbk_copy](const RectI&) {
                    if (owner_) {
                        owner_->RequestOpenVpnProperties(name_copy, pbk_copy);
                    }
                };
                r.buttons.push_back(std::move(props_btn));

                InlineActionBtn del_btn{};
                del_btn.label = std::wstring(TrZhEn(L"删除", L"Delete"));
                del_btn.enabled = !is_busy && owner_->vpn_busy_name_.empty();
                del_btn.on_click = [this, name_copy, pbk_copy](const RectI&) {
                    if (!owner_) return;
                    owner_->vpn_pending_delete_name_ = name_copy;
                    owner_->vpn_pending_delete_pbk_ = pbk_copy;
                    owner_->SetActiveModal(OverlayModalKind::VpnDeleteConfirm);
                    ArrangeHotspotEditInputs();
                    RequestFocus();
                    Invalidate();
                };
                r.buttons.push_back(std::move(del_btn));

                InlineActionBtn conn_btn{};
                conn_btn.label = vpn.is_connected
                    ? std::wstring(TrZhEn(L"断开", L"Disconnect"))
                    : std::wstring(TrZhEn(L"连接", L"Connect"));
                conn_btn.accent = !vpn.is_connected;
                conn_btn.enabled = owner_->vpn_busy_name_.empty();
                const bool want_connect = !vpn.is_connected;
                conn_btn.on_click = [this, name_copy, pbk_copy, want_connect](const RectI&) {
                    if (owner_) {
                        owner_->RequestToggleVpnConnection(name_copy, pbk_copy, want_connect);
                    }
                };
                r.buttons.push_back(std::move(conn_btn));
                rows_.push_back(std::move(r));
            }
        }
    }

    // Group 5: System Proxy
    {
        AddSectionHeader(std::wstring(TrZhEn(L"系统代理", L"Proxy")));

        // 1. Proxy enable toggle
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"使用系统代理服务器", L"Use a proxy server"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = px.enabled;
            r.on_toggle = [this](bool on) {
                if (!owner_) return;
                if (on && owner_->proxy_snapshot_.server.empty()) {
                    owner_->OpenProxyEditModal();
                    return;
                }
                os::SystemProxySnapshot next = owner_->proxy_snapshot_;
                next.enabled = on;
                if (!os::ApplySystemProxy(next)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"系统代理设置失败", L"Failed to update system proxy")));
                }
                owner_->proxy_snapshot_ = os::QuerySystemProxy();
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // 2. Proxy server address
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"代理服务器地址", L"Proxy server address"));
            r.subtitle = px.server.empty()
                ? std::wstring(TrZhEn(L"未设置", L"Not set"))
                : px.server;
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn edit_btn{};
            edit_btn.label = std::wstring(TrZhEn(L"编辑", L"Edit"));
            edit_btn.icon = core::FluentIconGlyph::Rename;
            edit_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenProxyEditModal();
            };
            r.buttons.push_back(std::move(edit_btn));
            rows_.push_back(std::move(r));
        }

        // 3. Bypass proxy for local addresses (self-explanatory, no subtitle)
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"对本地地址不使用代理", L"Bypass proxy for local addresses"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = px.bypass_local;
            r.on_toggle = [this](bool on) {
                if (!owner_) return;
                os::SystemProxySnapshot next = owner_->proxy_snapshot_;
                next.bypass_local = on;
                if (!os::ApplySystemProxy(next)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"系统代理设置失败", L"Failed to update system proxy")));
                }
                owner_->proxy_snapshot_ = os::QuerySystemProxy();
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // 4. Proxy bypass list
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"代理绕过列表", L"Proxy bypass list"));
            r.subtitle = px.bypass_list.empty()
                ? std::wstring(TrZhEn(L"未设置", L"Not set"))
                : px.bypass_list;
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn edit_btn{};
            edit_btn.label = std::wstring(TrZhEn(L"编辑", L"Edit"));
            edit_btn.icon = core::FluentIconGlyph::Rename;
            edit_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenProxyBypassModal();
            };
            r.buttons.push_back(std::move(edit_btn));
            rows_.push_back(std::move(r));
        }

        // 5. Auto configuration script (PAC)
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.exclude_from_unified_width = true;
            r.title = std::wstring(TrZhEn(L"自动配置脚本 (PAC)", L"Setup script (PAC)"));
            r.subtitle = (px.pac_enabled && !px.pac_url.empty())
                ? px.pac_url
                : std::wstring(TrZhEn(L"未设置", L"Not set"));
            r.height_dip = kCardRowTallHeightDip;

            if (px.pac_enabled && !px.pac_url.empty()) {
                InlineActionBtn clr_btn{};
                clr_btn.label = std::wstring(TrZhEn(L"清除", L"Clear"));
                clr_btn.on_click = [this](const RectI&) {
                    if (!owner_) return;
                    os::SystemProxySnapshot next = owner_->proxy_snapshot_;
                    next.pac_enabled = false;
                    next.pac_url.clear();
                    if (!os::ApplySystemProxy(next)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"清除 PAC 脚本失败", L"Failed to clear PAC script")));
                    } else {
                        owner_->ShowToastInfo(std::wstring(TrZhEn(
                            L"已清除 PAC 脚本", L"PAC script cleared")));
                    }
                    owner_->proxy_snapshot_ = os::QuerySystemProxy();
                    RebuildRows();
                };
                r.buttons.push_back(std::move(clr_btn));
            }

            InlineActionBtn edit_btn{};
            edit_btn.label = (px.pac_enabled && !px.pac_url.empty())
                ? std::wstring(TrZhEn(L"编辑", L"Edit"))
                : std::wstring(TrZhEn(L"设置", L"Set up"));
            edit_btn.icon = core::FluentIconGlyph::Rename;
            edit_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenProxyPacModal();
            };
            r.buttons.push_back(std::move(edit_btn));
            rows_.push_back(std::move(r));
        }
    }

    // Group 6: Network maintenance & reset
    {
        AddSectionHeader(std::wstring(TrZhEn(L"网络维护", L"Network maintenance")));

        // 1. Flush DNS cache (no subtitle, instant)
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"清除 DNS 缓存", L"Flush DNS cache"));
            r.height_dip = kCardRowCompactHeightDip;
            InlineActionBtn flush_btn{};
            flush_btn.label = std::wstring(TrZhEn(L"清除", L"Flush"));
            flush_btn.enabled = !owner_->net_reset_busy_;
            flush_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->RequestFlushDnsCache();
            };
            r.buttons.push_back(std::move(flush_btn));
            rows_.push_back(std::move(r));
        }

        // 2. Reset Winsock & TCP/IP stack
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"重置网络协议栈", L"Reset network stack"));
            r.subtitle = std::wstring(TrZhEn(L"Winsock 与 TCP/IP", L"Winsock & TCP/IP"));
            r.height_dip = kCardRowTallHeightDip;
            InlineActionBtn reset_btn{};
            reset_btn.label = std::wstring(TrZhEn(L"重置", L"Reset"));
            reset_btn.icon = core::FluentIconGlyph::ShieldAdmin;
            reset_btn.enabled = !owner_->net_reset_busy_;
            reset_btn.on_click = [this](const RectI&) {
                if (!owner_) return;
                owner_->SetActiveModal(OverlayModalKind::NetResetStackConfirm);
                ArrangeHotspotEditInputs();
                RequestFocus();
                Invalidate();
            };
            r.buttons.push_back(std::move(reset_btn));
            rows_.push_back(std::move(r));
        }

        // 3. Full Windows network reset (netcfg -d)
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"网络重置", L"Network reset"));
            r.subtitle = std::wstring(TrZhEn(
                L"还原所有适配器，需重启电脑",
                L"Resets all adapters, restart required"));
            r.height_dip = kCardRowTallHeightDip;
            InlineActionBtn reset_btn{};
            reset_btn.label = std::wstring(TrZhEn(L"重置", L"Reset"));
            reset_btn.icon = core::FluentIconGlyph::ShieldAdmin;
            reset_btn.enabled = !owner_->net_reset_busy_;
            reset_btn.on_click = [this](const RectI&) {
                if (!owner_) return;
                owner_->SetActiveModal(OverlayModalKind::NetResetFullConfirm);
                ArrangeHotspotEditInputs();
                RequestFocus();
                Invalidate();
            };
            r.buttons.push_back(std::move(reset_btn));
            rows_.push_back(std::move(r));
        }
    }
}

void SettingsDialogWindow::RefreshProxyAsync(bool force) {
    constexpr auto kTtl = std::chrono::seconds(30);
    if (!force && proxy_loaded_ && IsSnapshotFresh(proxy_refreshed_at_, kTtl)) {
        return;
    }
    if (proxy_loading_ && !force) {
        return;
    }
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        RefreshProxySnapshot();
        return;
    }
    proxy_loading_ = true;
    const uint64_t req_seq = ++proxy_query_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
        auto px = os::QuerySystemProxy();
        bus->PostCallbackToMainThread([this, weak_alive, req_seq, px = std::move(px)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                req_seq != proxy_query_seq_) {
                return;
            }
            proxy_snapshot_ = std::move(px);
            proxy_loaded_ = true;
            proxy_loading_ = false;
            proxy_refreshed_at_ = std::chrono::steady_clock::now();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Network && root_widget_ &&
                active_modal_ == OverlayModalKind::None &&
                wifi_connect_mode_ == WifiConnectMode::None &&
                !hotspot_editing_ &&
                net_edit_mode_ == NetEditMode::None &&
                !vpn_adding_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::RefreshProxySnapshot() {
    proxy_snapshot_ = os::QuerySystemProxy();
    proxy_loaded_ = true;
    proxy_refreshed_at_ = std::chrono::steady_clock::now();
}

void SettingsDialogWindow::EnsureRadioNetworkLoaded() {
    if (ctx_.radioService == nullptr) {
        radio_snapshot_loaded_ = true;
        return;
    }
    if (!ctx_.radioService->IsRunning()) {
        (void)ctx_.radioService->Start();
    }
    radio_snapshot_ = ctx_.radioService->GetSnapshot();
    radio_snapshot_loaded_ = true;
    ctx_.radioService->RequestRefreshAsync();
    if (radio_snapshot_.wlan_connected && !expanded_adapter_guid_.empty()) {
        ctx_.radioService->RefreshConnectionDetailsAsync();
    }
}

void SettingsDialogWindow::OnRadioNetworkStateChanged(const os::RadioNetworkSnapshot& snapshot) {
    const bool newly_connected = !radio_snapshot_.wlan_connected && snapshot.wlan_connected;
    const bool ssid_changed =
        snapshot.wlan_connected && radio_snapshot_.wlan_connected &&
        radio_snapshot_.wlan_ssid != snapshot.wlan_ssid;
    radio_snapshot_ = snapshot;
    radio_snapshot_loaded_ = true;
    if (!snapshot.wlan_enabled) {
        wifi_networks_expanded_ = false;
        wifi_networks_show_all_ = false;
        if (root_widget_) {
            root_widget_->ExitWifiConnectMode(false);
        } else {
            wifi_connect_mode_ = WifiConnectMode::None;
            wifi_connect_ssid_.clear();
            wifi_connect_error_.clear();
        }
    } else if (wifi_connect_mode_ != WifiConnectMode::None &&
               snapshot.wlan_connected &&
               !wifi_connect_ssid_.empty() &&
               snapshot.wlan_ssid == wifi_connect_ssid_) {
        if (root_widget_) {
            root_widget_->ExitWifiConnectMode(false);
        } else {
            wifi_connect_mode_ = WifiConnectMode::None;
            wifi_connect_ssid_.clear();
            wifi_connect_error_.clear();
        }
    }
    if (!snapshot.hotspot_supported && hotspot_editing_) {
        if (root_widget_) {
            root_widget_->ExitHotspotEditMode(false);
        } else {
            hotspot_editing_ = false;
            hotspot_validation_error_.clear();
        }
    }
    if (!expanded_adapter_guid_.empty()) {
        bool still_connected = false;
        bool expanded_is_wifi = false;
        for (const auto& ad : snapshot.network_adapters) {
            if (ad.adapter_guid == expanded_adapter_guid_ && ad.admin_enabled && ad.is_connected) {
                still_connected = true;
                expanded_is_wifi = (ad.kind == os::NetworkAdapterKind::Wifi);
                break;
            }
        }
        if (!still_connected) {
            expanded_adapter_guid_.clear();
            if (net_edit_mode_ != NetEditMode::None && !net_edit_busy_) {
                if (root_widget_) {
                    root_widget_->ExitNetIpDnsEditMode(false);
                } else {
                    net_edit_mode_ = NetEditMode::None;
                    net_edit_adapter_guid_.clear();
                    net_edit_if_index_ = 0;
                    net_edit_error_.clear();
                }
            }
        } else if (is_visible_ && mode_ == DialogMode::FullSettings &&
                   active_tab_ == NavTab::Network) {
            RefreshAdapterDetailsAsync(expanded_adapter_guid_, true);
        }
    }
    if ((newly_connected || ssid_changed) &&
        is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::Network &&
        !expanded_adapter_guid_.empty() &&
        ctx_.radioService != nullptr) {
        ctx_.radioService->RefreshConnectionDetailsAsync();
    }
    if (is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::Network) {
        RefreshVpnEntriesAsync();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    }
}

void SettingsDialogWindow::SetRadioFullModeHold(bool hold) noexcept {
    if (holding_radio_full_mode_ == hold) {
        return;
    }
    holding_radio_full_mode_ = hold;
    if (ctx_.radioService != nullptr) {
        if (hold) {
            ctx_.radioService->AcquireFullModeHold();
        } else {
            ctx_.radioService->ReleaseFullModeHold();
            (void)ctx_.radioService->DowngradeToLightweightIfIdle();
        }
    }
}

void SettingsDialogWindow::ClearWifiSecretModalState() noexcept {
    ++wifi_secret_seq_;
    wifi_secret_loading_ = false;
    wifi_secret_busy_profile_.clear();
    if (!wifi_secret_result_.password.empty()) {
        ::SecureZeroMemory(
            wifi_secret_result_.password.data(),
            wifi_secret_result_.password.size() * sizeof(wchar_t));
    }
    wifi_secret_result_ = {};
    wifi_qr_matrix_ = {};
}

void SettingsDialogWindow::RequestToggleNetworkAdapter(const std::wstring& alias, bool enable) {
    if (alias.empty() || ctx_.radioService == nullptr || ctx_.eventBus == nullptr || !adapter_busy_alias_.empty()) {
        return;
    }
    adapter_busy_alias_ = alias;
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.radioService->SetNetworkAdapterEnabledAsync(
        alias,
        enable,
        [this, weak_alive, bus, alias, enable](bool ok, bool uac_cancelled) {
            auto finish = [this, weak_alive, alias, enable, ok, uac_cancelled]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (adapter_busy_alias_ == alias) {
                    adapter_busy_alias_.clear();
                }
                if (!ok && !uac_cancelled) {
                    ShowToastWarning(I18n::IsEnglish()
                        ? std::format(L"Failed to {} {}", enable ? L"enable" : L"disable", alias)
                        : ZhUiStr(std::format(L"{} {} 失败", enable ? L"启用" : L"禁用", alias)));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            };
            if (bus != nullptr) {
                bus->PostCallbackToMainThread(std::move(finish));
            }
        });
}

void SettingsDialogWindow::RequestWifiProfilePasswordModal(const std::wstring& profile_name) {
    if (profile_name.empty() || ctx_.radioService == nullptr || ctx_.eventBus == nullptr || wifi_secret_loading_) {
        return;
    }
    ClearWifiSecretModalState();
    const uint64_t req_seq = ++wifi_secret_seq_;
    wifi_secret_loading_ = true;
    wifi_secret_busy_profile_ = profile_name;
    if (root_widget_) {
        root_widget_->SetColorPickerInputsVisible(false);
    }
    SetActiveModal(OverlayModalKind::WifiPasswordQr);
    if (root_widget_) {
        root_widget_->ArrangeHotspotEditInputs();
        root_widget_->Invalidate();
    }

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.radioService->QueryWifiProfilePasswordAsync(
        profile_name,
        [this, weak_alive, bus, req_seq](os::WifiProfileSecretResult res) {
            auto finish = [this, weak_alive, req_seq, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (req_seq != wifi_secret_seq_ || active_modal_ != OverlayModalKind::WifiPasswordQr) {
                    return;
                }
                wifi_secret_loading_ = false;
                if (!res.ok) {
                    const bool cancelled = res.uac_cancelled;
                    SetActiveModal(OverlayModalKind::None);
                    ClearWifiSecretModalState();
                    if (!cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"获取 WLAN 密码失败", L"Failed to retrieve WLAN password")));
                    }
                    if (root_widget_) {
                        root_widget_->ArrangeHotspotEditInputs();
                        root_widget_->Invalidate();
                    }
                    return;
                }
                wifi_secret_result_ = std::move(res);
                if (!wifi_secret_result_.is_enterprise &&
                    (wifi_secret_result_.is_open || !wifi_secret_result_.password.empty())) {
                    const std::string ssid_utf8 =
                        os::FileSystemUtils::WideToUtf8(wifi_secret_result_.ssid);
                    const std::string pwd_utf8 =
                        os::FileSystemUtils::WideToUtf8(wifi_secret_result_.password);
                    const std::string auth_ascii =
                        os::FileSystemUtils::WideToUtf8(wifi_secret_result_.auth_type);
                    const std::string payload = FormatWifiQrPayloadUtf8(
                        ssid_utf8, pwd_utf8, auth_ascii, wifi_secret_result_.is_hidden);
                    wifi_qr_matrix_ = EncodeQrCodeUtf8(payload);
                } else {
                    wifi_qr_matrix_ = {};
                }
                if (root_widget_) {
                    root_widget_->Invalidate();
                }
            };
            if (bus != nullptr) {
                bus->PostCallbackToMainThread(std::move(finish));
            }
        });
}

void SettingsDialogWindow::OpenProxyEditModal() {
    if (!root_widget_) {
        return;
    }
    root_widget_->OpenTextPromptModal(OverlayModalKind::ProxyEditPrompt, proxy_snapshot_.server, 128);
}

void SettingsDialogWindow::CommitProxyEditFromModal(const std::wstring& server_text) {
    std::wstring trimmed = server_text;
    while (!trimmed.empty() && std::iswspace(trimmed.front())) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::iswspace(trimmed.back())) trimmed.pop_back();

    std::wstring reason;
    if (!os::ValidateProxyServerAddress(trimmed, reason, I18n::IsEnglish())) {
        prompt_modal_error_ = std::move(reason);
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        return;
    }

    os::SystemProxySnapshot next = proxy_snapshot_;
    next.server = trimmed;
    next.enabled = !trimmed.empty();
    if (!os::ApplySystemProxy(next)) {
        prompt_modal_error_ = std::wstring(TrZhEn(
            L"保存系统代理失败", L"Failed to save system proxy"));
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        return;
    }
    proxy_snapshot_ = os::QuerySystemProxy();
    if (root_widget_) {
        root_widget_->CloseActiveModal();
        root_widget_->RebuildRows();
    }
    ShowToastInfo(std::wstring(
        proxy_snapshot_.enabled
            ? TrZhEn(L"系统代理已启用", L"System proxy enabled")
            : TrZhEn(L"系统代理已关闭", L"System proxy disabled")));
}

void SettingsDialogWindow::OpenProxyBypassModal() {
    if (!root_widget_) {
        return;
    }
    root_widget_->OpenTextPromptModal(OverlayModalKind::ProxyBypassPrompt, proxy_snapshot_.bypass_list, 512);
}

void SettingsDialogWindow::CommitProxyBypassFromModal(const std::wstring& bypass_text) {
    std::wstring trimmed = bypass_text;
    while (!trimmed.empty() && std::iswspace(trimmed.front())) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::iswspace(trimmed.back())) trimmed.pop_back();

    for (wchar_t ch : trimmed) {
        if (ch < 0x20 || ch == L'"') {
            prompt_modal_error_ = std::wstring(TrZhEn(
                L"绕过列表包含无效字符。", L"Bypass list contains invalid characters."));
            if (root_widget_) root_widget_->Invalidate();
            return;
        }
    }

    os::SystemProxySnapshot next = proxy_snapshot_;
    next.bypass_list = trimmed;
    if (!os::ApplySystemProxy(next)) {
        prompt_modal_error_ = std::wstring(TrZhEn(
            L"保存绕过列表失败", L"Failed to save bypass list"));
        if (root_widget_) root_widget_->Invalidate();
        return;
    }
    proxy_snapshot_ = os::QuerySystemProxy();
    if (root_widget_) {
        root_widget_->CloseActiveModal();
        root_widget_->RebuildRows();
    }
    ShowToastInfo(std::wstring(TrZhEn(L"代理绕过列表已更新", L"Proxy bypass list updated")));
}

void SettingsDialogWindow::OpenProxyPacModal() {
    if (!root_widget_) {
        return;
    }
    root_widget_->OpenTextPromptModal(OverlayModalKind::ProxyPacPrompt, proxy_snapshot_.pac_url, 512);
}

void SettingsDialogWindow::CommitProxyPacFromModal(const std::wstring& pac_text) {
    std::wstring trimmed = pac_text;
    while (!trimmed.empty() && std::iswspace(trimmed.front())) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::iswspace(trimmed.back())) trimmed.pop_back();

    std::wstring reason;
    if (!os::ValidatePacUrl(trimmed, reason, I18n::IsEnglish())) {
        prompt_modal_error_ = std::move(reason);
        if (root_widget_) root_widget_->Invalidate();
        return;
    }

    os::SystemProxySnapshot next = proxy_snapshot_;
    next.pac_url = trimmed;
    next.pac_enabled = !trimmed.empty();
    if (!os::ApplySystemProxy(next)) {
        prompt_modal_error_ = std::wstring(TrZhEn(
            L"保存 PAC 脚本失败", L"Failed to save PAC script"));
        if (root_widget_) root_widget_->Invalidate();
        return;
    }
    proxy_snapshot_ = os::QuerySystemProxy();
    if (root_widget_) {
        root_widget_->CloseActiveModal();
        root_widget_->RebuildRows();
    }
    ShowToastInfo(std::wstring(
        proxy_snapshot_.pac_enabled
            ? TrZhEn(L"PAC 脚本已应用", L"PAC script saved")
            : TrZhEn(L"已清除 PAC 脚本", L"PAC script cleared")));
}

void SettingsDialogWindow::RefreshAdapterDetailsAsync(const std::wstring& adapter_guid, bool force) {
    if (adapter_guid.empty() || ctx_.eventBus == nullptr) {
        return;
    }
    if (!force) {
        if (adapter_details_inflight_guid_ == adapter_guid) {
            return;
        }
        if (adapter_details_queried_guid_ == adapter_guid &&
            expanded_adapter_details_.adapter_guid == adapter_guid) {
            return;
        }
    }
    const uint64_t req_seq = ++adapter_details_seq_;
    adapter_details_inflight_guid_ = adapter_guid;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    std::thread([this, weak_alive, bus, adapter_guid, req_seq]() {
        os::AdapterNetDetails det = os::QueryAdapterNetDetails(adapter_guid);
        bus->PostCallbackToMainThread([this, weak_alive, adapter_guid, req_seq, det = std::move(det)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            if (req_seq != adapter_details_seq_) {
                return;
            }
            adapter_details_inflight_guid_.clear();
            adapter_details_queried_guid_ = adapter_guid;
            if (expanded_adapter_guid_ == adapter_guid) {
                expanded_adapter_details_ = std::move(det);
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Network && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    }).detach();
}

void SettingsDialogWindow::RequestSetAdapterNetworkCategory(
    const std::wstring& adapter_guid,
    os::WifiNetworkCategory target) {
    if (net_category_busy_ || adapter_guid.empty() || ctx_.eventBus == nullptr) {
        return;
    }
    net_category_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    std::thread([this, weak_alive, bus, adapter_guid, target]() {
        bool uac_cancelled = false;
        const bool ok = os::ApplyAdapterNetworkCategory(adapter_guid, target, uac_cancelled);
        os::AdapterNetDetails refreshed{};
        if (ok) {
            for (const DWORD delay_ms : {150u, 300u, 450u}) {
                ::Sleep(delay_ms);
                refreshed = os::QueryAdapterNetDetails(adapter_guid);
                if (refreshed.valid && refreshed.network_category == target) {
                    break;
                }
            }
        }
        bus->PostCallbackToMainThread(
            [this, weak_alive, adapter_guid, ok, uac_cancelled, refreshed = std::move(refreshed)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                net_category_busy_ = false;
                if (ok) {
                    if (refreshed.valid && expanded_adapter_guid_ == adapter_guid) {
                        expanded_adapter_details_ = std::move(refreshed);
                        adapter_details_queried_guid_ = adapter_guid;
                    }
                    if (ctx_.radioService != nullptr) {
                        ctx_.radioService->RefreshConnectionDetailsAsync();
                    }
                } else if (!uac_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"切换网络配置文件类型失败", L"Failed to change network profile")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    }).detach();
}

void SettingsDialogWindow::RequestApplyAdapterIpConfig(
    const std::wstring& adapter_guid,
    uint32_t if_index,
    bool is_wifi,
    bool dhcp,
    const std::wstring& ipv4,
    const std::wstring& mask,
    const std::wstring& gateway) {
    if (net_edit_busy_ || if_index == 0 || ctx_.eventBus == nullptr) {
        return;
    }
    net_edit_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, adapter_guid, if_index, is_wifi, dhcp, ipv4, mask, gateway, is_en]() {
        bool uac_cancelled = false;
        std::wstring err;
        const bool ok = os::ApplyAdapterIpConfig(
            if_index, dhcp, ipv4, mask, gateway, uac_cancelled, err, is_en);
        os::AdapterNetDetails refreshed{};
        if (ok) {
            ::Sleep(400);
            refreshed = os::QueryAdapterNetDetails(adapter_guid);
        }
        bus->PostCallbackToMainThread(
            [this, weak_alive, adapter_guid, dhcp, ok, uac_cancelled, err = std::move(err),
             refreshed = std::move(refreshed), is_wifi]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                net_edit_busy_ = false;
                if (ok) {
                    const bool static_needs_dns =
                        (!dhcp && refreshed.valid && refreshed.dns_dhcp_enabled && refreshed.dns_display.empty());
                    if (refreshed.valid && expanded_adapter_guid_ == adapter_guid) {
                        expanded_adapter_details_ = std::move(refreshed);
                        adapter_details_queried_guid_ = adapter_guid;
                    }
                    if (root_widget_) root_widget_->ExitNetIpDnsEditMode(false);
                    if (ctx_.radioService != nullptr) {
                        ctx_.radioService->RequestRefreshAsync();
                        if (is_wifi) ctx_.radioService->RefreshConnectionDetailsAsync();
                    }
                    ShowToastInfo(static_needs_dns
                        ? std::wstring(TrZhEn(
                              L"IP 设置已应用（手动 IP 模式下请同时配置 DNS）",
                              L"IP settings saved (configure DNS servers for static IP)"))
                        : std::wstring(TrZhEn(L"IP 设置已应用", L"IP settings saved")));
                } else if (!uac_cancelled) {
                    const std::wstring msg = !err.empty()
                        ? std::move(err)
                        : std::wstring(TrZhEn(L"应用 IP 设置失败", L"Failed to apply IP settings"));
                    if (net_edit_mode_ == NetEditMode::Ip && net_edit_adapter_guid_ == adapter_guid &&
                        is_visible_ && active_tab_ == NavTab::Network) {
                        net_edit_error_ = msg;
                    } else {
                        ShowToastWarning(msg);
                    }
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    }).detach();
}

void SettingsDialogWindow::RequestApplyAdapterDnsConfig(
    const std::wstring& adapter_guid,
    uint32_t if_index,
    bool is_wifi,
    bool dhcp,
    const std::wstring& dns1,
    const std::wstring& dns2) {
    if (net_edit_busy_ || if_index == 0 || ctx_.eventBus == nullptr) {
        return;
    }
    net_edit_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, adapter_guid, if_index, is_wifi, dhcp, dns1, dns2, is_en]() {
        bool uac_cancelled = false;
        std::wstring err;
        const bool ok = os::ApplyAdapterDnsConfig(
            if_index, dhcp, dns1, dns2, uac_cancelled, err, is_en);
        os::AdapterNetDetails refreshed{};
        if (ok) {
            ::Sleep(300);
            refreshed = os::QueryAdapterNetDetails(adapter_guid);
        }
        bus->PostCallbackToMainThread(
            [this, weak_alive, adapter_guid, ok, uac_cancelled, err = std::move(err),
             refreshed = std::move(refreshed), is_wifi]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                net_edit_busy_ = false;
                if (ok) {
                    if (refreshed.valid && expanded_adapter_guid_ == adapter_guid) {
                        expanded_adapter_details_ = std::move(refreshed);
                        adapter_details_queried_guid_ = adapter_guid;
                    }
                    if (root_widget_) root_widget_->ExitNetIpDnsEditMode(false);
                    if (ctx_.radioService != nullptr) {
                        ctx_.radioService->RequestRefreshAsync();
                        if (is_wifi) ctx_.radioService->RefreshConnectionDetailsAsync();
                    }
                    ShowToastInfo(std::wstring(TrZhEn(L"DNS 设置已应用", L"DNS settings saved")));
                } else if (!uac_cancelled) {
                    const std::wstring msg = !err.empty()
                        ? std::move(err)
                        : std::wstring(TrZhEn(L"应用 DNS 设置失败", L"Failed to apply DNS settings"));
                    if (net_edit_mode_ == NetEditMode::Dns && net_edit_adapter_guid_ == adapter_guid &&
                        is_visible_ && active_tab_ == NavTab::Network) {
                        net_edit_error_ = msg;
                    } else {
                        ShowToastWarning(msg);
                    }
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    }).detach();
}

void SettingsDialogWindow::RefreshVpnEntriesAsync() {
    if (ctx_.eventBus == nullptr) {
        return;
    }
    const uint64_t req_seq = ++vpn_query_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    auto run_query = [this, weak_alive, bus, req_seq]() {
        auto entries = os::QueryVpnEntries();
        bus->PostCallbackToMainThread([this, weak_alive, req_seq, entries = std::move(entries)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            if (req_seq != vpn_query_seq_) {
                return;
            }
            vpn_loaded_ = true;
            vpn_refreshed_at_ = std::chrono::steady_clock::now();
            if (vpn_entries_ != entries) {
                vpn_entries_ = std::move(entries);
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            }
        });
    };
    if (ctx_.threadPool != nullptr) {
        ctx_.threadPool->SubmitMta(std::move(run_query));
    } else {
        std::thread(std::move(run_query)).detach();
    }
}

void SettingsDialogWindow::RequestToggleVpnConnection(
    const std::wstring& entry_name,
    const std::wstring& pbk_path,
    bool connect) {
    if (entry_name.empty() || !vpn_busy_name_.empty() || ctx_.eventBus == nullptr) {
        return;
    }
    vpn_busy_name_ = entry_name;
    vpn_busy_connecting_ = connect;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const HWND owner_hwnd = GetHwnd();
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, entry_name, pbk_path, connect, owner_hwnd, is_en]() {
        std::wstring err;
        const bool ok = connect
            ? os::ConnectVpnEntry(entry_name, pbk_path, owner_hwnd, err, is_en)
            : os::DisconnectVpnEntry(entry_name, err, is_en, pbk_path);
        auto entries = os::QueryVpnEntries();
        bus->PostCallbackToMainThread(
            [this, weak_alive, entry_name, connect, ok, err = std::move(err),
             entries = std::move(entries)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (vpn_busy_name_ == entry_name) {
                    vpn_busy_name_.clear();
                }
                ++vpn_query_seq_;
                vpn_entries_ = std::move(entries);
                if (!ok && !err.empty()) {
                    ShowToastWarning(std::move(err));
                } else if (ok) {
                    ShowToastInfo(connect
                        ? std::wstring(TrZhEn(L"VPN 已连接", L"VPN connected"))
                        : std::wstring(TrZhEn(L"VPN 已断开", L"VPN disconnected")));
                }
                if (ctx_.radioService != nullptr) {
                    ctx_.radioService->RequestRefreshAsync();
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    }).detach();
}

void SettingsDialogWindow::RequestCreateVpnEntry(const os::VpnCreateRequest& req) {
    if (vpn_create_busy_ || ctx_.eventBus == nullptr) {
        return;
    }
    vpn_create_busy_ = true;
    vpn_add_error_.clear();
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, req, is_en]() {
        std::wstring err;
        const bool ok = os::CreateVpnEntry(req, err, is_en);
        auto entries = ok ? os::QueryVpnEntries() : std::vector<os::VpnEntry>{};
        bus->PostCallbackToMainThread(
            [this, weak_alive, ok, err = std::move(err), entries = std::move(entries)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                vpn_create_busy_ = false;
                if (ok) {
                    ++vpn_query_seq_;
                    vpn_entries_ = std::move(entries);
                    if (root_widget_) root_widget_->ExitVpnAddMode(false);
                    ShowToastInfo(std::wstring(TrZhEn(L"已添加 VPN 连接", L"VPN connection added")));
                } else {
                    const std::wstring msg = !err.empty()
                        ? std::move(err)
                        : std::wstring(TrZhEn(L"添加 VPN 失败", L"Failed to add VPN"));
                    if (vpn_adding_ && is_visible_ && active_tab_ == NavTab::Network) {
                        vpn_add_error_ = msg;
                    } else {
                        ShowToastWarning(msg);
                    }
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    }).detach();
}

void SettingsDialogWindow::ExecuteConfirmedVpnDelete() {
    const std::wstring name = vpn_pending_delete_name_;
    const std::wstring pbk = vpn_pending_delete_pbk_;
    vpn_pending_delete_name_.clear();
    vpn_pending_delete_pbk_.clear();
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    if (name.empty() || ctx_.eventBus == nullptr) {
        return;
    }
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, name, pbk, is_en]() {
        bool uac_cancelled = false;
        std::wstring err;
        const bool ok = os::DeleteVpnEntry(name, pbk, uac_cancelled, err, is_en);
        auto entries = os::QueryVpnEntries();
        bus->PostCallbackToMainThread(
            [this, weak_alive, ok, uac_cancelled, err = std::move(err), entries = std::move(entries)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                ++vpn_query_seq_;
                vpn_entries_ = std::move(entries);
                if (ok) {
                    ShowToastInfo(std::wstring(TrZhEn(L"已删除 VPN 连接", L"VPN connection deleted")));
                } else if (!uac_cancelled) {
                    ShowToastWarning(!err.empty()
                        ? std::move(err)
                        : std::wstring(TrZhEn(L"删除 VPN 连接失败", L"Failed to delete VPN connection")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Network && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    }).detach();
}

void SettingsDialogWindow::RequestOpenVpnProperties(
    const std::wstring& entry_name,
    const std::wstring& pbk_path) {
    if (vpn_props_busy_ || entry_name.empty() || ctx_.eventBus == nullptr) {
        return;
    }
    vpn_props_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const HWND owner_hwnd = GetHwnd();
    std::thread([this, weak_alive, bus, entry_name, pbk_path, owner_hwnd]() {
        (void)os::OpenVpnPropertiesDialog(owner_hwnd, entry_name, pbk_path);
        auto entries = os::QueryVpnEntries();
        bus->PostCallbackToMainThread([this, weak_alive, entries = std::move(entries)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            vpn_props_busy_ = false;
            ++vpn_query_seq_;
            vpn_entries_ = std::move(entries);
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Network && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    }).detach();
}

void SettingsDialogWindow::RequestFlushDnsCache() {
    std::wstring err;
    if (os::FlushDnsResolverCache(err, I18n::IsEnglish())) {
        ShowToastInfo(std::wstring(TrZhEn(L"已清除 DNS 缓存", L"DNS cache flushed")));
    } else {
        ShowToastWarning(!err.empty()
            ? std::move(err)
            : std::wstring(TrZhEn(L"清除 DNS 缓存失败", L"Failed to flush DNS cache")));
    }
}

void SettingsDialogWindow::ExecuteConfirmedNetResetStack() {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    if (net_reset_busy_ || ctx_.eventBus == nullptr) {
        return;
    }
    net_reset_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, is_en]() {
        bool uac_cancelled = false;
        std::wstring err;
        const bool ok = os::ResetNetworkStack(uac_cancelled, err, is_en);
        bus->PostCallbackToMainThread([this, weak_alive, ok, uac_cancelled, err = std::move(err)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            net_reset_busy_ = false;
            if (ok) {
                ShowToastInfo(std::wstring(TrZhEn(
                    L"网络协议栈已重置，建议重启生效",
                    L"Network stack reset; restart recommended")));
            } else if (!uac_cancelled) {
                ShowToastWarning(!err.empty()
                    ? std::move(err)
                    : std::wstring(TrZhEn(L"重置网络协议栈失败", L"Failed to reset network stack")));
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Network && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    }).detach();
}

void SettingsDialogWindow::ExecuteConfirmedNetResetFull() {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    if (net_reset_busy_ || ctx_.eventBus == nullptr) {
        return;
    }
    net_reset_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    const bool is_en = I18n::IsEnglish();
    std::thread([this, weak_alive, bus, is_en]() {
        bool uac_cancelled = false;
        std::wstring err;
        const bool ok = os::ResetNetworkFull(uac_cancelled, err, is_en);
        bus->PostCallbackToMainThread([this, weak_alive, ok, uac_cancelled, err = std::move(err)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            net_reset_busy_ = false;
            if (ok) {
                if (is_visible_ && mode_ == DialogMode::FullSettings && root_widget_) {
                    SetActiveModal(OverlayModalKind::NetRebootConfirm);
                    root_widget_->SetColorPickerInputsVisible(false);
                    root_widget_->ArrangeHotspotEditInputs();
                    root_widget_->RebuildRows();
                    root_widget_->RequestFocus();
                    root_widget_->Invalidate();
                } else {
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"网络重置已完成，请重启电脑",
                        L"Network reset complete; please restart")));
                }
                return;
            } else if (!uac_cancelled) {
                ShowToastWarning(!err.empty()
                    ? std::move(err)
                    : std::wstring(TrZhEn(L"网络重置失败", L"Network reset failed")));
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Network && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    }).detach();
}

void SettingsDialogWindow::ExecuteConfirmedNetReboot() {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    HideDialog(true);
    (void)os::PowerAndSession::RestartSystem(false);
}

} // namespace liteshell::modules
