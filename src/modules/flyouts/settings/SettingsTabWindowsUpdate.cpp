#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::ShowWuPauseDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    struct PausePreset {
        int32_t days;
        const wchar_t* zh;
        const wchar_t* en;
    };
    static constexpr std::array<PausePreset, 6> kPresets = {{
        {7,   L"7 天",   L"7 days"},
        {14,  L"14 天",  L"14 days"},
        {35,  L"35 天",  L"35 days"},
        {90,  L"90 天",  L"90 days"},
        {180, L"180 天", L"180 days"},
        {365, L"365 天", L"365 days"},
    }};

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kPresets.size());
    auto alive = owner_->alive_token_;
    for (const auto& p : kPresets) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(TrZhEn(p.zh, p.en));
        item.on_invoke = [this, alive, days = p.days]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            owner_->SetWindowsUpdatePauseAsync(days, false, false);
        };
        items.push_back(std::move(item));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = (std::max)(128.0f, ComputeDropdownMenuMinWidthDip(anchor_px));
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::SettingsRootWidget::ShowWuDeferQualityDropdownMenu(int32_t current_days, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<int32_t, 5> kDays = {0, 7, 14, 21, 30};
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kDays.size());
    auto alive = owner_->alive_token_;
    for (int32_t d : kDays) {
        ui::PopupMenuItem item{};
        item.label = (d == 0)
            ? std::wstring(TrZhEn(L"不延迟", L"None"))
            : (I18n::IsEnglish()
                   ? std::format(L"{} days", d)
                   : ZhUiStr(std::format(L"{} 天", d)));
        item.is_checked = (d == current_days);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, d]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            owner_->UpdateWuPolicyDraft([d](os::WindowsUpdatePolicyBatch& b) {
                b.defer_quality_days = d;
            });
        };
        items.push_back(std::move(item));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = (std::max)(128.0f, ComputeDropdownMenuMinWidthDip(anchor_px));
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::SettingsRootWidget::BuildWindowsUpdateTab() {
    const auto& pol = owner_->wu_policy_;
    const auto& cat = owner_->wu_catalog_;
    const bool busy = owner_->wu_scanning_online_ || owner_->wu_installing_ || owner_->wu_op_busy_;
    const bool reboot_pending =
        (pol.pending_reboot != os::PendingUpdateRebootState::None) ||
        cat.wua_reboot_required ||
        !cat.pending_reboot_updates.empty();

    auto format_size = [](uint64_t bytes) -> std::wstring {
        if (bytes == 0) {
            return {};
        }
        if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
            return std::format(L"{:.2f} GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        }
        if (bytes >= 1024ULL * 1024ULL) {
            return std::format(L"{:.1f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        }
        return std::format(L"{} KB", (std::max<uint64_t>)(1ULL, bytes / 1024ULL));
    };

    auto format_cat_label = [](os::WindowsUpdateCategory c) -> std::wstring_view {
        switch (c) {
            case os::WindowsUpdateCategory::SecurityQuality:
                return TrZhEn(L"安全与质量", L"Quality");
            case os::WindowsUpdateCategory::Driver:
                return TrZhEn(L"驱动", L"Driver");
            case os::WindowsUpdateCategory::Feature:
                return TrZhEn(L"功能", L"Feature");
            case os::WindowsUpdateCategory::Defender:
                return L"Defender";
            case os::WindowsUpdateCategory::Other:
            default:
                return TrZhEn(L"其他", L"Other");
        }
    };

    auto is_id_selected = [&](const std::wstring& uid) -> bool {
        return std::find(
                   owner_->wu_selected_ids_.begin(),
                   owner_->wu_selected_ids_.end(),
                   uid) != owner_->wu_selected_ids_.end();
    };

    // --------------------------------------------------------------------
    // Group 1: Windows Update Status Overview
    // --------------------------------------------------------------------
    AddSectionHeader(std::wstring(TrZhEn(L"Windows 更新", L"Windows Update")));

    // Top Banner: Pending Reboot / Shutdown Commit (placed directly under section header)
    if (reboot_pending) {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"需要重启以完成更新", L"Restart required"));
        r.badge_text = std::wstring(TrZhEn(L"待重启", L"Pending"));
        if (!cat.pending_reboot_updates.empty()) {
            std::wstring joined;
            const size_t show_cnt = (std::min<size_t>)(cat.pending_reboot_updates.size(), 3u);
            for (size_t i = 0; i < show_cnt; ++i) {
                if (i > 0) {
                    joined += I18n::IsEnglish() ? L", " : L"、";
                }
                const auto& item = cat.pending_reboot_updates[i];
                joined += !item.kb_article.empty() ? item.kb_article : item.title;
            }
            if (cat.pending_reboot_updates.size() > show_cnt) {
                joined += I18n::IsEnglish()
                    ? std::format(L" +{} more", cat.pending_reboot_updates.size() - show_cnt)
                    : std::format(L" 等 {} 项", cat.pending_reboot_updates.size());
            }
            r.subtitle = I18n::IsEnglish()
                ? std::format(L"{} update(s) installed ({}) — restart to finish",
                              cat.pending_reboot_updates.size(),
                              joined)
                : ZhUiStr(std::format(L"已安装 {} 项更新（{}），重启后生效",
                                      cat.pending_reboot_updates.size(),
                                      joined));
        }
        r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
        r.exclude_from_unified_width = true;

        InlineActionBtn reboot_btn{};
        reboot_btn.label = std::wstring(TrZhEn(L"更新并重启", L"Update & restart"));
        reboot_btn.icon = core::FluentIconGlyph::Restart;
        reboot_btn.accent = true;
        reboot_btn.on_click = [this](const RectI&) {
            if (owner_) {
                owner_->SetActiveModal(OverlayModalKind::WuRebootConfirm);
                RequestFocus();
                Invalidate();
            }
        };
        r.buttons.push_back(std::move(reboot_btn));

        InlineActionBtn shut_btn{};
        shut_btn.label = std::wstring(TrZhEn(L"更新并关机", L"Update & shut down"));
        shut_btn.icon = core::FluentIconGlyph::PowerButton;
        shut_btn.on_click = [this](const RectI&) {
            if (owner_) {
                owner_->SetActiveModal(OverlayModalKind::WuShutdownConfirm);
                RequestFocus();
                Invalidate();
            }
        };
        r.buttons.push_back(std::move(shut_btn));

        rows_.push_back(std::move(r));
    }

    {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.exclude_from_unified_width = true;

        const std::wstring ver_str = pol.os_display_version.empty()
            ? L"Windows 11"
            : std::format(L"Windows 11 {}", pol.os_display_version);
        r.title = pol.os_build.empty()
            ? ver_str
            : std::format(L"{} ({})", ver_str, pol.os_build);

        if (owner_->wu_installing_) {
            const auto& p = owner_->wu_install_progress_;
            if (p.phase == 1) {
                r.badge_text = I18n::IsEnglish()
                    ? std::format(L"Downloading {}%", p.percent)
                    : ZhUiStr(std::format(L"下载中 {}%", p.percent));
            } else if (p.phase == 2) {
                r.badge_text = I18n::IsEnglish()
                    ? std::format(L"Installing {}%", p.percent)
                    : ZhUiStr(std::format(L"安装中 {}%", p.percent));
            } else {
                r.badge_text = std::wstring(TrZhEn(L"准备中...", L"Preparing..."));
            }
            r.progress_ratio = std::clamp(static_cast<float>(p.percent) / 100.0f, 0.02f, 1.0f);
            if (!p.current_title.empty()) {
                r.subtitle = (p.total_count > 1)
                    ? std::format(L"({}/{}) {}", (std::max)(1, p.current_index), p.total_count, p.current_title)
                    : p.current_title;
            } else {
                r.subtitle = owner_->wu_busy_label_.empty()
                    ? std::wstring(TrZhEn(L"正在下载并安装所选更新...", L"Downloading and installing selected updates..."))
                    : owner_->wu_busy_label_;
            }
        } else if (owner_->wu_scanning_online_) {
            r.badge_text = std::wstring(TrZhEn(L"检查中...", L"Checking..."));
        } else if (owner_->wu_loading_ && !owner_->wu_loaded_) {
            r.badge_text = std::wstring(TrZhEn(L"读取中", L"Loading"));
        } else if (!owner_->wu_busy_label_.empty()) {
            r.badge_text = std::wstring(TrZhEn(L"处理中", L"Working"));
            r.subtitle = owner_->wu_busy_label_;
        } else {
            if (pol.is_paused) {
                r.badge_text = std::wstring(TrZhEn(L"已暂停", L"Paused"));
                if (!pol.pause_expiry_local.empty()) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Paused until {} ({}d left)", pol.pause_expiry_local, pol.pause_remaining_days)
                        : ZhUiStr(std::format(L"暂停至 {}（剩 {} 天）", pol.pause_expiry_local, pol.pause_remaining_days));
                }
            } else {
                if (!cat.pending_updates.empty()) {
                    r.badge_text = I18n::IsEnglish()
                        ? std::format(L"{} available", cat.pending_updates.size())
                        : ZhUiStr(std::format(L"{} 项可用", cat.pending_updates.size()));
                } else if (reboot_pending) {
                    r.badge_text = std::wstring(TrZhEn(L"等待重启", L"Restart pending"));
                } else {
                    r.badge_text = std::wstring(TrZhEn(L"已是最新", L"Up to date"));
                }
                if (!cat.last_search_local.empty()) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Last checked: {}", cat.last_search_local)
                        : ZhUiStr(std::format(L"上次检查：{}", cat.last_search_local));
                }
            }
        }

        r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

        if (owner_->wu_scanning_online_ || owner_->wu_installing_) {
            InlineActionBtn cancel_btn{};
            cancel_btn.label = std::wstring(TrZhEn(L"取消", L"Cancel"));
            cancel_btn.danger = true;
            cancel_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->CancelWindowsUpdateScanOrInstall();
            };
            r.buttons.push_back(std::move(cancel_btn));
        } else if (pol.is_paused) {
            InlineActionBtn resume_scan_btn{};
            resume_scan_btn.label = std::wstring(TrZhEn(L"恢复并检查", L"Resume & check"));
            resume_scan_btn.icon = core::FluentIconGlyph::Refresh;
            resume_scan_btn.accent = true;
            resume_scan_btn.enabled = !busy;
            resume_scan_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->SetWindowsUpdatePauseAsync(0, false, true);
            };
            r.buttons.push_back(std::move(resume_scan_btn));
        } else {
            InlineActionBtn check_btn{};
            check_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
            check_btn.icon = core::FluentIconGlyph::Refresh;
            check_btn.accent = true;
            check_btn.enabled = !busy;
            check_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->RefreshWindowsUpdateSnapshotAsync(true);
            };
            r.buttons.push_back(std::move(check_btn));
        }

        rows_.push_back(std::move(r));
    }

    // --------------------------------------------------------------------
    // Group 2: Available Updates (Dedicated Section with Checkable Items)
    // --------------------------------------------------------------------
    if (!cat.pending_updates.empty()) {
        size_t selected_count = 0;
        bool all_selected_downloaded = true;
        bool has_driver = false;
        bool has_non_driver = false;
        for (const auto& u : cat.pending_updates) {
            if (is_id_selected(u.update_id)) {
                ++selected_count;
                if (!u.is_downloaded) {
                    all_selected_downloaded = false;
                }
            }
            if (u.category == os::WindowsUpdateCategory::Driver) {
                has_driver = true;
            } else {
                has_non_driver = true;
            }
        }

        std::vector<InlineActionBtn> hdr_btns;
        if (cat.pending_updates.size() > 1 && has_driver && has_non_driver) {
            InlineActionBtn non_drv_btn{};
            non_drv_btn.label = std::wstring(TrZhEn(L"排除驱动", L"Exclude drivers"));
            non_drv_btn.enabled = !busy;
            non_drv_btn.on_click = [this](const RectI&) {
                if (!owner_) return;
                owner_->wu_selected_ids_.clear();
                for (const auto& u : owner_->wu_catalog_.pending_updates) {
                    if (u.category != os::WindowsUpdateCategory::Driver) {
                        owner_->wu_selected_ids_.push_back(u.update_id);
                    }
                }
                RebuildRows();
            };
            hdr_btns.push_back(std::move(non_drv_btn));
        }

        if (cat.pending_updates.size() > 1) {
            const bool all_sel = (selected_count == cat.pending_updates.size());
            InlineActionBtn all_btn{};
            all_btn.label = all_sel
                ? std::wstring(TrZhEn(L"全不选", L"Clear"))
                : std::wstring(TrZhEn(L"全选", L"Select all"));
            all_btn.enabled = !busy;
            all_btn.on_click = [this, all_sel](const RectI&) {
                if (!owner_) return;
                owner_->wu_selected_ids_.clear();
                if (!all_sel) {
                    for (const auto& u : owner_->wu_catalog_.pending_updates) {
                        owner_->wu_selected_ids_.push_back(u.update_id);
                    }
                }
                RebuildRows();
            };
            hdr_btns.push_back(std::move(all_btn));
        }

        const bool install_only = (selected_count > 0 && all_selected_downloaded);
        InlineActionBtn install_btn{};
        install_btn.label = install_only
            ? std::wstring(TrZhEn(L"安装", L"Install"))
            : std::wstring(TrZhEn(L"下载并安装", L"Download & install"));
        install_btn.icon = install_only
            ? core::FluentIconGlyph::WindowsUpdate
            : core::FluentIconGlyph::Download;
        install_btn.accent = true;
        install_btn.enabled = !busy && selected_count > 0;
        install_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->InstallSelectedWindowsUpdatesAsync();
        };
        hdr_btns.push_back(std::move(install_btn));

        AddSectionHeader(
            I18n::IsEnglish()
                ? std::format(L"Available updates ({})", cat.pending_updates.size())
                : ZhUiStr(std::format(L"可用更新 ({})", cat.pending_updates.size())),
            std::move(hdr_btns));

        for (const auto& item : cat.pending_updates) {
            const bool sel = is_id_selected(item.update_id);
            SettingRow ur{};
            ur.kind = RowKind::ActionPair;
            ur.title = item.title;
            ur.badge_text = std::wstring(format_cat_label(item.category));
            ur.checkable = true;
            ur.checked = sel;
            ur.enabled = !busy;
            ur.exclude_from_unified_width = true;
            ur.on_check = [this, uid = item.update_id](bool next_checked) {
                if (!owner_) return;
                auto& vec = owner_->wu_selected_ids_;
                if (!next_checked) {
                    vec.erase(std::remove(vec.begin(), vec.end(), uid), vec.end());
                } else if (std::find(vec.begin(), vec.end(), uid) == vec.end()) {
                    vec.push_back(uid);
                }
                RebuildRows();
            };

            std::wstring sub;
            if (!item.kb_article.empty()) {
                sub += item.kb_article;
            }
            const std::wstring sz = format_size(item.max_download_bytes);
            if (!sz.empty()) {
                if (!sub.empty()) sub += L" · ";
                sub += sz;
            }
            if (item.is_downloaded) {
                if (!sub.empty()) sub += L" · ";
                sub += TrZhEn(L"已下载", L"Downloaded");
            }
            if (item.reboot_required) {
                if (!sub.empty()) sub += L" · ";
                sub += TrZhEn(L"需重启", L"Restart required");
            }
            ur.subtitle = std::move(sub);
            ur.height_dip = ur.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

            InlineActionBtn hide_btn{};
            hide_btn.label = std::wstring(TrZhEn(L"隐藏", L"Hide"));
            hide_btn.enabled = !busy;
            hide_btn.on_click = [this, uid = item.update_id](const RectI&) {
                if (owner_) owner_->SetWindowsUpdateHiddenAsync(uid, true);
            };
            ur.buttons.push_back(std::move(hide_btn));

            rows_.push_back(std::move(ur));
        }
    }

    // --------------------------------------------------------------------
    // Group 3: Update Options (All Editions)
    // --------------------------------------------------------------------
    AddSectionHeader(std::wstring(TrZhEn(L"更新选项", L"Update options")));

    // Pause updates
    {
        SettingRow r{};
        r.title = std::wstring(TrZhEn(L"暂停更新", L"Pause updates"));
        r.exclude_from_unified_width = true;
        if (pol.is_paused) {
            r.kind = RowKind::ActionPair;
            r.height_dip = kCardRowTallHeightDip;
            r.subtitle = I18n::IsEnglish()
                ? std::format(L"Until {} ({}d left)", pol.pause_expiry_local, pol.pause_remaining_days)
                : ZhUiStr(std::format(L"至 {}（剩 {} 天）", pol.pause_expiry_local, pol.pause_remaining_days));

            InlineActionBtn pick_btn{};
            pick_btn.label = std::wstring(TrZhEn(L"重设", L"Change"));
            pick_btn.dropdown_chevron = true;
            pick_btn.enabled = !busy;
            pick_btn.on_click = [this](const RectI& anchor_px) {
                ShowWuPauseDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(pick_btn));

            InlineActionBtn ext_btn{};
            ext_btn.label = std::wstring(TrZhEn(L"+35 天", L"+35d"));
            ext_btn.enabled = !busy;
            ext_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->SetWindowsUpdatePauseAsync(35, true, false);
            };
            r.buttons.push_back(std::move(ext_btn));

            InlineActionBtn res_btn{};
            res_btn.label = std::wstring(TrZhEn(L"恢复", L"Resume"));
            res_btn.accent = true;
            res_btn.enabled = !busy;
            res_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->SetWindowsUpdatePauseAsync(0, false, false);
            };
            r.buttons.push_back(std::move(res_btn));
        } else {
            r.kind = RowKind::Dropdown;
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn pick_btn{};
            pick_btn.label = std::wstring(TrZhEn(L"选择时长", L"Pause for..."));
            pick_btn.dropdown_chevron = true;
            pick_btn.min_width_dip = 128.0f;
            pick_btn.enabled = !busy;
            pick_btn.on_click = [this](const RectI& anchor_px) {
                ShowWuPauseDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(pick_btn));
        }
        rows_.push_back(std::move(r));
    }

    // Active hours (click to open dual scroll-wheel picker)
    {
        SettingRow r{};
        r.kind = RowKind::Dropdown;
        r.title = std::wstring(TrZhEn(L"活跃时间", L"Active hours"));
        r.subtitle = std::wstring(TrZhEn(
            L"此期间不自动重启设备",
            L"Device won't restart automatically during these hours"));
        r.height_dip = kCardRowTallHeightDip;

        InlineActionBtn time_btn{};
        time_btn.label = std::format(L"{:02d}:00 – {:02d}:00", pol.active_hours_start, pol.active_hours_end);
        time_btn.dropdown_chevron = true;
        time_btn.min_width_dip = 128.0f;
        time_btn.enabled = !busy;
        time_btn.on_click = [this, s = pol.active_hours_start, e = pol.active_hours_end](const RectI&) {
            OpenActiveHoursPickerModal(s, e);
        };
        r.buttons.push_back(std::move(time_btn));
        rows_.push_back(std::move(r));
    }

    // Toggle: Get latest updates as soon as available
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"尽早获取最新更新", L"Get latest updates as soon as available"));
        r.subtitle = std::wstring(TrZhEn(
            L"优先接收非安全功能与体验更新",
            L"Receive non-security feature updates earlier"));
        r.height_dip = kCardRowTallHeightDip;
        r.enabled = !busy;
        r.toggle_on = pol.continuous_innovation_opted_in;
        r.on_toggle = [this](bool on) {
            if (owner_) {
                owner_->SetWindowsUpdateUxPrefAsync(
                    L"continuous_innovation",
                    on ? 1 : 0,
                    0);
            }
        };
        rows_.push_back(std::move(r));
    }

    // Toggle: Restart notifications
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"需要重启时通知", L"Notify when a restart is required"));
        r.height_dip = kCardRowCompactHeightDip;
        r.enabled = !busy;
        r.toggle_on = pol.restart_notifications_allowed;
        r.on_toggle = [this](bool on) {
            if (owner_) {
                owner_->SetWindowsUpdateUxPrefAsync(
                    L"restart_notify",
                    on ? 1 : 0,
                    0);
            }
        };
        rows_.push_back(std::move(r));
    }

    // --------------------------------------------------------------------
    // Group 4: Update Policies (Pro / Enterprise / Education)
    // Staged locally and applied in a single UAC batch to avoid per-click elevation.
    // --------------------------------------------------------------------
    if (pol.is_pro_or_higher) {
        os::WindowsUpdatePolicyBatch eff{};
        if (owner_->wu_policy_draft_dirty_) {
            eff = owner_->wu_policy_draft_;
        } else {
            eff.au_options = (pol.au_options == 2 || pol.au_options == 3) ? pol.au_options : 0;
            eff.defer_quality_days = std::clamp(pol.defer_quality_days, 0, 30);
            eff.target_release_locked = pol.target_release_locked;
            eff.target_release_version = pol.target_release_version;
            eff.exclude_drivers = pol.exclude_drivers;
            eff.p2p_delivery_disabled = pol.p2p_delivery_disabled;
        }

        std::vector<InlineActionBtn> pol_hdr_btns;
        if (owner_->wu_policy_draft_dirty_) {
            InlineActionBtn discard_btn{};
            discard_btn.label = std::wstring(TrZhEn(L"撤销", L"Discard"));
            discard_btn.enabled = !busy;
            discard_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->DiscardWuPolicyDraft();
            };
            pol_hdr_btns.push_back(std::move(discard_btn));

            InlineActionBtn apply_btn{};
            apply_btn.label = std::wstring(TrZhEn(L"应用策略", L"Apply policies"));
            apply_btn.icon = core::FluentIconGlyph::ShieldAdmin;
            apply_btn.accent = true;
            apply_btn.enabled = !busy;
            apply_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->ApplyWindowsUpdatePolicyBatchAsync();
            };
            pol_hdr_btns.push_back(std::move(apply_btn));
        }
        AddSectionHeader(
            std::wstring(TrZhEn(L"更新策略", L"Update policies")),
            std::move(pol_hdr_btns));

        // Auto-update mode (0=Auto install/Default, 3=Download only, 2=Notify only)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"自动更新模式", L"Auto-update mode"));
            r.height_dip = kCardRowCompactHeightDip;
            r.enabled = !busy;
            r.segments = {
                std::wstring(TrZhEn(L"自动安装", L"Auto install")),
                std::wstring(TrZhEn(L"仅下载", L"Download")),
                std::wstring(TrZhEn(L"仅通知", L"Notify")),
            };
            r.active_segment = (eff.au_options == 3) ? 1u : ((eff.au_options == 2) ? 2u : 0u);
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_) return;
                const int32_t au_val = (idx == 1) ? 3 : ((idx == 2) ? 2 : 0);
                owner_->UpdateWuPolicyDraft([au_val](os::WindowsUpdatePolicyBatch& b) {
                    b.au_options = au_val;
                });
            };
            rows_.push_back(std::move(r));
        }

        // Defer quality updates (0..30 days)
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"延迟质量更新", L"Defer quality updates"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn def_btn{};
            def_btn.label = (eff.defer_quality_days == 0)
                ? std::wstring(TrZhEn(L"不延迟", L"None"))
                : (I18n::IsEnglish()
                       ? std::format(L"{} days", eff.defer_quality_days)
                       : ZhUiStr(std::format(L"{} 天", eff.defer_quality_days)));
            def_btn.dropdown_chevron = true;
            def_btn.min_width_dip = 128.0f;
            def_btn.enabled = !busy;
            def_btn.on_click = [this, d = eff.defer_quality_days](const RectI& anchor_px) {
                ShowWuDeferQualityDropdownMenu(d, anchor_px);
            };
            r.buttons.push_back(std::move(def_btn));
            rows_.push_back(std::move(r));
        }

        // TargetReleaseVersion lock
        {
            const std::wstring cur_ver = pol.os_display_version.empty()
                ? L"24H2"
                : pol.os_display_version;
            const std::wstring& locked_ver =
                (eff.target_release_locked && !eff.target_release_version.empty())
                    ? eff.target_release_version
                    : cur_ver;
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = I18n::IsEnglish()
                ? std::format(L"Lock feature version ({})", locked_ver)
                : ZhUiStr(std::format(L"锁定功能版本 ({})", locked_ver));
            r.subtitle = std::wstring(TrZhEn(
                L"继续接收安全更新，不跨年度大版本升级",
                L"Keep security patches without annual feature upgrades"));
            r.height_dip = kCardRowTallHeightDip;
            r.enabled = !busy;
            r.toggle_on = eff.target_release_locked;
            r.on_toggle = [this, cur_ver](bool on) {
                if (owner_) {
                    owner_->UpdateWuPolicyDraft([on, cur_ver](os::WindowsUpdatePolicyBatch& b) {
                        b.target_release_locked = on;
                        b.target_release_version = on ? cur_ver : std::wstring{};
                    });
                }
            };
            rows_.push_back(std::move(r));
        }

        // Exclude driver updates
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"排除驱动程序更新", L"Exclude driver updates"));
            r.height_dip = kCardRowCompactHeightDip;
            r.enabled = !busy;
            r.toggle_on = eff.exclude_drivers;
            r.on_toggle = [this](bool on) {
                if (owner_) {
                    owner_->UpdateWuPolicyDraft([on](os::WindowsUpdatePolicyBatch& b) {
                        b.exclude_drivers = on;
                    });
                }
            };
            rows_.push_back(std::move(r));
        }

        // Disable Delivery Optimization P2P uploads
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"禁止向其他设备分发更新", L"Disable update sharing (P2P)"));
            r.subtitle = std::wstring(TrZhEn(
                L"不将本机下载的更新缓存上传给其他电脑",
                L"Don't upload cached updates to other PCs"));
            r.height_dip = kCardRowTallHeightDip;
            r.enabled = !busy;
            r.toggle_on = eff.p2p_delivery_disabled;
            r.on_toggle = [this](bool on) {
                if (owner_) {
                    owner_->UpdateWuPolicyDraft([on](os::WindowsUpdatePolicyBatch& b) {
                        b.p2p_delivery_disabled = on;
                    });
                }
            };
            rows_.push_back(std::move(r));
        }
    }

    // --------------------------------------------------------------------
    // Group 5: History & Management (Collapsible Disclosures)
    // --------------------------------------------------------------------
    AddSectionHeader(std::wstring(TrZhEn(L"记录与管理", L"History & management")));

    // Disclosure: Uninstall updates
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(L"卸载更新", L"Uninstall updates"));
        r.badge_text = owner_->wu_uninstallable_.empty()
            ? std::wstring(TrZhEn(L"无", L"None"))
            : (I18n::IsEnglish()
                   ? std::format(L"{}", owner_->wu_uninstallable_.size())
                   : ZhUiStr(std::format(L"{} 项", owner_->wu_uninstallable_.size())));
        r.toggle_on = owner_->wu_show_uninstall_;
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next_val) {
            if (owner_) {
                owner_->wu_show_uninstall_ = next_val;
                RebuildRows();
            }
        };
        rows_.push_back(std::move(r));

        if (owner_->wu_show_uninstall_) {
            if (owner_->wu_uninstallable_.empty()) {
                SettingRow empty{};
                empty.kind = RowKind::EmptyHint;
                empty.is_child_row = true;
                empty.title = std::wstring(TrZhEn(
                    L"当前没有可卸载的更新",
                    L"No uninstallable updates found"));
                empty.height_dip = kCardRowCompactHeightDip;
                rows_.push_back(std::move(empty));
            } else {
                for (const auto& kb : owner_->wu_uninstallable_) {
                    SettingRow kr{};
                    kr.kind = RowKind::ActionPair;
                    kr.is_child_row = true;
                    kr.exclude_from_unified_width = true;
                    kr.title = kb.title;
                    if (!kb.kb_digits.empty()) {
                        kr.badge_text = L"KB" + kb.kb_digits;
                    }
                    kr.subtitle = kb.install_date_local.empty()
                        ? kb.package_identity
                        : kb.install_date_local;
                    kr.height_dip = kCardRowTallHeightDip;

                    InlineActionBtn uninst_btn{};
                    uninst_btn.label = std::wstring(TrZhEn(L"卸载", L"Uninstall"));
                    uninst_btn.icon = core::FluentIconGlyph::Delete;
                    uninst_btn.danger = true;
                    uninst_btn.enabled = !busy;
                    uninst_btn.on_click = [this, item = kb](const RectI&) {
                        if (owner_) {
                            owner_->wu_pending_uninstall_item_ = item;
                            owner_->SetActiveModal(OverlayModalKind::WuUninstallConfirm);
                            RequestFocus();
                            Invalidate();
                        }
                    };
                    kr.buttons.push_back(std::move(uninst_btn));
                    rows_.push_back(std::move(kr));
                }
            }
        }
    }

    // Disclosure: Update history
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(L"更新历史记录", L"Update history"));
        r.badge_text = cat.recent_history.empty()
            ? std::wstring(TrZhEn(L"无", L"None"))
            : (I18n::IsEnglish()
                   ? std::format(L"{}", cat.recent_history.size())
                   : ZhUiStr(std::format(L"{} 项", cat.recent_history.size())));
        r.toggle_on = owner_->wu_show_history_;
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next_val) {
            if (owner_) {
                owner_->wu_show_history_ = next_val;
                RebuildRows();
            }
        };
        rows_.push_back(std::move(r));

        if (owner_->wu_show_history_) {
            if (cat.recent_history.empty()) {
                SettingRow empty{};
                empty.kind = RowKind::EmptyHint;
                empty.is_child_row = true;
                empty.title = std::wstring(TrZhEn(L"暂无更新记录", L"No update history"));
                empty.height_dip = kCardRowCompactHeightDip;
                rows_.push_back(std::move(empty));
            } else {
                for (const auto& h : cat.recent_history) {
                    SettingRow hr{};
                    hr.kind = RowKind::ActionPair;
                    hr.is_child_row = true;
                    hr.title = h.title;
                    hr.subtitle = h.date_local;
                    if (h.operation == 2) {
                        hr.badge_text = std::wstring(TrZhEn(L"已卸载", L"Uninstalled"));
                    } else if (h.result_code == 2 || h.result_code == 3) {
                        hr.badge_text = std::wstring(TrZhEn(L"成功", L"Succeeded"));
                    } else if (h.result_code == 4) {
                        hr.badge_text = std::wstring(TrZhEn(L"失败", L"Failed"));
                    } else if (h.result_code == 5) {
                        hr.badge_text = std::wstring(TrZhEn(L"已取消", L"Aborted"));
                    } else if (h.result_code == 1 && os::IsPendingRebootWuHResult(h.hresult)) {
                        hr.badge_text = std::wstring(TrZhEn(L"待重启", L"Pending restart"));
                    } else {
                        hr.badge_text = std::wstring(TrZhEn(L"进行中", L"In progress"));
                    }
                    hr.height_dip = h.date_local.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
                    rows_.push_back(std::move(hr));
                }
            }
        }
    }

    // Disclosure: Hidden updates (only shown when present)
    if (!cat.hidden_updates.empty()) {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(L"已隐藏的更新", L"Hidden updates"));
        r.badge_text = I18n::IsEnglish()
            ? std::format(L"{}", cat.hidden_updates.size())
            : ZhUiStr(std::format(L"{} 项", cat.hidden_updates.size()));
        r.toggle_on = owner_->wu_show_hidden_;
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next_val) {
            if (owner_) {
                owner_->wu_show_hidden_ = next_val;
                RebuildRows();
            }
        };
        rows_.push_back(std::move(r));

        if (owner_->wu_show_hidden_) {
            for (const auto& h : cat.hidden_updates) {
                SettingRow hr{};
                hr.kind = RowKind::ActionPair;
                hr.is_child_row = true;
                hr.exclude_from_unified_width = true;
                hr.title = h.title;
                hr.badge_text = std::wstring(format_cat_label(h.category));
                hr.subtitle = h.kb_article;
                hr.height_dip = h.kb_article.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                InlineActionBtn unhide_btn{};
                unhide_btn.label = std::wstring(TrZhEn(L"取消隐藏", L"Unhide"));
                unhide_btn.enabled = !busy;
                unhide_btn.on_click = [this, uid = h.update_id](const RectI&) {
                    if (owner_) owner_->SetWindowsUpdateHiddenAsync(uid, false);
                };
                hr.buttons.push_back(std::move(unhide_btn));
                rows_.push_back(std::move(hr));
            }
        }
    }
}

