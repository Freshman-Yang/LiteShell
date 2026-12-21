#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::ShowDefenderCpuLoadMenu(uint8_t current_pct, const RectI& anchor_px) {
    if (!owner_) return;
    std::vector<ui::PopupMenuItem> items;
    constexpr std::array<uint8_t, 7> kPresets = {5, 10, 20, 30, 50, 75, 100};
    for (uint8_t pct : kPresets) {
        ui::PopupMenuItem it{};
        it.label = (pct == 50)
            ? std::wstring(TrZhEn(L"50%（默认）", L"50% (Default)"))
            : std::format(L"{}%", pct);
        it.icon = (pct == current_pct) ? core::FluentIconGlyph::CheckMark
                                       : core::FluentIconGlyph::None;
        it.on_invoke = [dlg = owner_, pct]() {
            if (dlg) {
                dlg->UpdateDefenderPrefsDraft([pct](SettingsDialogWindow::DefenderPrefsDraft& d) {
                    d.scan_avg_cpu_load_factor = pct;
                });
            }
        };
        items.push_back(std::move(it));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::SettingsRootWidget::ShowDefenderSamplesConsentMenu(uint8_t current_mode, const RectI& anchor_px) {
    if (!owner_) return;
    struct Opt {
        uint8_t val;
        std::wstring_view zh;
        std::wstring_view en;
    };
    constexpr std::array<Opt, 4> kOpts = {{
        {1, L"自动发送安全样本", L"Send safe samples automatically"},
        {0, L"总是提示", L"Always prompt"},
        {2, L"从不发送", L"Never send"},
        {3, L"自动发送所有样本", L"Send all samples automatically"},
    }};
    std::vector<ui::PopupMenuItem> items;
    for (const auto& opt : kOpts) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(TrZhEn(opt.zh, opt.en));
        it.icon = (opt.val == current_mode) ? core::FluentIconGlyph::CheckMark
                                            : core::FluentIconGlyph::None;
        const uint8_t val = opt.val;
        it.on_invoke = [dlg = owner_, val]() {
            if (dlg) {
                dlg->UpdateDefenderPrefsDraft([val](SettingsDialogWindow::DefenderPrefsDraft& d) {
                    d.submit_samples_consent = val;
                });
            }
        };
        items.push_back(std::move(it));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::SettingsRootWidget::BuildPrivacySection() {
    if (!owner_->privacy_consent_loaded_ && !owner_->privacy_consent_loading_) {
        owner_->RefreshPrivacyConsentAsync();
    }
    os::PrivacyRecentSnapshot recent_snap{};
    if (owner_->ctx_.privacyService != nullptr) {
        owner_->privacy_usage_ = owner_->ctx_.privacyService->GetUsageSnapshot();
        recent_snap = owner_->ctx_.privacyService->GetRecentSnapshot();
    }

    const auto& consent = owner_->privacy_consent_;
    const auto& usage = owner_->privacy_usage_;
    const bool busy = owner_->privacy_op_busy_;

    AddSectionHeader(std::wstring(TrZhEn(L"隐私权限", L"Privacy permissions")));

    auto format_active_apps = [](const std::vector<os::PrivacyActiveApp>& apps,
                                 size_t max_items) -> std::wstring {
        std::wstring out;
        const size_t n = (std::min)(apps.size(), max_items);
        for (size_t i = 0; i < n; ++i) {
            if (i > 0) {
                out += I18n::IsEnglish() ? L", " : L"、";
            }
            out += apps[i].display_name;
        }
        if (apps.size() > n) {
            out += I18n::IsEnglish()
                       ? std::format(L" +{} more", apps.size() - n)
                       : ZhUiStr(std::format(L" 等 {} 个", apps.size()));
        }
        return out;
    };

    auto is_allowed = [](os::PrivacyConsentValue v) noexcept -> bool {
        return v == os::PrivacyConsentValue::Allow;
    };

    struct CapUiSpec {
        os::PrivacyCapability cap;
        core::FluentIconGlyph icon;
        std::wstring_view title_zh;
        std::wstring_view title_en;
    };

    const std::array<CapUiSpec, 3> kSpecs = {{
        {os::PrivacyCapability::Location, core::FluentIconGlyph::Location, L"位置", L"Location"},
        {os::PrivacyCapability::Microphone, core::FluentIconGlyph::Microphone, L"麦克风", L"Microphone"},
        {os::PrivacyCapability::Camera, core::FluentIconGlyph::Camera, L"摄像头", L"Camera"},
    }};

    for (size_t idx = 0; idx < kSpecs.size(); ++idx) {
        const auto& spec = kSpecs[idx];
        const auto& cap_consent = consent.Get(spec.cap);
        const auto& active_apps = usage.ActiveApps(spec.cap);
        const bool active = !active_apps.empty();
        const bool sys_on = is_allowed(cap_consent.system_global);
        const bool usr_on = is_allowed(cap_consent.user_global);
        const bool np_on = is_allowed(cap_consent.non_packaged);

        const bool mic_has_endpoint =
            (spec.cap == os::PrivacyCapability::Microphone &&
             owner_->ctx_.audioService != nullptr &&
             owner_->ctx_.audioService->HasCaptureEndpoint());
        const bool mic_muted =
            mic_has_endpoint && owner_->ctx_.audioService->IsMicMuted();

        // Master Row: inline device-wide toggle + click row body to expand MSIX & desktop switches
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.row_clickable = true;
            r.row_expanded = privacy_cap_expanded_[idx];
            r.on_row_click = [this, idx]() {
                privacy_cap_expanded_[idx] = !privacy_cap_expanded_[idx];
                RebuildRows();
            };
            r.leading_icon =
                (spec.cap == os::PrivacyCapability::Microphone && mic_muted)
                    ? core::FluentIconGlyph::MicOff
                    : spec.icon;
            r.leading_icon_accent = active;
            r.requires_elevation = true;
            r.title = std::wstring(TrZhEn(spec.title_zh, spec.title_en));

            if (active) {
                r.badge_text = std::wstring(TrZhEn(L"正在使用", L"In use"));
                r.badge_tone = 1u;
                r.subtitle = format_active_apps(active_apps, 2);
                if (mic_muted) {
                    r.subtitle += I18n::IsEnglish() ? L" · Muted"
                                                    : ZhUiStr(L" · 已静音");
                }
            } else if (owner_->privacy_consent_loading_ && !owner_->privacy_consent_loaded_) {
                r.badge_text = std::wstring(TrZhEn(L"查询中", L"Loading"));
                r.badge_tone = 4u;
            } else if (!cap_consent.queried) {
                r.badge_text = std::wstring(TrZhEn(L"不可用", L"Unavailable"));
                r.badge_tone = 4u;
            } else if (cap_consent.system_locked_by_policy) {
                r.subtitle = std::wstring(TrZhEn(L"受系统策略锁定", L"Managed by policy"));
            } else if (mic_muted) {
                r.subtitle = std::wstring(TrZhEn(L"已静音", L"Muted"));
            }

            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
            r.toggle_on = sys_on;
            r.enabled = cap_consent.queried && !busy && !cap_consent.system_locked_by_policy;
            const auto cap_val = spec.cap;
            r.on_toggle = [this, cap_val](bool next_allow) {
                if (owner_) {
                    owner_->SetPrivacySystemGlobalAsync(cap_val, next_allow);
                }
            };
            rows_.push_back(std::move(r));
        }

        if (!privacy_cap_expanded_[idx]) {
            continue;
        }

        // Active apps detail when >1 app is using this capability simultaneously
        if (active && active_apps.size() > 1) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.is_child_row = true;
            r.height_dip = kCardRowCompactHeightDip;
            r.title = std::wstring(TrZhEn(L"活跃进程", L"Active apps"));
            r.subtitle = format_active_apps(active_apps, 6);
            r.badge_text = std::to_wstring(active_apps.size());
            r.badge_tone = 1u;
            rows_.push_back(std::move(r));
        }

        // Hardware microphone mute (instant, Medium-IL, no UAC)
        if (mic_has_endpoint) {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.is_child_row = true;
            r.height_dip = kCardRowCompactHeightDip;
            r.title = std::wstring(TrZhEn(L"麦克风静音", L"Mute microphone"));
            r.toggle_on = mic_muted;
            r.enabled = true;
            r.on_toggle = [this](bool next_muted) {
                if (!owner_ || !owner_->ctx_.audioService) {
                    return;
                }
                (void)owner_->ctx_.audioService->SetMicMuted(next_muted);
                if (owner_->ctx_.eventBus) {
                    owner_->ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
                }
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // MSIX / Store packaged app toggles
        for (const auto& app : cap_consent.app_consents) {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.is_child_row = true;
            r.requires_elevation = consent.app_writes_require_elevation;
            r.title = app.display_name.empty() ? app.package_family_name : app.display_name;
            if (app.locked_by_policy) {
                r.subtitle = std::wstring(TrZhEn(L"受系统策略锁定", L"Managed by policy"));
            } else if (app.value == os::PrivacyConsentValue::Prompt) {
                r.subtitle = std::wstring(TrZhEn(L"使用时询问", L"Ask when used"));
            }
            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
            r.toggle_on = (app.value == os::PrivacyConsentValue::Allow);
            r.enabled = cap_consent.queried && sys_on && !busy && !app.locked_by_policy;
            const auto cap_val = spec.cap;
            const std::wstring pfn = app.package_family_name;
            r.on_toggle = [this, cap_val, pfn](bool next_allow) {
                if (owner_) {
                    owner_->SetPrivacyAppConsentAsync(cap_val, pfn, next_allow);
                }
            };
            rows_.push_back(std::move(r));
        }

        // Desktop apps (NonPackaged Win32) switch
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.is_child_row = true;
            r.title = std::wstring(TrZhEn(L"允许桌面应用访问", L"Let desktop apps access"));
            if (cap_consent.non_packaged_locked_by_policy) {
                r.subtitle = std::wstring(TrZhEn(L"受系统策略锁定", L"Managed by policy"));
            } else if (!consent.user_writes_allowed) {
                r.subtitle = std::wstring(TrZhEn(L"仅系统设置可更改", L"Change in Windows Settings"));
            }
            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
            r.toggle_on = np_on;
            r.enabled = cap_consent.queried && sys_on && usr_on && !busy &&
                        consent.user_writes_allowed && !cap_consent.non_packaged_locked_by_policy;
            const auto cap_val = spec.cap;
            r.on_toggle = [this, cap_val](bool next_allow) {
                if (owner_) {
                    owner_->SetPrivacyNonPackagedAsync(cap_val, next_allow);
                }
            };
            rows_.push_back(std::move(r));
        }

        // Recent activity (in-memory only; hidden when empty)
        const auto& recent_apps = recent_snap.RecentApps(spec.cap);
        if (!recent_apps.empty()) {
            SettingRow hdr{};
            hdr.kind = RowKind::ActionPair;
            hdr.is_child_row = true;
            hdr.secondary_title = true;
            hdr.height_dip = 36.0f;
            hdr.title = std::wstring(TrZhEn(L"最近活动", L"Recent activity"));
            rows_.push_back(std::move(hdr));

            for (const auto& rec : recent_apps) {
                SettingRow rr{};
                rr.kind = RowKind::ActionPair;
                rr.is_child_row = true;
                rr.height_dip = 36.0f;
                rr.title = rec.display_name;
                if (rec.is_active) {
                    rr.badge_text = std::wstring(TrZhEn(L"正在使用", L"In use"));
                    rr.badge_tone = 1u;
                }
                rr.right_meta_text = std::format(
                    L"{:02}/{:02} {:02}:{:02}",
                    rec.last_seen_local.wMonth,
                    rec.last_seen_local.wDay,
                    rec.last_seen_local.wHour,
                    rec.last_seen_local.wMinute);
                rows_.push_back(std::move(rr));
            }
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::BuildSecurityTab() {
    BuildPrivacySection();

    if (!owner_->defender_status_loaded_ && !owner_->defender_status_loading_) {
        owner_->RefreshDefenderStatusAsync();
    }

    const bool has_defender = os::IsDefenderAvailable();
    const auto& st = owner_->defender_status_;
    const auto& adm = owner_->defender_admin_;
    const bool busy = owner_->defender_op_busy_ || owner_->defender_scan_running_;
    const bool third_party_takeover = st.third_party_av_detected;
    const bool show_av_section = has_defender || third_party_takeover;
    const bool defender_interactive = owner_->IsDefenderInteractive();
    const bool defender_disabled = !defender_interactive;
    const bool defender_passive =
        defender_interactive && third_party_takeover &&
        (st.operating_mode == os::DefenderOperatingMode::Passive);

    auto contains_icase = [](std::wstring_view haystack, std::wstring_view needle) noexcept -> bool {
        if (needle.empty()) return true;
        if (haystack.size() < needle.size()) return false;
        for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
            bool eq = true;
            for (size_t j = 0; j < needle.size(); ++j) {
                if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                    eq = false;
                    break;
                }
            }
            if (eq) return true;
        }
        return false;
    };

    auto format_action_label = [](uint8_t action_id, bool is_active) -> std::wstring_view {
        if (is_active) return TrZhEn(L"活跃威胁", L"Active");
        switch (action_id) {
            case 1:  return TrZhEn(L"已清除", L"Cleaned");
            case 2:  return TrZhEn(L"已隔离", L"Quarantined");
            case 3:  return TrZhEn(L"已删除", L"Removed");
            case 6:  return TrZhEn(L"已允许", L"Allowed");
            case 10: return TrZhEn(L"已阻止", L"Blocked");
            default: return TrZhEn(L"已记录", L"Logged");
        }
    };

    auto format_samples_label = [](uint8_t mode) -> std::wstring_view {
        switch (mode) {
            case 0:  return TrZhEn(L"总是提示", L"Always prompt");
            case 1:  return TrZhEn(L"自动发送安全样本", L"Send safe samples");
            case 2:  return TrZhEn(L"从不发送", L"Never send");
            case 3:  return TrZhEn(L"自动发送所有样本", L"Send all samples");
            default: return TrZhEn(L"默认", L"Default");
        }
    };

    // --------------------------------------------------------------------
    // Group 1: Protection overview & on-demand scans
    // Hidden when Microsoft Defender is absent and no 3rd-party AV is registered in WSC.
    // --------------------------------------------------------------------
    if (show_av_section) {
    AddSectionHeader(
        std::wstring(TrZhEn(L"病毒与威胁防护", L"Virus & threat protection")));

    // Top InfoBar: Active Windows Security status alerts (placed directly under section header)
    if (!st.security_health_alerts.empty()) {
        auto format_pillar_name = [](os::SecurityHealthPillar pillar) -> std::wstring_view {
            using P = os::SecurityHealthPillar;
            switch (pillar) {
                case P::VirusAndThreat:     return TrZhEn(L"病毒与威胁防护", L"Virus & threat");
                case P::FirewallAndNetwork: return TrZhEn(L"防火墙与网络", L"Firewall & network");
                case P::DevicePerformance:  return TrZhEn(L"设备性能与运行状况", L"Device performance");
                case P::AppAndBrowser:      return TrZhEn(L"应用和浏览器控制", L"App & browser control");
                case P::AccountProtection:  return TrZhEn(L"账户保护", L"Account protection");
                case P::DeviceSecurity:     return TrZhEn(L"设备安全性", L"Device security");
                case P::DataProtection:     return TrZhEn(L"数据保护", L"Data protection");
                case P::OsProtection:       return TrZhEn(L"系统保护", L"OS protection");
                case P::WebProtection:      return TrZhEn(L"网页保护", L"Web protection");
                case P::PuaProtection:      return TrZhEn(L"应用保护", L"App protection");
                default:                    return TrZhEn(L"Windows 安全中心", L"Windows Security");
            }
        };

        auto describe_alert = [&](const os::SecurityHealthAlert& alert,
                                  std::wstring& out_title,
                                  std::wstring& out_detail) {
            const std::wstring_view pillar_name = format_pillar_name(alert.pillar);
            std::wstring_view sub_view;
            switch (alert.status_code) {
                // Device Security (HardwareShield)
                case 2004:
                    out_title = std::wstring(TrZhEn(L"内存完整性已关闭", L"Memory integrity is off"));
                    sub_view = TrZhEn(L"内核隔离未启用", L"Core isolation");
                    break;
                case 2038:
                    out_title = std::wstring(TrZhEn(L"内核堆栈保护已关闭", L"Hardware stack protection is off"));
                    sub_view = TrZhEn(L"内核隔离未启用", L"Core isolation");
                    break;
                case 2030:
                    out_title = std::wstring(TrZhEn(L"内核隔离保护已关闭", L"Core isolation is off"));
                    sub_view = TrZhEn(L"多项保护未启用", L"Multiple features off");
                    break;
                case 2032:
                    out_title = std::wstring(TrZhEn(L"本地安全机构保护已关闭", L"LSA protection is off"));
                    sub_view = TrZhEn(L"内核隔离未启用", L"Core isolation");
                    break;
                case 2000:
                    out_title = std::wstring(TrZhEn(L"安全启动已关闭", L"Secure Boot is off"));
                    sub_view = TrZhEn(L"UEFI 安全启动未启用", L"UEFI Secure Boot");
                    break;
                case 2048:
                case 2049:
                case 2052:
                case 2054:
                case 2059:
                case 2060:
                    out_title = std::wstring(TrZhEn(L"安全启动状态异常", L"Secure Boot needs attention"));
                    sub_view = TrZhEn(L"证书或固件更新警告", L"Certificate or firmware");
                    break;
                case 2009:
                case 2037:
                    out_title = std::wstring(TrZhEn(L"设备加密建议", L"Device encryption"));
                    sub_view = TrZhEn(L"建议备份恢复密钥", L"Backup recovery key");
                    break;
                case 2024:
                case 2042:
                    out_title = std::wstring(TrZhEn(L"安全处理器 (TPM) 异常", L"TPM needs attention"));
                    sub_view = TrZhEn(L"安全芯片状态警告", L"Security processor");
                    break;
                case 2026:
                    out_title = std::wstring(TrZhEn(L"固件保护已关闭", L"Firmware protection is off"));
                    sub_view = TrZhEn(L"System Guard 未启用", L"System Guard");
                    break;
                case 2014:
                case 2016:
                case 2018:
                case 2020:
                    out_title = std::wstring(TrZhEn(L"平台完整性异常", L"Platform resiliency alert"));
                    sub_view = TrZhEn(L"硬件启动状态警告", L"Boot health warning");
                    break;

                // Account Protection
                case 104:
                    out_title = std::wstring(TrZhEn(L"未登录 Microsoft 账户", L"Sign in with Microsoft account"));
                    sub_view = TrZhEn(L"系统账户建议", L"Account suggestion");
                    break;
                case 110:
                    out_title = std::wstring(TrZhEn(L"Microsoft 账户待验证", L"Verify Microsoft account"));
                    sub_view = TrZhEn(L"账户身份验证提醒", L"Verification needed");
                    break;
                case 113:
                    out_title = std::wstring(TrZhEn(L"建议设置 Windows Hello", L"Set up Windows Hello"));
                    sub_view = TrZhEn(L"快捷登录建议", L"Sign-in suggestion");
                    break;
                case 117:
                case 118:
                case 119:
                    out_title = std::wstring(TrZhEn(L"Windows Hello 异常", L"Windows Hello needs attention"));
                    sub_view = TrZhEn(L"登录选项需处理", L"Sign-in options");
                    break;

                // Virus & Threat Protection / PUA
                case 4:
                case 5:
                    out_title = std::wstring(TrZhEn(L"Defender 服务异常", L"Defender service stopped"));
                    sub_view = TrZhEn(L"防护引擎不可用", L"Engine unavailable");
                    break;
                case 6:
                case 22:
                    out_title = std::wstring(TrZhEn(L"检测到活跃威胁", L"Active threats detected"));
                    sub_view = TrZhEn(L"请在下方隔离区处理", L"Review in quarantine below");
                    break;
                case 7:
                    out_title = std::wstring(TrZhEn(L"实时保护已关闭", L"Real-time protection is off"));
                    sub_view = TrZhEn(L"可在下方设置中开启", L"Re-enable below");
                    break;
                case 8:
                case 13:
                case 14:
                    out_title = std::wstring(TrZhEn(L"建议执行病毒扫描", L"Virus scan recommended"));
                    sub_view = TrZhEn(L"定期安全检查", L"Scan due");
                    break;
                case 9:
                case 137:
                    out_title = std::wstring(TrZhEn(L"需要重启设备", L"Restart required"));
                    sub_view = TrZhEn(L"重启以完成安全操作", L"Finish security actions");
                    break;
                case 11:
                case 12:
                case 18:
                    out_title = std::wstring(TrZhEn(L"病毒定义库已过期", L"Definitions out of date"));
                    sub_view = TrZhEn(L"建议更新定义库", L"Update recommended");
                    break;
                case 15:
                    out_title = std::wstring(TrZhEn(L"云保护已关闭", L"Cloud protection is off"));
                    sub_view = TrZhEn(L"可在下方设置中开启", L"Re-enable below");
                    break;
                case 16:
                    out_title = std::wstring(TrZhEn(L"自动样本提交已关闭", L"Sample submission is off"));
                    sub_view = TrZhEn(L"可在下方设置中调整", L"Adjust below");
                    break;
                case 17:
                    out_title = std::wstring(TrZhEn(L"防篡改保护已关闭", L"Tamper protection is off"));
                    sub_view = TrZhEn(L"安全保护未启用", L"Protection disabled");
                    break;
                case 21:
                    out_title = std::wstring(TrZhEn(L"PUA 拦截已关闭", L"PUA blocking is off"));
                    sub_view = TrZhEn(L"可在下方设置中开启", L"Re-enable below");
                    break;

                // Third-party Antivirus (ThreatProtectionShield / WSC status codes)
                case 54:
                case 55:
                case 56:
                case 57:
                case 58:
                case 59:
                case 60:
                case 61:
                case 62:
                case 63:
                case 64:
                case 65:
                case 66:
                case 67:
                case 68:
                case 69:
                case 70:
                case 71:
                case 72:
                case 73:
                case 74:
                case 75:
                case 76:
                case 77:
                case 78:
                case 79:
                case 80:
                case 81:
                case 82:
                case 83:
                case 84:
                case 86:
                case 87:
                case 88:
                case 89:
                case 143: {
                    std::wstring_view av_name = alert.provider_name;
                    if (av_name.empty() &&
                        alert.status_code != 88u && alert.status_code != 89u &&
                        st.third_party_antivirus_products.size() == 1u &&
                        !st.third_party_antivirus_products.front().display_name.empty()) {
                        av_name = st.third_party_antivirus_products.front().display_name;
                    }
                    const std::wstring_view av_label = av_name.empty()
                        ? TrZhEn(L"第三方防毒软件", L"Third-party antivirus")
                        : av_name;
                    switch (alert.status_code) {
                        case 54:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} is turned off", av_label)
                                : ZhUiStr(std::format(L"{} 已关闭", av_label));
                            sub_view = TrZhEn(L"实时防毒防护未开启", L"Antivirus protection is off");
                            break;
                        case 55:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} has expired", av_label)
                                : ZhUiStr(std::format(L"{} 授权已过期", av_label));
                            sub_view = TrZhEn(L"请在防毒软件中续订或更新", L"Renew or update in app");
                            break;
                        case 56:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} definitions out of date", av_label)
                                : ZhUiStr(std::format(L"{} 病毒库已过期", av_label));
                            sub_view = TrZhEn(L"请在防毒软件中更新定义库", L"Update definitions in app");
                            break;
                        case 57:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} is snoozed", av_label)
                                : ZhUiStr(std::format(L"{} 防护已暂停", av_label));
                            sub_view = TrZhEn(L"实时防护已暂时关闭", L"Protection temporarily paused");
                            break;
                        case 58:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} expiring soon", av_label)
                                : ZhUiStr(std::format(L"{} 授权即将过期", av_label));
                            sub_view = TrZhEn(L"请及时检查防毒软件授权", L"Check subscription in app");
                            break;
                        case 59:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} recommends a scan", av_label)
                                : ZhUiStr(std::format(L"{} 建议执行扫描", av_label));
                            sub_view = TrZhEn(L"请在防毒软件中运行扫描", L"Run scan in antivirus app");
                            break;
                        case 60:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} requires a scan", av_label)
                                : ZhUiStr(std::format(L"{} 需要立即扫描", av_label));
                            sub_view = TrZhEn(L"防毒软件检测到需处理项", L"Action needed in antivirus app");
                            break;
                        case 61:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} settings need review", av_label)
                                : ZhUiStr(std::format(L"{} 建议检查防护设置", av_label));
                            sub_view = TrZhEn(L"部分防护选项建议调整", L"Review settings in app");
                            break;
                        case 62:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} settings require action", av_label)
                                : ZhUiStr(std::format(L"{} 防护设置异常", av_label));
                            sub_view = TrZhEn(L"关键防护设置需在软件中处理", L"Fix settings in app");
                            break;
                        case 63:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} update recommended", av_label)
                                : ZhUiStr(std::format(L"{} 建议更新病毒库", av_label));
                            sub_view = TrZhEn(L"有可用的防护或病毒库更新", L"Protection update available");
                            break;
                        case 64:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} update required", av_label)
                                : ZhUiStr(std::format(L"{} 需要更新病毒库", av_label));
                            sub_view = TrZhEn(L"请在防毒软件中立即更新", L"Update protection in app");
                            break;
                        case 65:
                        case 66:
                        case 67:
                        case 68:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} has recommended actions", av_label)
                                : ZhUiStr(std::format(L"{} 存在安全建议", av_label));
                            sub_view = TrZhEn(L"请检查扫描、设置或病毒库更新", L"Review scan, settings, or updates");
                            break;
                        case 86:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} has a warning", av_label)
                                : ZhUiStr(std::format(L"{} 存在安全警告", av_label));
                            sub_view = TrZhEn(L"请打开防毒软件查看详情", L"Open antivirus app for details");
                            break;
                        case 87:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} needs attention", av_label)
                                : ZhUiStr(std::format(L"{} 状态异常", av_label));
                            sub_view = TrZhEn(L"防护已关闭或存在异常，请在软件中处理", L"Protection off or action needed");
                            break;
                        case 88:
                            out_title = std::wstring(TrZhEn(
                                L"多个防毒软件存在安全警告",
                                L"Antivirus apps have warnings"));
                            sub_view = TrZhEn(L"请检查已安装的防毒软件状态", L"Check your antivirus apps");
                            break;
                        case 89:
                            out_title = std::wstring(TrZhEn(
                                L"多个防毒软件状态异常",
                                L"Antivirus apps need attention"));
                            sub_view = TrZhEn(L"请检查已安装的防毒软件状态", L"Check your antivirus apps");
                            break;
                        case 143:
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} status unknown", av_label)
                                : ZhUiStr(std::format(L"{} 状态未知", av_label));
                            sub_view = TrZhEn(L"无法确认防毒软件运行状态", L"Unable to verify antivirus status");
                            break;
                        default:
                            // 69..84: multi-subpillar error combinations
                            out_title = I18n::IsEnglish()
                                ? std::format(L"{} requires attention", av_label)
                                : ZhUiStr(std::format(L"{} 存在多项异常需处理", av_label));
                            sub_view = TrZhEn(L"请在防毒软件中检查扫描、设置或更新", L"Check scan, settings, or updates");
                            break;
                    }
                    break;
                }

                // Firewall & Network
                case 25:
                case 26:
                case 28:
                case 29:
                case 30:
                case 31:
                    out_title = std::wstring(TrZhEn(L"Windows 防火墙已关闭", L"Windows Firewall is off"));
                    sub_view = TrZhEn(L"部分网络防护未启用", L"Profile disabled");
                    break;

                // App & Browser Control
                case 47:
                case 48:
                case 49:
                case 50:
                    out_title = std::wstring(TrZhEn(L"SmartScreen 保护已关闭", L"SmartScreen is off"));
                    sub_view = TrZhEn(L"基于声誉的保护未开启", L"Reputation protection");
                    break;

                // Device Performance & Health
                case 36:
                case 37:
                    out_title = std::wstring(TrZhEn(L"存储健康状态警告", L"Storage health alert"));
                    sub_view = TrZhEn(L"磁盘空间或状态异常", L"Low space or issue");
                    break;
                case 39:
                case 40:
                    out_title = std::wstring(TrZhEn(L"电池续航设置建议", L"Battery life suggestion"));
                    sub_view = TrZhEn(L"亮度或睡眠超时建议", L"Power settings");
                    break;
                case 41:
                case 42:
                    out_title = std::wstring(TrZhEn(L"设备驱动程序异常", L"Device driver issue"));
                    sub_view = TrZhEn(L"驱动异常或待更新", L"Update or repair driver");
                    break;
                case 43:
                    out_title = std::wstring(TrZhEn(L"应用可靠性警告", L"App reliability alert"));
                    sub_view = TrZhEn(L"近期存在应用异常", L"Recent app errors");
                    break;
                case 44:
                    out_title = std::wstring(TrZhEn(L"Windows 时间服务已禁用", L"Time service disabled"));
                    sub_view = TrZhEn(L"时间同步未启用", L"Time sync off");
                    break;

                // Data Protection (OneDrive)
                case 132:
                case 133:
                    out_title = std::wstring(TrZhEn(L"勒索软件恢复建议", L"Ransomware data recovery"));
                    sub_view = TrZhEn(L"建议启用 OneDrive 备份", L"OneDrive backup");
                    break;

                default:
                    out_title = I18n::IsEnglish()
                        ? std::format(L"{} alert", pillar_name)
                        : ZhUiStr(std::format(L"{} 存在警告", pillar_name));
                    out_detail = I18n::IsEnglish()
                        ? std::format(L"Status #{}", alert.status_code)
                        : ZhUiStr(std::format(L"状态码 #{}", alert.status_code));
                    return;
            }

            out_detail = I18n::IsEnglish()
                ? std::format(L"{} · {}", pillar_name, sub_view)
                : ZhUiStr(std::format(L"{} · {}", pillar_name, sub_view));
        };

        for (const auto& alert : st.security_health_alerts) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.height_dip = kCardRowTallHeightDip;
            r.exclude_from_unified_width = true;
            r.alert_tone = (alert.severity == os::SecurityHealthSeverity::Error) ? 2u : 1u;
            describe_alert(alert, r.title, r.subtitle);

            if (alert.pillar == os::SecurityHealthPillar::FirewallAndNetwork &&
                os::IsWindowsFirewallCplAvailable()) {
                InlineActionBtn fw_btn{};
                fw_btn.label = std::wstring(TrZhEn(L"打开防火墙", L"Open Firewall"));
                fw_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->LaunchWindowsFirewallCpl();
                };
                r.buttons.push_back(std::move(fw_btn));
            } else if (!defender_disabled &&
                       alert.pillar == os::SecurityHealthPillar::VirusAndThreat &&
                       (alert.status_code == 11u || alert.status_code == 12u || alert.status_code == 18u)) {
                InlineActionBtn upd_btn{};
                upd_btn.label = std::wstring(TrZhEn(L"更新病毒库", L"Update definitions"));
                upd_btn.enabled = !busy;
                upd_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->RunDefenderSignatureUpdateAsync();
                };
                r.buttons.push_back(std::move(upd_btn));
            } else if (!defender_disabled &&
                       alert.pillar == os::SecurityHealthPillar::VirusAndThreat &&
                       (alert.status_code == 8u || alert.status_code == 13u || alert.status_code == 14u)) {
                InlineActionBtn scan_btn{};
                scan_btn.label = std::wstring(TrZhEn(L"快速扫描", L"Quick scan"));
                scan_btn.enabled = !busy;
                scan_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->RunDefenderScanAsync(1);
                };
                r.buttons.push_back(std::move(scan_btn));
            }

            if (alert.dismissible) {
                InlineActionBtn dismiss_btn{};
                dismiss_btn.label = std::wstring(TrZhEn(L"忽略", L"Dismiss"));
                if (alert.dismiss_requires_elevation) {
                    dismiss_btn.icon = core::FluentIconGlyph::ShieldAdmin;
                }
                dismiss_btn.enabled = !owner_->defender_op_busy_;
                const auto pillar = alert.pillar;
                const uint32_t code = alert.status_code;
                dismiss_btn.on_click = [this, pillar, code](const RectI&) {
                    if (owner_) {
                        owner_->DismissSecurityHealthAlertAsync(pillar, code);
                    }
                };
                r.buttons.push_back(std::move(dismiss_btn));
            }

            rows_.push_back(std::move(r));
        }
    }

    // Status summary + Quick Scan / Update Definitions (Medium-IL, no UAC)
    if (third_party_takeover) {
        auto format_third_party_status = [](const os::ThirdPartyAntivirusProduct& p,
                                            std::wstring& out_badge,
                                            std::wstring& out_sub) {
            using S = os::AntivirusProductState;
            using Sig = os::AntivirusSignatureState;
            using Sub = os::AntivirusSubstatus;

            const bool sub_need =
                p.scan_substatus == Sub::ActionNeeded ||
                p.settings_substatus == Sub::ActionNeeded ||
                p.updates_substatus == Sub::ActionNeeded;
            const bool sub_rec =
                p.scan_substatus == Sub::ActionRecommended ||
                p.settings_substatus == Sub::ActionRecommended ||
                p.updates_substatus == Sub::ActionRecommended;

            if (p.state == S::Off) {
                out_badge = std::wstring(TrZhEn(L"保护已关闭", L"Turned off"));
                out_sub = std::wstring(TrZhEn(
                    L"防毒防护已交由第三方软件，但当前已关闭，请在软件中开启",
                    L"Real-time antivirus protection is turned off — open app to turn on"));
            } else if (p.state == S::Expired) {
                out_badge = std::wstring(TrZhEn(L"授权已过期", L"Expired"));
                out_sub = std::wstring(TrZhEn(
                    L"防毒软件授权已过期，请在软件中续订或处理",
                    L"Subscription expired — renew or manage in antivirus app"));
            } else if (p.state == S::Snoozed) {
                if (p.signature_state == Sig::OutOfDate) {
                    out_badge = std::wstring(TrZhEn(L"已暂停 · 病毒库过期", L"Snoozed · Out of date"));
                    out_sub = std::wstring(TrZhEn(
                        L"第三方实时防护已暂停且病毒库已过期，请在软件中恢复并更新",
                        L"Protection is snoozed and definitions are out of date — open app"));
                } else {
                    out_badge = std::wstring(TrZhEn(L"保护已暂停", L"Snoozed"));
                    out_sub = std::wstring(TrZhEn(
                        L"第三方实时防护已暂时关闭，请在软件中恢复",
                        L"Third-party protection is snoozed — resume in antivirus app"));
                }
            } else if (p.state == S::On) {
                if (p.signature_state == Sig::OutOfDate) {
                    out_badge = std::wstring(TrZhEn(L"病毒库已过期", L"Definitions out of date"));
                    out_sub = std::wstring(TrZhEn(
                        L"已接管实时防毒防护 · 病毒库已过期，请在软件中更新",
                        L"Providing real-time protection · Definitions out of date"));
                } else if (p.days_until_expired > 0u) {
                    out_badge = std::wstring(TrZhEn(L"即将过期", L"Expiring soon"));
                    out_sub = I18n::IsEnglish()
                        ? std::format(L"Providing real-time protection · Expires in {} days", p.days_until_expired)
                        : ZhUiStr(std::format(L"已接管实时防毒防护 · 授权将于 {} 天后过期", p.days_until_expired));
                } else if (sub_need || sub_rec) {
                    out_badge = std::wstring(TrZhEn(L"需要关注", L"Needs attention"));
                    out_sub = std::wstring(TrZhEn(
                        L"已接管实时防毒防护 · 软件存在待处理的扫描、设置或更新提醒",
                        L"Providing real-time protection · Review pending alerts in app"));
                } else {
                    out_badge = std::wstring(TrZhEn(L"保护已启用", L"Protected"));
                    out_sub = (p.signature_state == Sig::UpToDate)
                        ? std::wstring(TrZhEn(
                              L"已接管实时防毒防护 · 病毒库最新",
                              L"Providing real-time protection · Definitions up to date"))
                        : std::wstring(TrZhEn(
                              L"已接管实时防毒防护",
                              L"Providing real-time antivirus protection"));
                }
            } else {
                out_badge = std::wstring(TrZhEn(L"第三方防护", L"Third-party AV"));
                out_sub = std::wstring(TrZhEn(
                    L"已检测到第三方防毒软件接管，无法确认详细状态",
                    L"Third-party antivirus detected; detailed status unavailable"));
            }
        };

        for (const auto& prod : st.third_party_antivirus_products) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = prod.display_name.empty()
                ? std::wstring(TrZhEn(L"第三方防毒软件", L"Third-party antivirus"))
                : prod.display_name;
            r.height_dip = kCardRowTallHeightDip;
            format_third_party_status(prod, r.badge_text, r.subtitle);
            rows_.push_back(std::move(r));
        }

        // Secondary Microsoft Defender status row (only when Defender is installed on this OS)
        if (has_defender) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = L"Microsoft Defender";
            r.height_dip = kCardRowTallHeightDip;

            if (defender_disabled) {
                r.badge_text = std::wstring(TrZhEn(L"已停用", L"Disabled"));
                r.subtitle = std::wstring(TrZhEn(
                    L"防毒防护已由第三方软件接管，Defender 扫描与实时防护已停用",
                    L"Managed by third-party antivirus; Defender scans and real-time protection are disabled"));
            } else {
                if (contains_icase(st.am_running_mode, L"SxS")) {
                    r.badge_text = std::wstring(TrZhEn(L"定期扫描模式", L"Periodic scanning"));
                } else if (contains_icase(st.am_running_mode, L"EDR")) {
                    r.badge_text = std::wstring(TrZhEn(L"被动模式 · EDR", L"Passive · EDR"));
                } else {
                    r.badge_text = std::wstring(TrZhEn(L"被动模式", L"Passive mode"));
                }

                if (!owner_->defender_busy_label_.empty()) {
                    r.subtitle = owner_->defender_busy_label_;
                } else if (!st.signature_version.empty()) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Real-time by 3rd-party · Defs {}", st.signature_version)
                        : ZhUiStr(std::format(L"第三方提供实时防护 · 病毒库 {}", st.signature_version));
                } else {
                    r.subtitle = std::wstring(TrZhEn(
                        L"由第三方提供实时防护，Defender 仅作按需辅助",
                        L"Real-time by third-party AV; Defender assists on demand"));
                }

                InlineActionBtn scan_btn{};
                scan_btn.label = owner_->defender_scan_running_
                    ? std::wstring(TrZhEn(L"扫描中...", L"Scanning..."))
                    : std::wstring(TrZhEn(L"快速扫描", L"Quick scan"));
                scan_btn.enabled = !busy;
                scan_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->RunDefenderScanAsync(1);
                };
                r.buttons.push_back(std::move(scan_btn));

                InlineActionBtn upd_btn{};
                upd_btn.label = std::wstring(TrZhEn(L"更新病毒库", L"Update definitions"));
                upd_btn.enabled = !busy;
                upd_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->RunDefenderSignatureUpdateAsync();
                };
                r.buttons.push_back(std::move(upd_btn));
            }

            rows_.push_back(std::move(r));
        }
    } else {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = L"Microsoft Defender";
        r.height_dip = kCardRowTallHeightDip;

        if (owner_->defender_status_loading_ && !owner_->defender_status_loaded_) {
            r.badge_text = std::wstring(TrZhEn(L"查询中", L"Loading"));
            r.subtitle = std::wstring(TrZhEn(
                L"正在获取防护状态...",
                L"Checking protection status..."));
        } else if (!st.query_succeeded) {
            r.badge_text = st.service_running
                ? std::wstring(TrZhEn(L"状态未知", L"Unknown"))
                : std::wstring(TrZhEn(L"服务未运行", L"Stopped"));
            r.subtitle = std::wstring(TrZhEn(
                L"无法读取 Defender 状态",
                L"Unable to query Defender status"));
        } else {
            if (st.realtime_protection_enabled) {
                r.badge_text = st.tamper_protected
                    ? std::wstring(TrZhEn(L"保护已启用 · 防篡改", L"Protected · Tamper"))
                    : std::wstring(TrZhEn(L"保护已启用", L"Protected"));
            } else {
                r.badge_text = std::wstring(TrZhEn(L"实时保护已关闭", L"Real-time off"));
            }

            if (!owner_->defender_busy_label_.empty()) {
                r.subtitle = owner_->defender_busy_label_;
            } else {
                const std::wstring sig_ver = st.signature_version.empty()
                    ? std::wstring(TrZhEn(L"未知", L"Unknown"))
                    : st.signature_version;
                if (st.signature_last_updated.empty()) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Definitions {}", sig_ver)
                        : ZhUiStr(std::format(L"病毒库 {}", sig_ver));
                } else {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Definitions {} · {}", sig_ver, st.signature_last_updated)
                        : ZhUiStr(std::format(L"病毒库 {} · {}", sig_ver, st.signature_last_updated));
                }
            }
        }

        InlineActionBtn scan_btn{};
        scan_btn.label = owner_->defender_scan_running_
            ? std::wstring(TrZhEn(L"扫描中...", L"Scanning..."))
            : std::wstring(TrZhEn(L"快速扫描", L"Quick scan"));
        scan_btn.enabled = defender_interactive && !busy;
        scan_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->RunDefenderScanAsync(1);
        };
        r.buttons.push_back(std::move(scan_btn));

        InlineActionBtn upd_btn{};
        upd_btn.label = std::wstring(TrZhEn(L"更新病毒库", L"Update definitions"));
        upd_btn.enabled = defender_interactive && !busy;
        upd_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->RunDefenderSignatureUpdateAsync();
        };
        r.buttons.push_back(std::move(upd_btn));

        rows_.push_back(std::move(r));
    }

    // Custom / Full scan & Cancel scan (hidden when Defender is disabled under 3rd-party AV)
    if (!defender_disabled) {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"按需扫描", L"On-demand scans"));
        if (st.query_succeeded && !st.quick_scan_end_time.empty()) {
            r.subtitle = I18n::IsEnglish()
                ? std::format(L"Last quick scan: {}", st.quick_scan_end_time)
                : ZhUiStr(std::format(L"上次快速扫描：{}", st.quick_scan_end_time));
            r.height_dip = kCardRowTallHeightDip;
        } else {
            r.height_dip = kCardRowCompactHeightDip;
        }

        InlineActionBtn file_btn{};
        file_btn.label = std::wstring(TrZhEn(L"扫描文件", L"Scan file"));
        file_btn.enabled = !busy;
        file_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->BrowseAndScanDefenderTarget(false);
        };
        r.buttons.push_back(std::move(file_btn));

        InlineActionBtn dir_btn{};
        dir_btn.label = std::wstring(TrZhEn(L"扫描目录", L"Scan folder"));
        dir_btn.enabled = !busy;
        dir_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->BrowseAndScanDefenderTarget(true);
        };
        r.buttons.push_back(std::move(dir_btn));

        if (owner_->defender_scan_running_) {
            InlineActionBtn cancel_btn{};
            cancel_btn.label = std::wstring(TrZhEn(L"取消扫描", L"Cancel scan"));
            cancel_btn.danger = true;
            cancel_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->CancelDefenderScanAsync();
            };
            r.buttons.push_back(std::move(cancel_btn));
        } else {
            InlineActionBtn full_btn{};
            full_btn.label = std::wstring(TrZhEn(L"全盘扫描", L"Full scan"));
            full_btn.enabled = !busy;
            full_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->RunDefenderScanAsync(2);
            };
            r.buttons.push_back(std::move(full_btn));
        }

        rows_.push_back(std::move(r));
    }

    // --------------------------------------------------------------------
    // Group 2: Quarantine (hidden when Defender is disabled under 3rd-party AV)
    // --------------------------------------------------------------------
    if (!defender_disabled) {
        std::vector<InlineActionBtn> hdr_btns;
        if (adm.loaded) {
            if (!adm.quarantine_items.empty()) {
                InlineActionBtn restore_all{};
                restore_all.label = std::wstring(TrZhEn(L"全部还原", L"Restore all"));
                restore_all.danger = true;
                restore_all.enabled = !owner_->defender_op_busy_ && !owner_->defender_admin_loading_;
                restore_all.on_click = [this](const RectI&) {
                    if (owner_) owner_->RestoreAllDefenderQuarantineAsync();
                };
                hdr_btns.push_back(std::move(restore_all));
            }
            InlineActionBtn ref_q{};
            ref_q.label = owner_->defender_admin_loading_
                ? std::wstring(TrZhEn(L"刷新中...", L"Refreshing..."))
                : std::wstring(TrZhEn(L"刷新", L"Refresh"));
            ref_q.icon = core::FluentIconGlyph::ShieldAdmin;
            ref_q.enabled = !owner_->defender_admin_loading_ && !owner_->defender_op_busy_;
            ref_q.on_click = [this](const RectI&) {
                if (owner_) owner_->LoadDefenderAdminSnapshotAsync();
            };
            hdr_btns.push_back(std::move(ref_q));
        }

        AddSectionHeader(
            std::wstring(TrZhEn(L"隔离区", L"Quarantine")),
            std::move(hdr_btns));

        if (!adm.loaded) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"隔离区项目", L"Quarantined items"));
            r.subtitle = std::wstring(TrZhEn(
                L"需管理员权限以查看已隔离项目",
                L"Admin permission required to view quarantined items"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn btn{};
            btn.label = owner_->defender_admin_loading_
                ? std::wstring(TrZhEn(L"加载中...", L"Loading..."))
                : std::wstring(TrZhEn(L"加载", L"Load"));
            btn.icon = core::FluentIconGlyph::ShieldAdmin;
            btn.enabled = !owner_->defender_admin_loading_ && !owner_->defender_op_busy_;
            btn.on_click = [this](const RectI&) {
                if (owner_) owner_->LoadDefenderAdminSnapshotAsync();
            };
            r.buttons.push_back(std::move(btn));
            rows_.push_back(std::move(r));
        } else if (adm.quarantine_items.empty()) {
            SettingRow r{};
            r.kind = RowKind::EmptyHint;
            r.title = std::wstring(TrZhEn(
                L"暂无已隔离项目",
                L"No quarantined items"));
            r.height_dip = 46.0f;
            rows_.push_back(std::move(r));
        } else {
            for (const auto& item : adm.quarantine_items) {
                SettingRow r{};
                r.kind = RowKind::CustomScanRoot;
                r.title = item.threat_name.empty()
                    ? std::wstring(TrZhEn(L"已隔离项目", L"Quarantined item"))
                    : item.threat_name;
                const std::wstring path_disp =
                    item.file_path.empty() ? item.raw_resource : item.file_path;
                r.subtitle = item.quarantine_time_utc.empty()
                    ? path_disp
                    : std::format(L"{}  ·  {} UTC", path_disp, item.quarantine_time_utc);
                r.height_dip = kCardRowTallHeightDip;

                if (!item.file_path.empty()) {
                    InlineActionBtn excl_restore{};
                    excl_restore.label = std::wstring(TrZhEn(L"还原并排除", L"Restore & exclude"));
                    excl_restore.enabled = !owner_->defender_op_busy_;
                    excl_restore.on_click = [this, item](const RectI&) {
                        if (owner_) owner_->RestoreDefenderQuarantineItemAsync(item, true);
                    };
                    r.buttons.push_back(std::move(excl_restore));
                }

                InlineActionBtn restore_only{};
                restore_only.label = std::wstring(TrZhEn(L"还原", L"Restore"));
                restore_only.enabled = !owner_->defender_op_busy_;
                restore_only.on_click = [this, item](const RectI&) {
                    if (owner_) owner_->RestoreDefenderQuarantineItemAsync(item, false);
                };
                r.buttons.push_back(std::move(restore_only));

                rows_.push_back(std::move(r));
            }
        }
    }

    // Recent threat detections (Medium-IL read-only; hidden when Defender is disabled)
    if (!defender_disabled && !st.recent_threats.empty()) {
        AddSectionHeader(std::wstring(TrZhEn(L"保护历史记录", L"Protection history")));
        for (const auto& rec : st.recent_threats) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = rec.threat_name;
            r.badge_text = std::wstring(format_action_label(rec.cleaning_action_id, rec.is_active));
            std::wstring first_res = rec.resources.empty()
                ? std::wstring(TrZhEn(L"无路径详情", L"No resource path"))
                : rec.resources.front();
            r.subtitle = rec.detection_time.empty()
                ? first_res
                : std::format(L"{} · {}", rec.detection_time, first_res);
            r.height_dip = kCardRowTallHeightDip;
            rows_.push_back(std::move(r));
        }
    }

    // --------------------------------------------------------------------
    // Group 3: Exclusions (hidden when Defender is disabled under 3rd-party AV)
    // --------------------------------------------------------------------
    if (!defender_disabled) {
        std::vector<InlineActionBtn> hdr_btns;
        {
            InlineActionBtn add_file{};
            add_file.label = std::wstring(TrZhEn(L"添加文件", L"Add file"));
            add_file.icon = core::FluentIconGlyph::Add;
            add_file.enabled = !owner_->defender_op_busy_;
            add_file.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseAndAddDefenderExclusion(false);
            };
            hdr_btns.push_back(std::move(add_file));
        }
        {
            InlineActionBtn add_dir{};
            add_dir.label = std::wstring(TrZhEn(L"添加目录", L"Add folder"));
            add_dir.icon = core::FluentIconGlyph::Folder;
            add_dir.enabled = !owner_->defender_op_busy_;
            add_dir.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseAndAddDefenderExclusion(true);
            };
            hdr_btns.push_back(std::move(add_dir));
        }
        AddSectionHeader(
            std::wstring(TrZhEn(L"排除项", L"Exclusions")),
            std::move(hdr_btns));

        if (!adm.loaded) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"系统排除项", L"System exclusions"));
            r.subtitle = std::wstring(TrZhEn(
                L"需管理员权限以查看现有排除项",
                L"Admin permission required to view exclusions"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn btn{};
            btn.label = owner_->defender_admin_loading_
                ? std::wstring(TrZhEn(L"加载中...", L"Loading..."))
                : std::wstring(TrZhEn(L"加载", L"Load"));
            btn.icon = core::FluentIconGlyph::ShieldAdmin;
            btn.enabled = !owner_->defender_admin_loading_ && !owner_->defender_op_busy_;
            btn.on_click = [this](const RectI&) {
                if (owner_) owner_->LoadDefenderAdminSnapshotAsync();
            };
            r.buttons.push_back(std::move(btn));
            rows_.push_back(std::move(r));
        } else if (adm.exclusion_paths.empty() &&
                   adm.exclusion_processes.empty() &&
                   adm.exclusion_extensions.empty()) {
            SettingRow r{};
            r.kind = RowKind::EmptyHint;
            r.title = std::wstring(TrZhEn(
                L"暂无排除项",
                L"No exclusions configured"));
            r.height_dip = 46.0f;
            rows_.push_back(std::move(r));
        } else {
            auto add_excl_rows = [&](const std::vector<std::wstring>& list,
                                     os::DefenderExclusionKind kind,
                                     std::wstring_view tag_zh,
                                     std::wstring_view tag_en) {
                for (const auto& entry : list) {
                    SettingRow r{};
                    r.kind = RowKind::CustomScanRoot;
                    r.badge_text = std::wstring(TrZhEn(tag_zh, tag_en));
                    if (kind == os::DefenderExclusionKind::Path) {
                        r.title = ExtractFolderLeafName(entry);
                        r.subtitle = entry;
                        r.height_dip = kCardRowTallHeightDip;
                    } else {
                        r.title = entry;
                        r.height_dip = kCardRowCompactHeightDip;
                    }

                    InlineActionBtn del_btn{};
                    del_btn.icon = core::FluentIconGlyph::Delete;
                    del_btn.danger = true;
                    del_btn.enabled = !owner_->defender_op_busy_;
                    del_btn.on_click = [this, kind, entry](const RectI&) {
                        if (owner_) owner_->RemoveDefenderExclusionAsync(kind, entry);
                    };
                    r.buttons.push_back(std::move(del_btn));
                    rows_.push_back(std::move(r));
                }
            };
            add_excl_rows(adm.exclusion_paths, os::DefenderExclusionKind::Path, L"路径", L"Path");
            add_excl_rows(adm.exclusion_processes, os::DefenderExclusionKind::Process, L"进程", L"Process");
            add_excl_rows(adm.exclusion_extensions, os::DefenderExclusionKind::Extension, L"扩展名", L"Extension");
        }
    }

    // --------------------------------------------------------------------
    // Group 4: Defender protection & scan settings
    // Staged locally and applied in a single UAC batch to avoid per-click elevation.
    // Hidden when Defender is disabled; real-time toggles hidden in passive mode.
    // --------------------------------------------------------------------
    if (!defender_disabled && st.has_preferences) {
        const bool tamper_locked = st.tamper_protected;
        SettingsDialogWindow::DefenderPrefsDraft eff{};
        if (owner_->defender_prefs_draft_dirty_) {
            eff = owner_->defender_prefs_draft_;
        } else {
            eff.disable_realtime_monitoring = st.disable_realtime_monitoring;
            eff.disable_behavior_monitoring = st.disable_behavior_monitoring;
            eff.disable_ioav_protection = st.disable_ioav_protection;
            eff.disable_archive_scanning = st.disable_archive_scanning;
            eff.disable_removable_drive_scanning = st.disable_removable_drive_scanning;
            eff.maps_reporting = st.maps_reporting;
            eff.submit_samples_consent = st.submit_samples_consent;
            eff.pua_protection = st.pua_protection;
            eff.controlled_folder_access = st.controlled_folder_access;
            eff.network_protection = st.network_protection;
            eff.scan_avg_cpu_load_factor = st.scan_avg_cpu_load_factor;
        }

        std::vector<InlineActionBtn> pref_hdr_btns;
        if (owner_->defender_prefs_draft_dirty_) {
            InlineActionBtn discard_btn{};
            discard_btn.label = std::wstring(TrZhEn(L"撤销", L"Discard"));
            discard_btn.enabled = !owner_->defender_op_busy_;
            discard_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->DiscardDefenderPrefsDraft();
            };
            pref_hdr_btns.push_back(std::move(discard_btn));

            InlineActionBtn apply_btn{};
            apply_btn.label = std::wstring(TrZhEn(L"应用设置", L"Apply settings"));
            apply_btn.icon = core::FluentIconGlyph::ShieldAdmin;
            apply_btn.accent = true;
            apply_btn.enabled = !owner_->defender_op_busy_;
            apply_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->ApplyDefenderPrefsBatchAsync();
            };
            pref_hdr_btns.push_back(std::move(apply_btn));
        }
        AddSectionHeader(
            defender_passive
                ? std::wstring(TrZhEn(L"辅助扫描设置", L"Auxiliary scan settings"))
                : std::wstring(TrZhEn(L"防护设置", L"Protection settings")),
            std::move(pref_hdr_btns),
            defender_passive
                ? std::wstring(TrZhEn(
                      L"实时防护由第三方防毒软件提供，以下仅调整 Defender 辅助扫描选项",
                      L"Real-time protection is managed by third-party AV; only Defender scan options apply"))
                : (tamper_locked
                       ? std::wstring(TrZhEn(
                             L"核心保护受系统篡改防护锁定",
                             L"Core toggles are locked by Tamper Protection"))
                       : std::wstring{}));

        if (!defender_passive) {
            // 1. Real-time protection (read-only when Tamper Protected)
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"实时保护", L"Real-time protection"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.toggle_on = !eff.disable_realtime_monitoring;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->UpdateDefenderPrefsDraft([on](SettingsDialogWindow::DefenderPrefsDraft& d) {
                            d.disable_realtime_monitoring = !on;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 2. Cloud-delivered protection (MAPSReporting: 0=Off, 1=Basic, 2=Advanced)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"云提供的保护", L"Cloud-delivered protection"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"基本", L"Basic")),
                    std::wstring(TrZhEn(L"高级", L"Advanced")),
                };
                r.active_segment = (eff.maps_reporting <= 2) ? static_cast<size_t>(eff.maps_reporting) : 2;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        const uint8_t val = static_cast<uint8_t>(idx);
                        owner_->UpdateDefenderPrefsDraft([val](SettingsDialogWindow::DefenderPrefsDraft& d) {
                            d.maps_reporting = val;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 3. Automatic sample submission
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"自动样本提交", L"Automatic sample submission"));
                r.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn btn{};
                btn.label = std::wstring(format_samples_label(eff.submit_samples_consent));
                btn.dropdown_chevron = true;
                btn.enabled = !tamper_locked && !owner_->defender_op_busy_;
                const uint8_t cur = eff.submit_samples_consent;
                btn.on_click = [this, cur](const RectI& anchor_px) {
                    ShowDefenderSamplesConsentMenu(cur, anchor_px);
                };
                r.buttons.push_back(std::move(btn));
                rows_.push_back(std::move(r));
            }

            // 4. Behavior monitoring & Script/IOAV scanning
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"行为监视", L"Behavior monitoring"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.toggle_on = !eff.disable_behavior_monitoring;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->UpdateDefenderPrefsDraft([on](SettingsDialogWindow::DefenderPrefsDraft& d) {
                            d.disable_behavior_monitoring = !on;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"下载与脚本扫描", L"Downloads & script scanning"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.toggle_on = !eff.disable_ioav_protection;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->UpdateDefenderPrefsDraft([on](SettingsDialogWindow::DefenderPrefsDraft& d) {
                            d.disable_ioav_protection = !on;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }
        }

        // 5. PUA Protection (0=Off, 1=Block, 2=Audit)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"潜在不受欢迎应用", L"Potentially unwanted apps"));
            r.subtitle = std::wstring(TrZhEn(
                L"拦截捆绑软件或广告程序",
                L"Block bundled adware or unwanted software"));
            r.height_dip = kCardRowTallHeightDip;
            r.enabled = !owner_->defender_op_busy_;
            r.segments = {
                std::wstring(TrZhEn(L"关闭", L"Off")),
                std::wstring(TrZhEn(L"阻止", L"Block")),
                std::wstring(TrZhEn(L"审核", L"Audit")),
            };
            r.active_segment = (eff.pua_protection <= 2) ? static_cast<size_t>(eff.pua_protection) : 0;
            r.on_segment_selected = [this](size_t idx) {
                if (owner_) {
                    const uint8_t val = static_cast<uint8_t>(idx);
                    owner_->UpdateDefenderPrefsDraft([val](SettingsDialogWindow::DefenderPrefsDraft& d) {
                        d.pua_protection = val;
                    });
                }
            };
            rows_.push_back(std::move(r));
        }

        if (!defender_passive) {
            // 6. Controlled Folder Access (Ransomware protection: 0=Off, 1=Enabled, 2=Audit)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"受控文件夹访问", L"Controlled folder access"));
                r.subtitle = std::wstring(TrZhEn(
                    L"防止未知应用修改受保护的文件夹",
                    L"Protect folders from unauthorized apps"));
                r.height_dip = kCardRowTallHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"启用", L"Enabled")),
                    std::wstring(TrZhEn(L"审核", L"Audit")),
                };
                r.active_segment =
                    (eff.controlled_folder_access <= 2) ? static_cast<size_t>(eff.controlled_folder_access) : 0;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        const uint8_t val = static_cast<uint8_t>(idx);
                        owner_->UpdateDefenderPrefsDraft([val](SettingsDialogWindow::DefenderPrefsDraft& d) {
                            d.controlled_folder_access = val;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 7. Network Protection (0=Off, 1=Block, 2=Audit)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"网络防护", L"Network protection"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"阻止", L"Block")),
                    std::wstring(TrZhEn(L"审核", L"Audit")),
                };
                r.active_segment =
                    (eff.network_protection <= 2) ? static_cast<size_t>(eff.network_protection) : 0;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        const uint8_t val = static_cast<uint8_t>(idx);
                        owner_->UpdateDefenderPrefsDraft([val](SettingsDialogWindow::DefenderPrefsDraft& d) {
                            d.network_protection = val;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }
        }

        // 8. Archive scanning
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"扫描压缩包", L"Scan archive files"));
            r.height_dip = kCardRowCompactHeightDip;
            r.enabled = !owner_->defender_op_busy_;
            r.toggle_on = !eff.disable_archive_scanning;
            r.on_toggle = [this](bool on) {
                if (owner_) {
                    owner_->UpdateDefenderPrefsDraft([on](SettingsDialogWindow::DefenderPrefsDraft& d) {
                        d.disable_archive_scanning = !on;
                    });
                }
            };
            rows_.push_back(std::move(r));
        }

        // 9. Removable drive scanning
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"扫描可移动驱动器", L"Scan removable drives"));
            r.height_dip = kCardRowCompactHeightDip;
            r.enabled = !owner_->defender_op_busy_;
            r.toggle_on = !eff.disable_removable_drive_scanning;
            r.on_toggle = [this](bool on) {
                if (owner_) {
                    owner_->UpdateDefenderPrefsDraft([on](SettingsDialogWindow::DefenderPrefsDraft& d) {
                        d.disable_removable_drive_scanning = !on;
                    });
                }
            };
            rows_.push_back(std::move(r));
        }

        // 10. Scan CPU usage cap
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"扫描 CPU 占用上限", L"Max CPU usage during scan"));
            r.height_dip = kCardRowCompactHeightDip;
            InlineActionBtn btn{};
            btn.label = (eff.scan_avg_cpu_load_factor == 0)
                ? std::wstring(TrZhEn(L"无限制", L"Unlimited"))
                : std::format(L"{}%", eff.scan_avg_cpu_load_factor);
            btn.dropdown_chevron = true;
            btn.enabled = !owner_->defender_op_busy_;
            const uint8_t cur_cpu = eff.scan_avg_cpu_load_factor;
            btn.on_click = [this, cur_cpu](const RectI& anchor_px) {
                ShowDefenderCpuLoadMenu(cur_cpu, anchor_px);
            };
            r.buttons.push_back(std::move(btn));
            rows_.push_back(std::move(r));
        }
    }
    }  // if (show_av_section)

    // --------------------------------------------------------------------
    // Group 5: Classic system security tools (independent of Defender AV)
    // --------------------------------------------------------------------
    if (os::IsWindowsFirewallCplAvailable()) {
        AddSectionHeader(std::wstring(TrZhEn(L"安全工具", L"Security tools")));
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = has_defender
            ? std::wstring(TrZhEn(L"Windows Defender 防火墙", L"Windows Defender Firewall"))
            : std::wstring(TrZhEn(L"Windows 防火墙", L"Windows Firewall"));
        r.height_dip = kCardRowCompactHeightDip;
        InlineActionBtn fw_btn{};
        fw_btn.label = std::wstring(TrZhEn(L"打开防火墙", L"Open Firewall"));
        fw_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->LaunchWindowsFirewallCpl();
        };
        r.buttons.push_back(std::move(fw_btn));
        rows_.push_back(std::move(r));
    }
}