void SettingsDialogWindow::RefreshWindowsUpdatePolicyOnly(bool rebuild_now) {
    wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();
    if (!wu_policy_draft_dirty_) {
        SyncWuPolicyDraftFromSnapshot();
    }
    if (rebuild_now && is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::RefreshWindowsUpdateSnapshotAsync(bool online_scan, bool rebuild_now) {
    // Immediate fast registry snapshot (<5ms) so Pause / Policies / Pending Reboot appear instantly
    wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();
    if (online_scan) {
        if (wu_scanning_online_ || wu_installing_ || wu_op_busy_) {
            return;
        }
        wu_scanning_online_ = true;
    } else {
        if (wu_installing_ || wu_scanning_online_ || wu_loading_) {
            return;
        }
        wu_loading_ = true;
    }

    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    wu_cancel_token_ = cancel_tok;
    const uint64_t req_seq = ++wu_query_seq_;

    if (rebuild_now && is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq, online_scan, cancel_tok]() {
            os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
            os::WindowsUpdateCatalogSnapshot cat =
                os::QueryWindowsUpdateCatalogSnapshot(online_scan, cancel_tok.get());
            std::vector<os::UninstallableKbItem> uninst = os::QueryUninstallableUpdates();

            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, online_scan,
                 pol = std::move(pol),
                 cat = std::move(cat),
                 uninst = std::move(uninst)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != wu_query_seq_) {
                        return;
                    }
                    wu_loading_ = false;
                    wu_scanning_online_ = false;
                    wu_policy_ = std::move(pol);
                    wu_uninstallable_ = std::move(uninst);

                    if (cat.cancelled) {
                        ShowToastInfo(std::wstring(TrZhEn(L"已取消检查更新", L"Update check cancelled")));
                    } else if (cat.query_succeeded) {
                        wu_catalog_ = std::move(cat);
                        wu_loaded_ = true;
                        wu_refreshed_at_ = std::chrono::steady_clock::now();
                        // Keep only still-present selections; on fresh scan auto-select non-drivers if none selected
                        std::vector<std::wstring> kept;
                        for (const auto& u : wu_catalog_.pending_updates) {
                            if (std::find(wu_selected_ids_.begin(), wu_selected_ids_.end(), u.update_id) !=
                                wu_selected_ids_.end()) {
                                kept.push_back(u.update_id);
                            }
                        }
                        if (kept.empty() && !wu_catalog_.pending_updates.empty()) {
                            for (const auto& u : wu_catalog_.pending_updates) {
                                if (u.category != os::WindowsUpdateCategory::Driver) {
                                    kept.push_back(u.update_id);
                                }
                            }
                            if (kept.empty()) {
                                for (const auto& u : wu_catalog_.pending_updates) {
                                    kept.push_back(u.update_id);
                                }
                            }
                        }
                        wu_selected_ids_ = std::move(kept);

                        if (online_scan) {
                            if (wu_catalog_.pending_updates.empty()) {
                                const bool needs_reboot =
                                    (wu_policy_.pending_reboot != os::PendingUpdateRebootState::None) ||
                                    wu_catalog_.wua_reboot_required ||
                                    !wu_catalog_.pending_reboot_updates.empty();
                                ShowToastInfo(needs_reboot
                                    ? std::wstring(TrZhEn(
                                          L"暂无新更新，已安装的更新需重启后生效",
                                          L"No new updates — restart required to finish installed updates"))
                                    : std::wstring(TrZhEn(
                                          L"检查完成，当前已是最新",
                                          L"Up to date — no new updates found")));
                            } else {
                                ShowToastInfo(I18n::IsEnglish()
                                    ? std::format(L"Found {} available update(s)", wu_catalog_.pending_updates.size())
                                    : ZhUiStr(std::format(L"发现 {} 项可用更新", wu_catalog_.pending_updates.size())));
                            }
                        }
                    } else if (online_scan) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"检查更新失败，请检查网络连接或稍后重试",
                            L"Failed to check for updates")));
                    }

                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::CancelWindowsUpdateScanOrInstall() {
    if (wu_cancel_token_) {
        wu_cancel_token_->store(true, std::memory_order_release);
    }
    ShowToastInfo(std::wstring(TrZhEn(L"正在取消当前操作...", L"Cancelling...")));
}