void SettingsDialogWindow::RefreshPrivacyConsentAsync() {
    privacy_consent_loading_ = true;
    const uint64_t req_seq = ++privacy_consent_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            os::PrivacyConsentSnapshot snap = os::PrivacyAccessService::QueryConsentSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != privacy_consent_seq_) {
                        return;
                    }
                    privacy_consent_ = std::move(snap);
                    privacy_consent_loaded_ = true;
                    privacy_consent_loading_ = false;
                    privacy_refreshed_at_ = std::chrono::steady_clock::now();
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        privacy_consent_ = os::PrivacyAccessService::QueryConsentSnapshot();
        privacy_consent_loaded_ = true;
        privacy_consent_loading_ = false;
        privacy_refreshed_at_ = std::chrono::steady_clock::now();
    }
}

void SettingsDialogWindow::SetPrivacySystemGlobalAsync(os::PrivacyCapability cap, bool allow) {
    if (privacy_op_busy_) {
        return;
    }
    privacy_op_busy_ = true;
    const uint64_t op_seq = ++privacy_consent_seq_;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, op_seq, cap, allow]() {
            const os::PrivacyOpResult res =
                os::PrivacyAccessService::SetSystemGlobalConsent(cap, allow);
            os::PrivacyConsentSnapshot fresh = os::PrivacyAccessService::QueryConsentSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, op_seq, res, fresh = std::move(fresh)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    privacy_op_busy_ = false;
                    if (op_seq == privacy_consent_seq_) {
                        privacy_consent_ = std::move(fresh);
                        privacy_consent_loaded_ = true;
                        privacy_consent_loading_ = false;
                        privacy_refreshed_at_ = std::chrono::steady_clock::now();
                    }
                    if (!res.ok && !res.user_cancelled) {
                        ShowInlineToast(
                            InlineToastKind::Warning,
                            std::wstring(TrZhEn(L"更新设备级隐私权限失败", L"Failed to update device-wide privacy setting")),
                            2600);
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        privacy_op_busy_ = false;
    }
}