void SettingsDialogWindow::SetWindowsUpdatePauseAsync(
    int32_t days,
    bool extend_from_current,
    bool then_scan) {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    wu_op_busy_ = true;
    wu_busy_label_ = (days <= 0)
        ? std::wstring(TrZhEn(L"正在恢复更新...", L"Resuming updates..."))
        : std::wstring(TrZhEn(L"正在应用暂停设置...", L"Applying pause setting..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, days, extend_from_current, then_scan]() {
            os::WindowsUpdateOpResult res = os::SetWindowsUpdatePauseDays(days, extend_from_current);
            os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, days, then_scan, res = std::move(res), pol = std::move(pol)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    wu_op_busy_ = false;
                    wu_busy_label_.clear();
                    wu_policy_ = std::move(pol);
                    if (!wu_policy_draft_dirty_) {
                        SyncWuPolicyDraftFromSnapshot();
                    }

                    if (res.ok) {
                        if (then_scan) {
                            RefreshWindowsUpdateSnapshotAsync(true);
                            return;
                        }
                    } else if (!res.user_cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"修改暂停更新状态失败",
                            L"Failed to update pause state")));
                    }

                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::SetWindowsUpdateUxPrefAsync(
    std::wstring pref_key,
    int32_t v1,
    int32_t v2) {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    // Optimistically reflect UX preference in local snapshot before graying/writing,
    // so non-admin HKLM UX\Settings toggles respond immediately without a grey flash.
    if (::_wcsicmp(pref_key.c_str(), L"continuous_innovation") == 0) {
        wu_policy_.continuous_innovation_opted_in = (v1 != 0);
    } else if (::_wcsicmp(pref_key.c_str(), L"restart_notify") == 0) {
        wu_policy_.restart_notifications_allowed = (v1 != 0);
    } else if (::_wcsicmp(pref_key.c_str(), L"smart_active_hours") == 0) {
        wu_policy_.smart_active_hours = (v1 != 0);
    } else if (::_wcsicmp(pref_key.c_str(), L"active_hours") == 0) {
        wu_policy_.active_hours_start = std::clamp(v1, 0, 23);
        wu_policy_.active_hours_end = std::clamp(v2, 0, 23);
        wu_policy_.smart_active_hours = false;
    }
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
    wu_op_busy_ = true;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, pref_key = std::move(pref_key), v1, v2]() {
                os::WindowsUpdateOpResult res = os::SetWindowsUpdateUxPreference(pref_key, v1, v2);
                os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, res = std::move(res), pol = std::move(pol)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        wu_op_busy_ = false;
                        wu_policy_ = std::move(pol);
                        if (!wu_policy_draft_dirty_) {
                            SyncWuPolicyDraftFromSnapshot();
                        }
                        if (!res.ok && !res.user_cancelled) {
                            ShowToastWarning(std::wstring(TrZhEn(
                                L"保存更新偏好失败",
                                L"Failed to save update preference")));
                        }
                        if (is_visible_ && mode_ == DialogMode::FullSettings &&
                            active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                            root_widget_->RebuildRows();
                        }
                    });
            });
    } else {
        wu_op_busy_ = false;
    }
}