void SettingsDialogWindow::SetPrivacyNonPackagedAsync(os::PrivacyCapability cap, bool allow) {
    if (privacy_op_busy_) {
        return;
    }
    privacy_op_busy_ = true;
    const uint64_t op_seq = ++privacy_consent_seq_;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, op_seq, cap, allow]() {
            const os::PrivacyOpResult res =
                os::PrivacyAccessService::SetNonPackagedConsent(cap, allow);
            os::PrivacyConsentSnapshot fresh = os::PrivacyAccessService::QueryConsentSnapshot();
            if (res.access_denied) {
                fresh.user_writes_allowed = false;
            }
            bus->PostCallbackToMainThread(
                [this, weak_alive, op_seq, res, fresh = std::move(fresh)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    privacy_op_busy_ = false;
                    if (op_seq == privacy_consent_seq_) {
                        privacy_consent_ = std::move(fresh);
                        privacy_consent_loaded_ = true;
                        privacy_consent_loading_ = false;
                        privacy_refreshed_at_ = std::chrono::steady_clock::now();
                    }
                    if (res.access_denied) {
                        ShowInlineToast(
                            InlineToastKind::Warning,
                            std::wstring(TrZhEn(
                                L"当前系统版本已锁定桌面应用隐私写入",
                                L"Desktop app privacy writes are restricted on this Windows build")),
                            2800);
                    } else if (!res.ok) {
                        ShowInlineToast(
                            InlineToastKind::Warning,
                            std::wstring(TrZhEn(L"更新桌面应用隐私权限失败", L"Failed to update desktop app privacy setting")),
                            2400);
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        privacy_op_busy_ = false;
    }
}

void SettingsDialogWindow::SetPrivacyAppConsentAsync(
    os::PrivacyCapability cap,
    std::wstring package_family_name,
    bool allow) {
    if (privacy_op_busy_) {
        return;
    }
    privacy_op_busy_ = true;
    const uint64_t op_seq = ++privacy_consent_seq_;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, op_seq, cap, pfn = std::move(package_family_name), allow]() {
            const os::PrivacyOpResult res =
                os::PrivacyAccessService::SetAppConsent(cap, pfn, allow);
            os::PrivacyConsentSnapshot fresh = os::PrivacyAccessService::QueryConsentSnapshot();
            if (res.access_denied) {
                fresh.user_writes_allowed = false;
            }
            bus->PostCallbackToMainThread(
                [this, weak_alive, op_seq, res, fresh = std::move(fresh)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    privacy_op_busy_ = false;
                    if (op_seq == privacy_consent_seq_) {
                        privacy_consent_ = std::move(fresh);
                        privacy_consent_loaded_ = true;
                        privacy_consent_loading_ = false;
                        privacy_refreshed_at_ = std::chrono::steady_clock::now();
                    }
                    if (!res.ok && !res.user_cancelled) {
                        ShowInlineToast(
                            InlineToastKind::Warning,
                            std::wstring(TrZhEn(L"更新应用权限失败", L"Failed to update app permission")),
                            2400);
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        privacy_op_busy_ = false;
    }
}

bool SettingsDialogWindow::IsDefenderInteractive() const noexcept {
    return os::IsDefenderAvailable() &&
           defender_status_loaded_ &&
           defender_status_.operating_mode != os::DefenderOperatingMode::Disabled;
}

void SettingsDialogWindow::RefreshDefenderStatusAsync() {
    defender_status_loading_ = true;
    const uint64_t req_seq = ++defender_status_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            os::DefenderStatusSnapshot snap = os::QueryDefenderStatusSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != defender_status_seq_) {
                        return;
                    }
                    defender_status_ = std::move(snap);
                    defender_status_loaded_ = true;
                    defender_status_loading_ = false;
                    defender_refreshed_at_ = std::chrono::steady_clock::now();
                    if (!defender_prefs_draft_dirty_ ||
                        defender_status_.operating_mode == os::DefenderOperatingMode::Disabled) {
                        SyncDefenderPrefsDraftFromSnapshot();
                    } else {
                        defender_prefs_draft_dirty_ = HasDefenderPrefsDraftChanges();
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        defender_status_ = os::QueryDefenderStatusSnapshot();
        defender_status_loaded_ = true;
        defender_status_loading_ = false;
        defender_refreshed_at_ = std::chrono::steady_clock::now();
        if (!defender_prefs_draft_dirty_ ||
            defender_status_.operating_mode == os::DefenderOperatingMode::Disabled) {
            SyncDefenderPrefsDraftFromSnapshot();
        } else {
            defender_prefs_draft_dirty_ = HasDefenderPrefsDraftChanges();
        }
    }
}

void SettingsDialogWindow::LoadDefenderAdminSnapshotAsync() {
    if (!IsDefenderInteractive() || defender_admin_loading_) {
        return;
    }
    defender_admin_loading_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderAdminSnapshot snap = os::QueryDefenderAdminSnapshotElevated();
            bus->PostCallbackToMainThread(
                [this, weak_alive, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    defender_admin_loading_ = false;
                    if (snap.ok) {
                        defender_admin_ = std::move(snap);
                    } else if (!snap.user_cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"加载隔离区与排除项失败",
                            L"Failed to load quarantine & exclusions")));
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::RunDefenderScanAsync(int scan_type, std::wstring target_path) {
    if (!IsDefenderInteractive() || defender_scan_running_ || defender_op_busy_) {
        return;
    }
    defender_scan_running_ = true;
    defender_busy_label_ = (scan_type == 2)
        ? std::wstring(TrZhEn(L"正在全盘扫描...", L"Running full scan..."))
        : ((scan_type == 3)
               ? std::wstring(TrZhEn(L"正在扫描所选目标...", L"Scanning target..."))
               : std::wstring(TrZhEn(L"正在快速扫描...", L"Running quick scan...")));
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, scan_type, target_path = std::move(target_path)]() {
            os::DefenderOpResult res{};
            if (scan_type == 2) {
                res = os::RunDefenderFullScan();
            } else if (scan_type == 3) {
                res = os::RunDefenderCustomScan(target_path);
            } else {
                res = os::RunDefenderQuickScan();
            }
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_scan_running_ = false;
                defender_busy_label_.clear();
                if (res.ok && res.exit_code == 0) {
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"扫描完成，未发现威胁",
                        L"Scan finished — no threats found")));
                } else if (res.ok && res.exit_code == 2) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"扫描发现威胁，请查看拦截记录或隔离区",
                        L"Threats detected — check history or quarantine")));
                } else {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"扫描已取消或未能完成",
                        L"Scan cancelled or failed")));
                }
                RefreshDefenderStatusAsync();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::RunDefenderSignatureUpdateAsync() {
    if (!IsDefenderInteractive() || defender_op_busy_ || defender_scan_running_) {
        return;
    }
    defender_op_busy_ = true;
    defender_busy_label_ = std::wstring(TrZhEn(
        L"正在更新病毒库...",
        L"Updating definitions..."));
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderOpResult res = os::RunDefenderSignatureUpdate();
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                defender_busy_label_.clear();
                if (res.ok) {
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"病毒库定义已是最新",
                        L"Defender definitions are up to date")));
                } else {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"病毒库更新失败，请检查网络连接",
                        L"Definition update failed — check network")));
                }
                RefreshDefenderStatusAsync();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::CancelDefenderScanAsync() {
    if (!os::IsDefenderAvailable() || !defender_scan_running_) {
        return;
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderOpResult res = os::CancelDefenderScanElevated();
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (res.ok) {
                    ShowToastInfo(std::wstring(TrZhEn(L"已请求取消扫描", L"Scan cancellation requested")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(L"取消扫描失败", L"Failed to cancel scan")));
                }
            });
        });
    }
}

void SettingsDialogWindow::RestoreDefenderQuarantineItemAsync(
    os::DefenderQuarantineItem item,
    bool also_add_exclusion) {
    if (!IsDefenderInteractive() || defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, item = std::move(item), also_add_exclusion]() {
            os::DefenderOpResult res = os::RestoreQuarantinedItemElevated(item, also_add_exclusion);
            bus->PostCallbackToMainThread([this, weak_alive, item, also_add_exclusion, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    // Remove restored entry from local cached list immediately without a 2nd UAC prompt
                    auto& q = defender_admin_.quarantine_items;
                    q.erase(
                        std::remove_if(
                            q.begin(),
                            q.end(),
                            [&](const os::DefenderQuarantineItem& cur) {
                                return cur.raw_resource == item.raw_resource &&
                                       cur.threat_name == item.threat_name;
                            }),
                        q.end());
                    if (also_add_exclusion && !item.file_path.empty()) {
                        const bool dup = std::any_of(
                            defender_admin_.exclusion_paths.begin(),
                            defender_admin_.exclusion_paths.end(),
                            [&](const std::wstring& p) {
                                return ::_wcsicmp(p.c_str(), item.file_path.c_str()) == 0;
                            });
                        if (!dup) {
                            defender_admin_.exclusion_paths.push_back(item.file_path);
                        }
                    }
                    ShowToastInfo(std::wstring(also_add_exclusion
                        ? TrZhEn(L"已还原文件并加入排除路径", L"Item restored and added to exclusions")
                        : TrZhEn(L"已从隔离区还原该文件", L"Item restored from quarantine")));
                    RefreshDefenderStatusAsync();
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"还原隔离文件失败（目标目录可能不存在或权限不足）",
                        L"Failed to restore quarantined item")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::RestoreAllDefenderQuarantineAsync() {
    if (!IsDefenderInteractive() || defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderOpResult res = os::RestoreAllQuarantinedItemsElevated();
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    defender_admin_.quarantine_items.clear();
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"已尝试还原全部隔离文件",
                        L"All quarantined items restored")));
                    RefreshDefenderStatusAsync();
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"批量还原隔离文件失败",
                        L"Failed to restore all quarantined items")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::BrowseAndScanDefenderTarget(bool pick_folder) {
    if (browse_modal_open_ || !IsDefenderInteractive() || defender_scan_running_ || defender_op_busy_) {
        return;
    }
    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const std::wstring title(pick_folder
        ? TrZhEn(L"选择要扫描的文件夹", L"Select folder to scan")
        : TrZhEn(L"选择要扫描的文件", L"Select file to scan"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), pick_folder, title, {}, /*images_only=*/false);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }
    RunDefenderScanAsync(3, *picked);
}