void SettingsDialogWindow::SyncWuPolicyDraftFromSnapshot() {
    wu_policy_draft_.au_options = (wu_policy_.au_options == 2 || wu_policy_.au_options == 3)
        ? wu_policy_.au_options
        : 0;
    wu_policy_draft_.defer_quality_days = std::clamp(wu_policy_.defer_quality_days, 0, 30);
    wu_policy_draft_.target_release_locked = wu_policy_.target_release_locked;
    wu_policy_draft_.target_release_version = wu_policy_.target_release_version;
    wu_policy_draft_.exclude_drivers = wu_policy_.exclude_drivers;
    wu_policy_draft_.p2p_delivery_disabled = wu_policy_.p2p_delivery_disabled;
    wu_policy_draft_dirty_ = false;
}

bool SettingsDialogWindow::HasWuPolicyDraftChanges() const noexcept {
    const int32_t live_au = (wu_policy_.au_options == 2 || wu_policy_.au_options == 3)
        ? wu_policy_.au_options
        : 0;
    const int32_t live_defer = std::clamp(wu_policy_.defer_quality_days, 0, 30);
    if (wu_policy_draft_.au_options != live_au ||
        wu_policy_draft_.defer_quality_days != live_defer ||
        wu_policy_draft_.target_release_locked != wu_policy_.target_release_locked ||
        wu_policy_draft_.exclude_drivers != wu_policy_.exclude_drivers ||
        wu_policy_draft_.p2p_delivery_disabled != wu_policy_.p2p_delivery_disabled) {
        return true;
    }
    if (wu_policy_draft_.target_release_locked &&
        wu_policy_draft_.target_release_version != wu_policy_.target_release_version) {
        return true;
    }
    return false;
}

void SettingsDialogWindow::UpdateWuPolicyDraft(
    const std::function<void(os::WindowsUpdatePolicyBatch&)>& mutator) {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    if (!wu_policy_draft_dirty_) {
        SyncWuPolicyDraftFromSnapshot();
    }
    mutator(wu_policy_draft_);
    wu_policy_draft_dirty_ = HasWuPolicyDraftChanges();
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::DiscardWuPolicyDraft() {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    SyncWuPolicyDraftFromSnapshot();
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::ApplyWindowsUpdatePolicyBatchAsync(std::function<void()> on_applied) {
    if (wu_op_busy_ || wu_installing_ || !wu_policy_draft_dirty_) {
        return;
    }
    const os::WindowsUpdatePolicyBatch batch = wu_policy_draft_;
    wu_op_busy_ = true;
    wu_busy_label_ = std::wstring(TrZhEn(L"正在应用更新策略...", L"Applying update policies..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, batch, on_applied = std::move(on_applied)]() mutable {
            os::WindowsUpdateOpResult res = os::ApplyWindowsUpdatePoliciesBatchElevated(batch);
            os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, res = std::move(res), pol = std::move(pol),
                 on_applied = std::move(on_applied)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    wu_op_busy_ = false;
                    wu_busy_label_.clear();
                    wu_policy_ = std::move(pol);
                    if (res.ok) {
                        SyncWuPolicyDraftFromSnapshot();
                        if (on_applied) {
                            on_applied();
                            return;
                        }
                    } else {
                        wu_policy_draft_dirty_ = HasWuPolicyDraftChanges();
                        if (!res.user_cancelled) {
                            ShowToastWarning(std::wstring(TrZhEn(
                                L"更新策略应用失败",
                                L"Failed to apply update policies")));
                        }
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::InstallSelectedWindowsUpdatesAsync() {
    if (wu_installing_ || wu_op_busy_ || wu_scanning_online_) {
        return;
    }
    if (wu_policy_.is_paused) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"当前已暂停更新，请先点击「恢复更新」后再安装",
            L"Updates are paused — resume updates before installing")));
        return;
    }
    if (wu_selected_ids_.empty()) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"请先勾选至少一项更新",
            L"Select at least one update first")));
        return;
    }

    wu_installing_ = true;
    wu_install_progress_ = {};
    wu_busy_label_ = std::wstring(TrZhEn(L"准备安装...", L"Preparing..."));
    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    wu_cancel_token_ = cancel_tok;
    const std::vector<std::wstring> ids = wu_selected_ids_;

    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, ids, cancel_tok]() {
            auto progress_cb = [this, weak_alive, bus](const os::WindowsUpdateInstallProgress& prog) {
                bus->PostCallbackToMainThread([this, weak_alive, prog]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) || !wu_installing_) {
                        return;
                    }
                    wu_install_progress_ = prog;
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
            };

            os::WindowsUpdateOpResult res =
                os::InstallSelectedWindowsUpdatesElevated(ids, progress_cb, cancel_tok.get());

            bus->PostCallbackToMainThread([this, weak_alive, ids, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                wu_installing_ = false;
                wu_busy_label_.clear();
                wu_install_progress_ = {};
                wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();

                if (res.user_cancelled) {
                    ShowToastInfo(std::wstring(TrZhEn(L"已取消安装", L"Installation cancelled")));
                } else if (res.ok) {
                    if (res.failed_count == 0) {
                        auto is_installed_id = [&ids](const std::wstring& uid) {
                            return std::find(ids.begin(), ids.end(), uid) != ids.end();
                        };
                        wu_catalog_.pending_updates.erase(
                            std::remove_if(
                                wu_catalog_.pending_updates.begin(),
                                wu_catalog_.pending_updates.end(),
                                [&](const os::WindowsUpdateItem& it) { return is_installed_id(it.update_id); }),
                            wu_catalog_.pending_updates.end());
                        wu_selected_ids_.erase(
                            std::remove_if(
                                wu_selected_ids_.begin(),
                                wu_selected_ids_.end(),
                                [&](const std::wstring& uid) { return is_installed_id(uid); }),
                            wu_selected_ids_.end());
                    }
                    if (res.failed_count > 0) {
                        if (res.reboot_required) {
                            ShowToastWarning(I18n::IsEnglish()
                                ? std::format(
                                      L"Installed {} update(s), {} failed — restart required",
                                      res.installed_count,
                                      res.failed_count)
                                : ZhUiStr(std::format(
                                      L"已安装 {} 项更新，{} 项失败，重启后生效",
                                      res.installed_count,
                                      res.failed_count)));
                        } else {
                            ShowToastWarning(I18n::IsEnglish()
                                ? std::format(
                                      L"Installed {} update(s), {} failed",
                                      res.installed_count,
                                      res.failed_count)
                                : ZhUiStr(std::format(
                                      L"已安装 {} 项更新，{} 项失败",
                                      res.installed_count,
                                      res.failed_count)));
                        }
                    } else if (res.reboot_required) {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已安装，重启后生效",
                            L"Updates installed — restart required")));
                    } else {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已安装",
                            L"Updates installed")));
                    }
                } else {
                    ShowToastWarning(res.message.empty()
                        ? std::wstring(TrZhEn(
                              L"更新安装失败",
                              L"Failed to install updates"))
                        : res.message);
                }

                RefreshWindowsUpdateSnapshotAsync(false);
            });
        });
    }
}