void SettingsDialogWindow::BrowseAndAddDefenderExclusion(bool pick_folder) {
    if (browse_modal_open_ || !IsDefenderInteractive() || defender_op_busy_) {
        return;
    }
    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const std::wstring title(pick_folder
        ? TrZhEn(L"选择要加入排除项的文件夹", L"Select folder to exclude")
        : TrZhEn(L"选择要加入排除项的文件", L"Select file to exclude"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), pick_folder, title, {}, /*images_only=*/false);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        std::wstring path = *picked;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, path = std::move(path)]() {
            os::DefenderOpResult res = os::ModifyDefenderExclusionElevated(
                os::DefenderExclusionKind::Path, true, path);
            bus->PostCallbackToMainThread([this, weak_alive, path, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    if (defender_admin_.loaded) {
                        const bool dup = std::any_of(
                            defender_admin_.exclusion_paths.begin(),
                            defender_admin_.exclusion_paths.end(),
                            [&](const std::wstring& p) {
                                return ::_wcsicmp(p.c_str(), path.c_str()) == 0;
                            });
                        if (!dup) {
                            defender_admin_.exclusion_paths.push_back(path);
                        }
                    }
                    ShowToastInfo(std::wstring(TrZhEn(L"已添加排除项", L"Exclusion added")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(L"添加排除项失败", L"Failed to add exclusion")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::RemoveDefenderExclusionAsync(
    os::DefenderExclusionKind kind,
    std::wstring value) {
    if (!IsDefenderInteractive() || defender_op_busy_ || value.empty()) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, kind, value = std::move(value)]() {
            os::DefenderOpResult res = os::ModifyDefenderExclusionElevated(kind, false, value);
            bus->PostCallbackToMainThread([this, weak_alive, kind, value, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    auto& vec = (kind == os::DefenderExclusionKind::Process)
                        ? defender_admin_.exclusion_processes
                        : ((kind == os::DefenderExclusionKind::Extension)
                               ? defender_admin_.exclusion_extensions
                               : defender_admin_.exclusion_paths);
                    vec.erase(
                        std::remove_if(
                            vec.begin(),
                            vec.end(),
                            [&](const std::wstring& item) {
                                return ::_wcsicmp(item.c_str(), value.c_str()) == 0;
                            }),
                        vec.end());
                    ShowToastInfo(std::wstring(TrZhEn(L"已移除排除项", L"Exclusion removed")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(L"移除排除项失败", L"Failed to remove exclusion")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::SetDefenderPreferenceAsync(
    std::wstring pref_key,
    int32_t value,
    std::wstring display_label) {
    if (!IsDefenderInteractive() || defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, pref_key = std::move(pref_key), value, display_label = std::move(display_label)]() {
                os::DefenderOpResult res = os::SetDefenderPreferenceElevated(pref_key, value);
                bus->PostCallbackToMainThread([this, weak_alive, display_label, res = std::move(res)]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    defender_op_busy_ = false;
                    if (!res.ok) {
                        if (res.tamper_blocked) {
                            ShowToastWarning(std::wstring(TrZhEn(
                                L"系统篡改防护已阻止修改该项设置",
                                L"Blocked by Windows Tamper Protection")));
                        } else if (!res.user_cancelled) {
                            ShowToastWarning(I18n::IsEnglish()
                                ? std::format(L"Failed to update {}", display_label)
                                : ZhUiStr(std::format(L"修改失败：{}", display_label)));
                        }
                    }
                    RefreshDefenderStatusAsync();
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
            });
    }
}

void SettingsDialogWindow::SyncDefenderPrefsDraftFromSnapshot() {
    defender_prefs_draft_.disable_realtime_monitoring = defender_status_.disable_realtime_monitoring;
    defender_prefs_draft_.disable_behavior_monitoring = defender_status_.disable_behavior_monitoring;
    defender_prefs_draft_.disable_ioav_protection = defender_status_.disable_ioav_protection;
    defender_prefs_draft_.disable_archive_scanning = defender_status_.disable_archive_scanning;
    defender_prefs_draft_.disable_removable_drive_scanning = defender_status_.disable_removable_drive_scanning;
    defender_prefs_draft_.maps_reporting = defender_status_.maps_reporting;
    defender_prefs_draft_.submit_samples_consent = defender_status_.submit_samples_consent;
    defender_prefs_draft_.pua_protection = defender_status_.pua_protection;
    defender_prefs_draft_.controlled_folder_access = defender_status_.controlled_folder_access;
    defender_prefs_draft_.network_protection = defender_status_.network_protection;
    defender_prefs_draft_.scan_avg_cpu_load_factor = defender_status_.scan_avg_cpu_load_factor;
    defender_prefs_draft_dirty_ = false;
}

std::vector<os::DefenderPreferenceChange> SettingsDialogWindow::CollectDefenderPrefsDraftChanges() const {
    std::vector<os::DefenderPreferenceChange> changes;
    if (!defender_status_.has_preferences ||
        defender_status_.operating_mode == os::DefenderOperatingMode::Disabled) {
        return changes;
    }
    const auto& st = defender_status_;
    const auto& dr = defender_prefs_draft_;
    const bool is_passive = (st.operating_mode == os::DefenderOperatingMode::Passive);
    if (!is_passive && !st.tamper_protected) {
        if (dr.disable_realtime_monitoring != st.disable_realtime_monitoring) {
            changes.push_back({L"DisableRealtimeMonitoring", dr.disable_realtime_monitoring ? 1 : 0});
        }
        if (dr.maps_reporting != st.maps_reporting) {
            changes.push_back({L"MAPSReporting", static_cast<int32_t>(dr.maps_reporting)});
        }
        if (dr.submit_samples_consent != st.submit_samples_consent) {
            changes.push_back({L"SubmitSamplesConsent", static_cast<int32_t>(dr.submit_samples_consent)});
        }
        if (dr.disable_behavior_monitoring != st.disable_behavior_monitoring) {
            changes.push_back({L"DisableBehaviorMonitoring", dr.disable_behavior_monitoring ? 1 : 0});
        }
        if (dr.disable_ioav_protection != st.disable_ioav_protection) {
            changes.push_back({L"DisableIOAVProtection", dr.disable_ioav_protection ? 1 : 0});
        }
    }
    if (dr.pua_protection != st.pua_protection) {
        changes.push_back({L"PUAProtection", static_cast<int32_t>(dr.pua_protection)});
    }
    if (!is_passive) {
        if (dr.controlled_folder_access != st.controlled_folder_access) {
            changes.push_back({L"EnableControlledFolderAccess", static_cast<int32_t>(dr.controlled_folder_access)});
        }
        if (dr.network_protection != st.network_protection) {
            changes.push_back({L"EnableNetworkProtection", static_cast<int32_t>(dr.network_protection)});
        }
    }
    if (dr.disable_archive_scanning != st.disable_archive_scanning) {
        changes.push_back({L"DisableArchiveScanning", dr.disable_archive_scanning ? 1 : 0});
    }
    if (dr.disable_removable_drive_scanning != st.disable_removable_drive_scanning) {
        changes.push_back({L"DisableRemovableDriveScanning", dr.disable_removable_drive_scanning ? 1 : 0});
    }
    if (dr.scan_avg_cpu_load_factor != st.scan_avg_cpu_load_factor) {
        changes.push_back({L"ScanAvgCPULoadFactor", static_cast<int32_t>(dr.scan_avg_cpu_load_factor)});
    }
    return changes;
}

bool SettingsDialogWindow::HasDefenderPrefsDraftChanges() const noexcept {
    try {
        return !CollectDefenderPrefsDraftChanges().empty();
    } catch (...) {
        return false;
    }
}

void SettingsDialogWindow::UpdateDefenderPrefsDraft(
    const std::function<void(DefenderPrefsDraft&)>& mutator) {
    if (defender_op_busy_ || !defender_status_.has_preferences) {
        return;
    }
    if (!defender_prefs_draft_dirty_) {
        SyncDefenderPrefsDraftFromSnapshot();
    }
    mutator(defender_prefs_draft_);
    defender_prefs_draft_dirty_ = HasDefenderPrefsDraftChanges();
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::DiscardDefenderPrefsDraft() {
    if (defender_op_busy_) {
        return;
    }
    SyncDefenderPrefsDraftFromSnapshot();
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::ApplyDefenderPrefsBatchAsync(std::function<void()> on_applied) {
    if (defender_op_busy_) {
        return;
    }
    if (!IsDefenderInteractive() || !defender_prefs_draft_dirty_) {
        SyncDefenderPrefsDraftFromSnapshot();
        if (on_applied) {
            on_applied();
        }
        return;
    }
    std::vector<os::DefenderPreferenceChange> changes = CollectDefenderPrefsDraftChanges();
    if (changes.empty()) {
        SyncDefenderPrefsDraftFromSnapshot();
        if (on_applied) {
            on_applied();
            return;
        }
        if (root_widget_ && active_tab_ == NavTab::Security) {
            root_widget_->RebuildRows();
        }
        return;
    }
    defender_op_busy_ = true;
    defender_busy_label_ = std::wstring(TrZhEn(L"正在应用防护设置...", L"Applying protection settings..."));
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, changes = std::move(changes), on_applied = std::move(on_applied)]() mutable {
                os::DefenderOpResult res = os::SetDefenderPreferencesBatchElevated(changes);
                os::DefenderStatusSnapshot snap = os::QueryDefenderStatusSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, res = std::move(res), snap = std::move(snap),
                     on_applied = std::move(on_applied)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        defender_op_busy_ = false;
                        defender_busy_label_.clear();
                        defender_status_ = std::move(snap);
                        defender_status_loaded_ = true;
                        if (res.ok) {
                            SyncDefenderPrefsDraftFromSnapshot();
                            if (on_applied) {
                                on_applied();
                                return;
                            }
                        } else {
                            defender_prefs_draft_dirty_ = HasDefenderPrefsDraftChanges();
                            if (res.tamper_blocked) {
                                ShowToastWarning(std::wstring(TrZhEn(
                                    L"系统篡改防护已阻止修改部分设置",
                                    L"Some changes were blocked by Windows Tamper Protection")));
                            } else if (!res.user_cancelled) {
                                ShowToastWarning(std::wstring(TrZhEn(
                                    L"防护设置应用失败",
                                    L"Failed to apply protection settings")));
                            }
                        }
                        if (is_visible_ && mode_ == DialogMode::FullSettings &&
                            active_tab_ == NavTab::Security && root_widget_) {
                            root_widget_->RebuildRows();
                        }
                    });
            });
    }
}

void SettingsDialogWindow::DismissSecurityHealthAlertAsync(
    os::SecurityHealthPillar pillar,
    uint32_t status_code) {
    if (defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, pillar, status_code]() {
            os::DefenderOpResult res = os::DismissSecurityHealthAlert(pillar, status_code);
            bus->PostCallbackToMainThread(
                [this, weak_alive, pillar, status_code, res = std::move(res)]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    defender_op_busy_ = false;
                    if (res.ok) {
                        auto& alerts = defender_status_.security_health_alerts;
                        alerts.erase(
                            std::remove_if(
                                alerts.begin(),
                                alerts.end(),
                                [pillar, status_code](const os::SecurityHealthAlert& a) {
                                    return a.pillar == pillar && a.status_code == status_code;
                                }),
                            alerts.end());
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"已忽略该安全提醒",
                            L"Security alert dismissed")));
                        if (root_widget_ && active_tab_ == NavTab::Security) {
                            root_widget_->RebuildRows();
                        }
                        RefreshDefenderStatusAsync();
                    } else if (!res.user_cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"忽略安全提醒失败",
                            L"Failed to dismiss security alert")));
                        if (root_widget_ && active_tab_ == NavTab::Security) {
                            root_widget_->RebuildRows();
                        }
                    } else if (root_widget_ && active_tab_ == NavTab::Security) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        const os::DefenderOpResult res = os::DismissSecurityHealthAlert(pillar, status_code);
        defender_op_busy_ = false;
        if (res.ok) {
            RefreshDefenderStatusAsync();
        }
    }
}

void SettingsDialogWindow::LaunchWindowsFirewallCpl() {
    os::LaunchRequest req{};
    req.target = L"control.exe";
    req.arguments = L"firewall.cpl";
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

} // namespace liteshell::modules