void SettingsDialogWindow::SetWindowsUpdateHiddenAsync(std::wstring update_id, bool hide) {
    if (wu_op_busy_ || wu_installing_ || wu_scanning_online_) {
        return;
    }
    wu_op_busy_ = true;
    wu_busy_label_ = hide
        ? std::wstring(TrZhEn(L"正在隐藏所选更新...", L"Hiding update..."))
        : std::wstring(TrZhEn(L"正在恢复隐藏的更新...", L"Unhiding update..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, update_id = std::move(update_id), hide]() {
            os::WindowsUpdateOpResult res = os::SetWindowsUpdateHiddenElevated(update_id, hide);
            bus->PostCallbackToMainThread([this, weak_alive, hide, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                wu_op_busy_ = false;
                wu_busy_label_.clear();
                if (res.ok) {
                    ShowToastInfo(hide
                        ? std::wstring(TrZhEn(L"已隐藏该更新", L"Update hidden"))
                        : std::wstring(TrZhEn(L"已取消隐藏", L"Update unhidden")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"修改更新隐藏状态失败",
                        L"Failed to change hidden state")));
                }
                RefreshWindowsUpdateSnapshotAsync(false);
            });
        });
    }
}

void SettingsDialogWindow::ExecuteConfirmedWuUninstall() {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    const os::UninstallableKbItem item = wu_pending_uninstall_item_;
    wu_op_busy_ = true;
    wu_busy_label_ = !item.kb_digits.empty()
        ? (I18n::IsEnglish()
               ? std::format(L"Uninstalling KB{}...", item.kb_digits)
               : ZhUiStr(std::format(L"正在卸载 KB{}...", item.kb_digits)))
        : std::wstring(TrZhEn(L"正在卸载更新...", L"Uninstalling update..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, item]() {
            os::WindowsUpdateOpResult res = os::UninstallWindowsUpdateElevated(item);
            bus->PostCallbackToMainThread([this, weak_alive, item, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                wu_op_busy_ = false;
                wu_busy_label_.clear();
                wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                    root_widget_->RebuildRows();
                }

                if (res.ok) {
                    if (res.reboot_required) {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已卸载，重启后生效",
                            L"Update uninstalled — restart required")));
                    } else {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已卸载",
                            L"Update uninstalled")));
                    }
                } else if (!res.user_cancelled) {
                    const uint32_t err_code = static_cast<uint32_t>(res.exit_code);
                    const std::wstring target_lbl = !item.kb_digits.empty()
                        ? std::format(L"KB{}", item.kb_digits)
                        : item.title;
                    constexpr uint32_t kCbsECannotRemove = 0x800F0825u;

                    if (ui::MessageDialogWindow::IsInitialized()) {
                        ui::MessageDialogRequest req{};
                        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
                        req.tone = ui::MessageDialogTone::Warning;
                        req.title = std::wstring(TrZhEn(L"无法卸载更新", L"Unable to uninstall update"));
                        req.detail_monospace = true;

                        if (err_code == kCbsECannotRemove && !res.message.empty()) {
                            req.message = I18n::IsEnglish()
                                ? std::format(
                                      L"Windows Servicing (CBS) blocked removing {} because one or more optional features installed or updated on top of it depend on this update. Remove the listed optional feature(s) in Windows Settings first, then uninstall this update.",
                                      target_lbl)
                                : ZhUiStr(std::format(
                                      L"Windows 组件服务 (CBS) 阻止了卸载 {}：以下在更新后安装或升级的可选功能依赖当前版本，需先在 Windows「可选功能」中移除它们，再卸载此更新。",
                                      target_lbl));
                            req.detail_box = I18n::IsEnglish()
                                ? std::format(
                                      L"Error code: 0x{:08X} (CBS_E_CANNOT_REMOVE)\nBlocking capability: {}",
                                      err_code,
                                      res.message)
                                : ZhUiStr(std::format(
                                      L"错误代码：0x{:08X} (CBS_E_CANNOT_REMOVE)\n依赖的可选功能：{}",
                                      err_code,
                                      res.message));
                        } else if (err_code == kCbsECannotRemove) {
                            req.message = I18n::IsEnglish()
                                ? std::format(
                                      L"Windows Servicing (CBS) does not allow uninstalling {}. This update is marked permanent or is required by another installed update or feature.",
                                      target_lbl)
                                : ZhUiStr(std::format(
                                      L"Windows 组件服务 (CBS) 不允许卸载 {}。该更新已被系统标记为永久组件，或被其他已安装的更新/功能依赖。",
                                      target_lbl));
                            req.detail_box = I18n::IsEnglish()
                                ? std::format(L"Error code: 0x{:08X} (CBS_E_CANNOT_REMOVE)", err_code)
                                : ZhUiStr(std::format(L"错误代码：0x{:08X} (CBS_E_CANNOT_REMOVE)", err_code));
                        } else {
                            req.message = I18n::IsEnglish()
                                ? std::format(
                                      L"Failed to uninstall {}. See %WINDIR%\\Logs\\CBS\\CBS.log for details.",
                                      target_lbl)
                                : ZhUiStr(std::format(
                                      L"卸载 {} 失败。可查看 %WINDIR%\\Logs\\CBS\\CBS.log 获取详细日志。",
                                      target_lbl));
                            req.detail_box = I18n::IsEnglish()
                                ? std::format(L"Error code: 0x{:08X}", err_code)
                                : ZhUiStr(std::format(L"错误代码：0x{:08X}", err_code));
                        }

                        req.buttons.push_back(ui::MessageDialogButton{
                            1,
                            std::wstring(TrZhEn(L"确定", L"OK")),
                            ui::MessageDialogButtonStyle::Primary});
                        req.default_button_id = 1;
                        req.cancel_button_id = 1;
                        {
                            ScopedFlagGuard modal_guard(browse_modal_open_);
                            (void)ui::MessageDialogWindow::ShowModal(req);
                        }
                        if (!guard->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                    } else {
                        ShowToastWarning(I18n::IsEnglish()
                            ? std::format(L"Uninstall failed (0x{:08X})", err_code)
                            : ZhUiStr(std::format(L"卸载失败 (0x{:08X})", err_code)));
                    }
                }

                RefreshWindowsUpdateSnapshotAsync(false);
            });
        });
    }
}

void SettingsDialogWindow::ExecuteConfirmedWuPowerAction(bool is_restart) {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    HideDialog(true);
    if (is_restart) {
        (void)os::PowerAndSession::RestartAndInstallUpdates(false);
    } else {
        (void)os::PowerAndSession::ShutdownAndInstallUpdates();
    }
}

} // namespace liteshell::modules
