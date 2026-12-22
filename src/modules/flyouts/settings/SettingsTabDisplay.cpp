#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildDisplayTab() {
    if (!owner_->displays_loaded_ || !owner_->system_power_snapshots_loaded_) {
        owner_->RefreshDisplayAndPowerAsync(false);
    }

    // Group 1: Display
    AddSectionHeader(std::wstring(TrZhEn(L"显示器", L"Display")));

    if (owner_->displays_.empty()) {
        SettingRow empty_r{};
        empty_r.kind = RowKind::EmptyHint;
        empty_r.title = !owner_->displays_loaded_
            ? std::wstring(TrZhEn(L"正在读取显示器信息...", L"Loading display info..."))
            : std::wstring(TrZhEn(L"未检测到活动显示器", L"No active display detected"));
        empty_r.height_dip = 48.0f;
        rows_.push_back(std::move(empty_r));
    } else {
        if (owner_->selected_display_index_ >= owner_->displays_.size()) {
            owner_->selected_display_index_ = 0;
        }
        const auto& disp = owner_->displays_[owner_->selected_display_index_];

        // 1. Target Monitor
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"当前显示器", L"Select display"));
            if (owner_->displays_.size() > 1) {
                r.subtitle = disp.is_primary
                    ? std::wstring(TrZhEn(L"主显示器", L"Primary display"))
                    : std::wstring(TrZhEn(L"扩展显示器", L"Secondary display"));
            }
            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

            InlineActionBtn combo{};
            combo.label = disp.friendly_name;
            combo.dropdown_chevron = (owner_->displays_.size() > 1);
            combo.enabled = (owner_->displays_.size() > 1);
            combo.on_click = [this](const RectI& anchor_px) {
                ShowMonitorDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 2. Make this my main display (multi-monitor, non-primary)
        if (owner_->displays_.size() > 1 && !disp.is_primary) {
            const std::wstring dev_name = disp.device_name;
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"设为主显示器", L"Make this my main display"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn primary_btn{};
            primary_btn.label = std::wstring(TrZhEn(L"设为主屏", L"Make primary"));
            primary_btn.icon = core::FluentIconGlyph::SecondScreen;
            primary_btn.on_click = [this, dev_name](const RectI&) {
                if (!owner_) return;
                if (!os::SetPrimaryDisplay(dev_name)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"切换主显示器失败",
                        L"Failed to set primary display")));
                }
                owner_->RefreshDisplaySnapshots();
                RebuildRows();
            };
            r.buttons.push_back(std::move(primary_btn));
            rows_.push_back(std::move(r));
        }

        // Group 2: Resolution & scale
        AddSectionHeader(std::wstring(TrZhEn(L"分辨率与缩放", L"Resolution & scale")));

        // 3. Resolution (with 15s revert confirmation)
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"显示分辨率", L"Display resolution"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            const bool is_rec_res =
                (disp.adv.preferred_width > 0u && disp.adv.preferred_height > 0u &&
                 disp.current_width == disp.adv.preferred_width &&
                 disp.current_height == disp.adv.preferred_height);
            combo.label = std::format(
                L"{} \u00D7 {}{}",
                disp.current_width,
                disp.current_height,
                is_rec_res ? TrZhEn(L" (推荐)", L" (Recommended)") : std::wstring_view{});
            combo.dropdown_chevron = true;
            combo.enabled = !disp.supported_resolutions.empty();
            combo.on_click = [this](const RectI& anchor_px) {
                ShowResolutionDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 4. DPI Scale (when supported)
        if (disp.adv.dpi_supported && !disp.adv.dpi_values.empty()) {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"缩放比例", L"Scale"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            const bool is_rec = (disp.adv.current_dpi_percent == disp.adv.recommended_dpi_percent);
            combo.label = std::format(
                L"{}%{}",
                disp.adv.current_dpi_percent,
                is_rec ? TrZhEn(L" (推荐)", L" (Recommended)") : std::wstring_view{});
            combo.dropdown_chevron = true;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowDpiScaleDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 5. Display Orientation (with 15s revert confirmation)
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"显示方向", L"Display orientation"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = std::wstring(FormatOrientationLabel(disp.adv.orientation));
            combo.dropdown_chevron = true;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowOrientationDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // Group 3: Refresh rate & color (with colorcpl.exe shortcut button)
        {
            std::vector<InlineActionBtn> color_hdr_btns;
            InlineActionBtn cpl_btn{};
            cpl_btn.label = std::wstring(TrZhEn(L"颜色管理", L"Color management"));
            cpl_btn.icon = core::FluentIconGlyph::ControlPanel;
            cpl_btn.on_click = [](const RectI&) {
                LaunchHardwareTool(L"colorcpl.exe");
            };
            color_hdr_btns.push_back(std::move(cpl_btn));
            AddSectionHeader(
                std::wstring(TrZhEn(L"刷新率与色彩", L"Refresh rate & color")),
                std::move(color_hdr_btns));
        }

        // 6. Refresh Rate
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"刷新率", L"Refresh rate"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            if (disp.adv.drr_enabled) {
                combo.label = std::format(
                    L"{} ({}\u2013{} Hz)",
                    TrZhEn(L"动态", L"Dynamic"),
                    disp.adv.drr_virtual_hz,
                    disp.adv.drr_physical_hz);
            } else {
                combo.label = std::format(L"{} Hz", disp.current_hz);
            }
            combo.dropdown_chevron = true;
            combo.enabled = !disp.supported_hz.empty();
            combo.on_click = [this](const RectI& anchor_px) {
                ShowRefreshRateDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 7. Dynamic Refresh Rate (always shown; reflects current refresh rate and grays out when unsupported)
        {
            const std::wstring dev_name = disp.device_name;
            const uint32_t cur_phys_hz =
                (disp.adv.drr_physical_hz > 0u) ? disp.adv.drr_physical_hz : disp.current_hz;
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"动态刷新率", L"Dynamic refresh rate"));
            r.enabled = disp.adv.drr_supported;
            r.toggle_on = disp.adv.drr_supported && disp.adv.drr_enabled;
            if (disp.adv.drr_supported && disp.adv.drr_virtual_hz > 0u && cur_phys_hz > 0u) {
                r.subtitle = std::format(
                    L"{} Hz \u2013 {} Hz",
                    disp.adv.drr_virtual_hz,
                    cur_phys_hz);
            } else if (cur_phys_hz < 119u) {
                r.subtitle = std::wstring(TrZhEn(
                    L"需先将刷新率设为 120 Hz 及以上",
                    L"Requires refresh rate of 120 Hz or higher"));
            } else {
                r.subtitle = std::wstring(TrZhEn(
                    L"当前显示器或驱动不支持",
                    L"Not supported by this display or driver"));
            }
            r.height_dip = kCardRowTallHeightDip;
            if (r.enabled) {
                r.on_toggle = [this, dev_name](bool next) {
                    if (!owner_) return;
                    if (!os::SetDisplayDrrEnabled(dev_name, next)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"动态刷新率切换失败",
                            L"Failed to update dynamic refresh rate")));
                    }
                    owner_->RefreshDisplaySnapshots();
                    RebuildRows();
                };
            }
            rows_.push_back(std::move(r));
        }

        // 8. HDR (always shown; grays out when unsupported)
        {
            const std::wstring dev_name = disp.device_name;
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"使用 HDR", L"Use HDR"));
            r.enabled = disp.adv.hdr_supported;
            r.toggle_on = disp.adv.hdr_supported && disp.adv.hdr_enabled;
            if (!disp.adv.hdr_supported) {
                r.subtitle = std::wstring(TrZhEn(
                    L"当前显示器不支持",
                    L"Not supported on this display"));
            }
            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
            if (r.enabled) {
                r.on_toggle = [this, dev_name](bool next) {
                    if (!owner_) return;
                    if (!os::SetDisplayHdrEnabled(dev_name, next)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"HDR 状态切换失败",
                            L"Failed to toggle HDR state")));
                    }
                    owner_->RefreshDisplaySnapshots();
                    RebuildRows();
                };
            }
            rows_.push_back(std::move(r));
        }

        // 9. Automatically manage color for apps (Windows 11 ACM / WCG)
        {
            const std::wstring dev_name = disp.device_name;
            const bool hdr_on = disp.adv.hdr_supported && disp.adv.hdr_enabled;
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(
                L"自动管理应用的颜色",
                L"Automatically manage color for apps"));
            r.enabled = disp.adv.wcg_supported && !hdr_on;
            r.toggle_on = disp.adv.wcg_supported && !hdr_on && disp.adv.wcg_enabled;
            if (hdr_on) {
                r.subtitle = std::wstring(TrZhEn(
                    L"使用 HDR 时不可更改",
                    L"Unavailable while HDR is on"));
            } else if (!disp.adv.wcg_supported) {
                r.subtitle = std::wstring(TrZhEn(
                    L"当前显示器不支持",
                    L"Not supported on this display"));
            }
            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
            if (r.enabled) {
                r.on_toggle = [this, dev_name](bool next) {
                    if (!owner_) return;
                    if (!os::SetDisplayWcgEnabled(dev_name, next)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"无法更改颜色管理设置",
                            L"Failed to update color management")));
                    }
                    owner_->RefreshDisplaySnapshots();
                    RebuildRows();
                };
            }
            rows_.push_back(std::move(r));
        }

        // 10. Color Profile (single compact row; dropdown groups SDR/HDR on demand)
        {
            const bool hdr_active = disp.adv.hdr_enabled;
            const std::wstring& primary_name = hdr_active
                ? disp.adv.default_hdr_color_profile_name
                : disp.adv.default_sdr_color_profile_name;
            const std::wstring& secondary_name = hdr_active
                ? disp.adv.default_sdr_color_profile_name
                : disp.adv.default_hdr_color_profile_name;

            std::wstring combo_label;
            if (!primary_name.empty()) {
                combo_label = primary_name;
            } else if (!secondary_name.empty()) {
                combo_label = (hdr_active ? L"SDR \u00B7 " : L"HDR \u00B7 ") + secondary_name;
            } else {
                combo_label = std::wstring(TrZhEn(L"系统默认", L"System default"));
            }

            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"颜色配置文件", L"Color profile"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = std::move(combo_label);
            if (!disp.adv.default_sdr_color_profile_name.empty() &&
                !disp.adv.default_hdr_color_profile_name.empty()) {
                combo.tooltip =
                    L"SDR: " + disp.adv.default_sdr_color_profile_name +
                    L"\nHDR: " + disp.adv.default_hdr_color_profile_name;
            }
            combo.dropdown_chevron = true;
            combo.enabled = true;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowColorProfileDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }
    }

    // Group 4: Graphics & performance
    BuildGraphicsSection();

    // Group 5: Power & sleep
    BuildPowerSection();

    // Group 6: Storage
    BuildStorageSection();
}

void SettingsDialogWindow::SettingsRootWidget::BuildPowerSection() {
    if (!owner_->system_power_snapshots_loaded_) {
        owner_->RefreshDisplayAndPowerAsync(false);
    }

    const auto& pwr = owner_->power_snapshot_;

    // Group 1: Power & sleep
    AddSectionHeader(std::wstring(TrZhEn(L"电源与睡眠", L"Power & sleep")));

    // Power Mode & Timeouts:
    // With battery: unified 2-column matrix ("使用电池"/"接通电源") for Power Mode (when AC/DC split supported),
    // Screen Off, and Sleep so all dropdown buttons share identical widths and alignment.
    // Without battery: aligned standard Dropdown rows matching other settings cards.
    {
        const std::wstring battery_lbl(TrZhEn(L"使用电池", L"On battery"));
        const std::wstring plugged_lbl(TrZhEn(L"接通电源", L"Plugged in"));
        const std::wstring power_mode_lbl(TrZhEn(L"电源模式", L"Power mode"));
        const std::wstring screen_lbl(TrZhEn(L"关闭屏幕", L"Turn off screen"));
        const std::wstring sleep_lbl(TrZhEn(L"进入睡眠", L"Put device to sleep"));

        auto make_mode_click = [this](os::PowerPerformanceMode current_mode, bool on_battery) {
            return [this, current_mode, on_battery](const RectI& anchor_px) {
                ShowPowerModeDropdownMenu(
                    current_mode,
                    anchor_px,
                    [this, on_battery](os::PowerPerformanceMode target_mode) {
                        if (!owner_) return;
                        if (!os::SetPowerPerformanceModeForSource(on_battery, target_mode)) {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"电源模式切换失败",
                                L"Failed to change power mode")));
                        }
                        owner_->RefreshSystemAndPowerSnapshots();
                        RebuildRows();
                    });
            };
        };

        auto make_timeout_click = [this](uint32_t current_sec, bool is_sleep, bool on_battery) {
            return [this, current_sec, is_sleep, on_battery](const RectI& anchor_px) {
                ShowPowerTimeoutDropdownMenu(
                    current_sec,
                    anchor_px,
                    [this, is_sleep, on_battery](uint32_t sec) {
                        if (!owner_) return;
                        const bool ok = is_sleep
                            ? os::SetSleepTimeoutSeconds(on_battery, sec)
                            : os::SetScreenTimeoutSeconds(on_battery, sec);
                        if (!ok) {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"电源超时设置更新失败",
                                L"Failed to update power timeout setting")));
                        }
                        owner_->RefreshSystemAndPowerSnapshots();
                        RebuildRows();
                    });
            };
        };

        if (pwr.has_battery) {
            if (pwr.overlay_supported && !pwr.split_mode_supported) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = power_mode_lbl;
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatPowerPerformanceModeLabel(pwr.mode);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 128.0f;
                combo.on_click = make_mode_click(pwr.mode, false);
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            SettingRow grid_row{};
            grid_row.kind = RowKind::PowerTimeoutGrid;

            auto make_mode_cell = [&](std::wstring group_label,
                                      std::wstring label,
                                      core::FluentIconGlyph icon,
                                      os::PowerPerformanceMode current_mode,
                                      bool on_battery) -> TimeoutGridCell {
                TimeoutGridCell cell{};
                cell.group_label = std::move(group_label);
                cell.label = std::move(label);
                cell.value_label = FormatPowerPerformanceModeLabel(current_mode);
                cell.group_icon = icon;
                cell.on_click = make_mode_click(current_mode, on_battery);
                return cell;
            };

            auto make_timeout_cell = [&](std::wstring group_label,
                                         std::wstring label,
                                         core::FluentIconGlyph icon,
                                         uint32_t current_sec,
                                         bool is_sleep,
                                         bool on_battery) -> TimeoutGridCell {
                TimeoutGridCell cell{};
                cell.group_label = std::move(group_label);
                cell.label = std::move(label);
                cell.value_label = FormatTimeoutSecondsLabel(current_sec);
                cell.group_icon = icon;
                cell.on_click = make_timeout_click(current_sec, is_sleep, on_battery);
                return cell;
            };

            if (pwr.overlay_supported && pwr.split_mode_supported) {
                grid_row.grid_cells.push_back(make_mode_cell(
                    battery_lbl, power_mode_lbl, core::FluentIconGlyph::MobBattery10,
                    pwr.dc_mode, true));
                grid_row.grid_cells.push_back(make_mode_cell(
                    plugged_lbl, power_mode_lbl, core::FluentIconGlyph::LightningBolt,
                    pwr.ac_mode, false));
            }
            grid_row.grid_cells.push_back(make_timeout_cell(
                battery_lbl, screen_lbl, core::FluentIconGlyph::MobBattery10,
                pwr.dc_screen_timeout_sec, false, true));
            grid_row.grid_cells.push_back(make_timeout_cell(
                plugged_lbl, screen_lbl, core::FluentIconGlyph::LightningBolt,
                pwr.ac_screen_timeout_sec, false, false));
            grid_row.grid_cells.push_back(make_timeout_cell(
                battery_lbl, sleep_lbl, core::FluentIconGlyph::MobBattery10,
                pwr.dc_sleep_timeout_sec, true, true));
            grid_row.grid_cells.push_back(make_timeout_cell(
                plugged_lbl, sleep_lbl, core::FluentIconGlyph::LightningBolt,
                pwr.ac_sleep_timeout_sec, true, false));

            auto make_btn_action_cell = [&](std::wstring group_label,
                                            std::wstring label,
                                            core::FluentIconGlyph icon,
                                            os::PowerButtonAction cur_act,
                                            bool is_lid,
                                            bool on_battery) -> TimeoutGridCell {
                TimeoutGridCell cell{};
                cell.group_label = std::move(group_label);
                cell.label = std::move(label);
                cell.value_label = FormatPowerButtonActionLabel(cur_act);
                cell.group_icon = icon;
                cell.on_click = [this, cur_act, is_lid, on_battery](const RectI& anchor_px) {
                    ShowPowerButtonActionDropdownMenu(cur_act, is_lid, on_battery, anchor_px);
                };
                return cell;
            };

            if (pwr.power_button_supported) {
                const std::wstring pbtn_lbl(TrZhEn(L"按下电源按钮时", L"When pressing the power button"));
                grid_row.grid_cells.push_back(make_btn_action_cell(
                    battery_lbl, pbtn_lbl, core::FluentIconGlyph::MobBattery10,
                    pwr.dc_power_button_action, false, true));
                grid_row.grid_cells.push_back(make_btn_action_cell(
                    plugged_lbl, pbtn_lbl, core::FluentIconGlyph::LightningBolt,
                    pwr.ac_power_button_action, false, false));
            }
            if (pwr.lid_present) {
                const std::wstring lid_lbl(TrZhEn(L"合上盖子时", L"When closing the lid"));
                grid_row.grid_cells.push_back(make_btn_action_cell(
                    battery_lbl, lid_lbl, core::FluentIconGlyph::MobBattery10,
                    pwr.dc_lid_close_action, true, true));
                grid_row.grid_cells.push_back(make_btn_action_cell(
                    plugged_lbl, lid_lbl, core::FluentIconGlyph::LightningBolt,
                    pwr.ac_lid_close_action, true, false));
            }
            if (pwr.console_lock_supported) {
                const std::wstring wake_lbl(TrZhEn(L"唤醒后需要登录", L"Require sign-in on wake"));
                auto make_lock_cell = [&](std::wstring group_label,
                                          core::FluentIconGlyph icon,
                                          bool cur_val,
                                          bool on_battery) -> TimeoutGridCell {
                    TimeoutGridCell cell{};
                    cell.group_label = std::move(group_label);
                    cell.label = wake_lbl;
                    cell.value_label = std::wstring(
                        cur_val ? TrZhEn(L"是", L"Yes") : TrZhEn(L"否", L"No"));
                    cell.group_icon = icon;
                    cell.on_click = [this, cur_val, on_battery](const RectI& anchor_px) {
                        ShowConsoleLockDropdownMenu(cur_val, on_battery, anchor_px);
                    };
                    return cell;
                };
                grid_row.grid_cells.push_back(make_lock_cell(
                    battery_lbl, core::FluentIconGlyph::MobBattery10, pwr.dc_console_lock, true));
                grid_row.grid_cells.push_back(make_lock_cell(
                    plugged_lbl, core::FluentIconGlyph::LightningBolt, pwr.ac_console_lock, false));
            }

            rows_.push_back(std::move(grid_row));

            // Battery Energy Saver automation options (only shown on battery-equipped devices)
            if (pwr.energy_saver_threshold_supported) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(
                    L"低电量自动开启节电模式",
                    L"Automatically turn on energy saver at"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatEnergySaverThresholdLabel(pwr.energy_saver_threshold_percent);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 128.0f;
                combo.on_click = [this, cur_pct = pwr.energy_saver_threshold_percent](const RectI& anchor_px) {
                    ShowEnergySaverThresholdDropdownMenu(
                        cur_pct,
                        anchor_px,
                        [this](uint32_t pct) {
                            if (!owner_) return;
                            if (!os::SetEnergySaverBatteryThresholdPercent(pct)) {
                                owner_->ShowToastWarning(std::wstring(TrZhEn(
                                    L"节电电量阈值更新失败",
                                    L"Failed to update energy saver threshold")));
                            }
                            owner_->RefreshSystemAndPowerSnapshots();
                            if (owner_->ctx_.eventBus != nullptr) {
                                owner_->ctx_.eventBus->Publish(
                                    events::PowerSaverPolicyChangedEvent{/*thresholdChanged=*/true});
                            }
                            RebuildRows();
                        });
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            {
                const bool auto_disable_on_ac =
                    (owner_ && owner_->ctx_.configCenter != nullptr)
                        ? owner_->ctx_.configCenter->GetConfig().general.power_saver_auto_disable_on_ac
                        : true;
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(
                    L"接通电源后自动关闭节电模式",
                    L"Turn off energy saver when plugged in"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = auto_disable_on_ac;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.general.power_saver_auto_disable_on_ac = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    if (owner_->ctx_.eventBus != nullptr) {
                        owner_->ctx_.eventBus->Publish(
                            events::PowerSaverPolicyChangedEvent{/*thresholdChanged=*/false});
                    }
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
        } else {
            if (pwr.overlay_supported) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = power_mode_lbl;
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatPowerPerformanceModeLabel(pwr.ac_mode);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 140.0f;
                combo.on_click = make_mode_click(pwr.ac_mode, false);
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            auto add_ac_timeout_row = [&](const std::wstring& title,
                                          uint32_t current_sec,
                                          bool is_sleep) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = title;
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatTimeoutSecondsLabel(current_sec);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 140.0f;
                combo.on_click = make_timeout_click(current_sec, is_sleep, false);
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            };

            add_ac_timeout_row(screen_lbl, pwr.ac_screen_timeout_sec, false);
            add_ac_timeout_row(sleep_lbl, pwr.ac_sleep_timeout_sec, true);

            if (pwr.power_button_supported) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"按下电源按钮时", L"When pressing the power button"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatPowerButtonActionLabel(pwr.ac_power_button_action);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 140.0f;
                combo.on_click = [this, cur_act = pwr.ac_power_button_action](const RectI& anchor_px) {
                    ShowPowerButtonActionDropdownMenu(cur_act, false, false, anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }
            if (pwr.console_lock_supported) {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"唤醒后需要登录", L"Require sign-in on wake"));
                r.toggle_on = pwr.ac_console_lock;
                r.enabled = !owner_->console_lock_busy_;
                r.requires_elevation = true;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this](bool next) {
                    if (owner_) {
                        owner_->SetConsoleLockOnWakeAsync(false, next);
                    }
                };
                rows_.push_back(std::move(r));
            }
        }
    }
}

std::wstring SettingsDialogWindow::SettingsRootWidget::FormatStorageBytes(uint64_t bytes) {
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    constexpr double kTiB = 1024.0 * 1024.0 * 1024.0 * 1024.0;
    const double v = static_cast<double>(bytes);
    if (v >= kTiB) {
        return std::format(L"{:.2f} TB", v / kTiB);
    }
    if (v >= kGiB) {
        const double gb = v / kGiB;
        return (gb >= 100.0) ? std::format(L"{:.0f} GB", gb) : std::format(L"{:.1f} GB", gb);
    }
    if (v >= kMiB) {
        const double mb = v / kMiB;
        return (mb >= 100.0) ? std::format(L"{:.0f} MB", mb) : std::format(L"{:.1f} MB", mb);
    }
    if (v >= kKiB) {
        return std::format(L"{:.0f} KB", v / kKiB);
    }
    return std::format(L"{} B", bytes);
}

void SettingsDialogWindow::SettingsRootWidget::BuildGraphicsSection() {
    if (!owner_->graphics_loaded_) {
        owner_->graphics_snapshot_ = os::QueryGraphicsSettings();
        owner_->graphics_loaded_ = true;
    }
    const auto& gfx = owner_->graphics_snapshot_;

    AddSectionHeader(std::wstring(TrZhEn(L"图形与性能", L"Graphics & performance")));

    if (gfx.hags_supported) {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"硬件加速 GPU 计划", L"Hardware-accelerated GPU scheduling"));
        r.toggle_on = gfx.hags_enabled;
        r.enabled = !owner_->hags_busy_;
        r.requires_elevation = true;
        if (gfx.hags_reboot_pending) {
            r.badge_text = std::wstring(TrZhEn(L"需重启", L"Restart required"));
            r.badge_tone = 2;
        }
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next) {
            if (owner_) {
                owner_->ToggleHagsAsync(next);
            }
        };
        rows_.push_back(std::move(r));
    }

    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"游戏模式", L"Game Mode"));
        r.toggle_on = gfx.game_mode_enabled;
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next) {
            if (!owner_) return;
            if (!os::SetGameModeEnabled(next)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"游戏模式切换失败", L"Failed to update Game Mode")));
            }
            owner_->graphics_snapshot_ = os::QueryGraphicsSettings();
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"窗口化游戏优化", L"Optimizations for windowed games"));
        r.toggle_on = gfx.windowed_opt_enabled;
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next) {
            if (!owner_) return;
            if (!os::SetWindowedGameOptimizationEnabled(next)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"窗口化游戏优化切换失败",
                    L"Failed to update windowed game optimization")));
            }
            owner_->graphics_snapshot_ = os::QueryGraphicsSettings();
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }
}

void SettingsDialogWindow::SettingsRootWidget::BuildStorageSection() {
    if (!owner_->storage_sense_loaded_) {
        owner_->storage_sense_ = os::QueryStorageSenseSettings();
        owner_->storage_sense_loaded_ = true;
    }
    if (!owner_->storage_overview_loaded_ && !owner_->storage_overview_loading_) {
        owner_->RefreshStorageOverviewAsync();
    }

    const auto& overview = owner_->storage_overview_;
    const auto& sense = owner_->storage_sense_;

    std::vector<InlineActionBtn> hdr_btns;
    {
        InlineActionBtn opt_btn{};
        opt_btn.label = std::wstring(TrZhEn(L"优化驱动器", L"Optimize"));
        opt_btn.on_click = [](const RectI&) { os::LaunchOptimizeDrives(); };
        hdr_btns.push_back(std::move(opt_btn));

        InlineActionBtn clean_btn{};
        clean_btn.label = std::wstring(TrZhEn(L"磁盘清理", L"Cleanup"));
        clean_btn.on_click = [](const RectI&) { os::LaunchDiskCleanup(); };
        hdr_btns.push_back(std::move(clean_btn));

        InlineActionBtn mgmt_btn{};
        mgmt_btn.label = std::wstring(TrZhEn(L"磁盘管理", L"Disk Mgmt"));
        mgmt_btn.on_click = [](const RectI&) { os::LaunchDiskManagement(); };
        hdr_btns.push_back(std::move(mgmt_btn));

        if (overview.bitlocker_cpl_available) {
            InlineActionBtn bl_btn{};
            bl_btn.label = L"BitLocker";
            bl_btn.on_click = [](const RectI&) { os::LaunchBitLockerControlPanel(); };
            hdr_btns.push_back(std::move(bl_btn));
        }
    }
    AddSectionHeader(std::wstring(TrZhEn(L"存储", L"Storage")), std::move(hdr_btns));

    // 1. Local Disk Volumes
    if (!owner_->storage_overview_loaded_ && owner_->storage_overview_loading_) {
        SettingRow hint{};
        hint.kind = RowKind::EmptyHint;
        hint.title = std::wstring(TrZhEn(L"正在读取磁盘信息...", L"Loading drives..."));
        hint.height_dip = kCardRowCompactHeightDip;
        rows_.push_back(std::move(hint));
    } else {
        for (const auto& vol : overview.volumes) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.leading_icon = core::FluentIconGlyph::HardDrive;
            r.exclude_from_unified_width = true;

            const std::wstring base_label = vol.label.empty()
                ? std::wstring(TrZhEn(L"本地磁盘", L"Local Disk"))
                : vol.label;
            r.title = std::format(L"{} ({}:)", base_label, vol.drive_letter);

            std::wstring enc_label;
            uint8_t enc_tone = 0;
            switch (vol.encryption) {
                case os::VolumeEncryptionStatus::On:
                    enc_label = std::wstring(TrZhEn(L"已加密", L"Encrypted"));
                    enc_tone = 1;
                    break;
                case os::VolumeEncryptionStatus::Suspended:
                    enc_label = std::wstring(TrZhEn(L"保护已暂停", L"Paused"));
                    enc_tone = 2;
                    break;
                case os::VolumeEncryptionStatus::Encrypting:
                    enc_label = std::wstring(TrZhEn(L"加密中", L"Encrypting"));
                    enc_tone = 0;
                    break;
                case os::VolumeEncryptionStatus::Decrypting:
                    enc_label = std::wstring(TrZhEn(L"解密中", L"Decrypting"));
                    enc_tone = 0;
                    break;
                case os::VolumeEncryptionStatus::WaitingActivation:
                    enc_label = std::wstring(TrZhEn(L"等待激活", L"Waiting"));
                    enc_tone = 2;
                    break;
                case os::VolumeEncryptionStatus::Locked:
                    enc_label = std::wstring(TrZhEn(L"已锁定", L"Locked"));
                    enc_tone = 2;
                    break;
                case os::VolumeEncryptionStatus::Off:
                default:
                    break;
            }

            const bool low_space = (vol.used_ratio >= 0.90f);
            const bool warn_space = (vol.used_ratio >= 0.80f);
            if (low_space) {
                r.badge_text = std::wstring(TrZhEn(L"空间不足", L"Low space"));
                r.badge_tone = 3;
            } else if (!enc_label.empty()) {
                r.badge_text = enc_label;
                r.badge_tone = enc_tone;
            }

            std::wstring sub;
            if (vol.media_type == os::StorageMediaType::Ssd) {
                sub += L"SSD · ";
            } else if (vol.media_type == os::StorageMediaType::Hdd) {
                sub += L"HDD · ";
            }
            if (low_space && !enc_label.empty()) {
                sub += enc_label;
                sub += L" · ";
            }
            if (I18n::IsEnglish()) {
                sub += std::format(
                    L"{} / {} used · {} free",
                    FormatStorageBytes(vol.used_bytes),
                    FormatStorageBytes(vol.total_bytes),
                    FormatStorageBytes(vol.free_bytes));
            } else {
                sub += ZhUiStr(std::format(
                    L"已用 {} / {} · 可用 {}",
                    FormatStorageBytes(vol.used_bytes),
                    FormatStorageBytes(vol.total_bytes),
                    FormatStorageBytes(vol.free_bytes)));
            }
            r.subtitle = std::move(sub);
            r.progress_ratio = std::clamp(vol.used_ratio, 0.01f, 1.0f);
            r.progress_tone = low_space ? 3u : (warn_space ? 2u : 0u);
            r.height_dip = kCardRowTallHeightDip + 6.0f;

            const bool can_disable_dev_enc =
                !overview.bitlocker_cpl_available &&
                (vol.encryption == os::VolumeEncryptionStatus::On ||
                 vol.encryption == os::VolumeEncryptionStatus::Suspended ||
                 vol.encryption == os::VolumeEncryptionStatus::WaitingActivation);
            if (can_disable_dev_enc) {
                const bool decrypt_busy = (owner_->storage_decrypt_busy_letter_ == vol.drive_letter);
                InlineActionBtn dec_btn{};
                dec_btn.label = decrypt_busy
                    ? std::wstring(TrZhEn(L"正在关闭...", L"Disabling..."))
                    : std::wstring(TrZhEn(L"关闭加密", L"Turn off encryption"));
                dec_btn.enabled = (owner_->storage_decrypt_busy_letter_ == 0);
                dec_btn.on_click = [this, letter = vol.drive_letter, title = r.title](const RectI&) {
                    if (owner_) {
                        owner_->RequestDisableVolumeEncryption(letter, title);
                    }
                };
                r.buttons.push_back(std::move(dec_btn));
            }

            InlineActionBtn open_btn{};
            open_btn.label = std::wstring(TrZhEn(L"打开", L"Open"));
            open_btn.on_click = [this, root = vol.root_path](const RectI&) {
                if (owner_) {
                    owner_->OpenStorageDriveInExplorer(root);
                }
            };
            r.buttons.push_back(std::move(open_btn));

            rows_.push_back(std::move(r));
        }
    }

    // 2. On-Demand Temporary Files Cleanup (collapsed by default, never auto-scans)
    {
        const bool scanning = owner_->temp_cleanup_scanning_;
        const bool cleaning = owner_->temp_cleanup_cleaning_;
        const bool busy = scanning || cleaning;
        const auto& scan = owner_->temp_cleanup_scan_;

        auto is_cat_selected = [&](os::CleanupCategoryId id) {
            const auto& sel = owner_->temp_cleanup_selected_;
            return std::find(sel.begin(), sel.end(), id) != sel.end();
        };

        uint64_t selected_bytes = 0;
        size_t selected_count = 0;
        if (scan.scanned) {
            for (const auto& cat : scan.categories) {
                if (is_cat_selected(cat.id) && cat.bytes > 0) {
                    selected_bytes += cat.bytes;
                    ++selected_count;
                }
            }
        }

        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"临时文件", L"Temporary files"));
        r.row_clickable = true;
        r.row_expanded = owner_->temp_cleanup_expanded_;
        r.exclude_from_unified_width = true;
        if (cleaning) {
            r.subtitle = std::wstring(TrZhEn(L"正在清理所选临时文件...", L"Cleaning selected files..."));
        } else if (scanning) {
            r.subtitle = std::wstring(TrZhEn(L"正在扫描可释放空间...", L"Scanning temporary files..."));
        } else if (scan.scanned) {
            if (scan.total_bytes > 0) {
                r.subtitle = I18n::IsEnglish()
                    ? std::format(L"{} reclaimable", FormatStorageBytes(scan.total_bytes))
                    : ZhUiStr(std::format(L"可释放 {}", FormatStorageBytes(scan.total_bytes)));
            } else {
                r.subtitle = std::wstring(TrZhEn(L"暂无可清理项", L"No temporary files to clean"));
            }
        } else {
            r.subtitle = std::wstring(TrZhEn(L"点击扫描可释放空间", L"Scan to calculate reclaimable space"));
        }
        r.height_dip = kCardRowTallHeightDip;
        r.on_row_click = [this]() {
            if (!owner_) return;
            owner_->temp_cleanup_expanded_ = !owner_->temp_cleanup_expanded_;
            if (owner_->temp_cleanup_expanded_ &&
                !owner_->temp_cleanup_scan_.scanned &&
                !owner_->temp_cleanup_scanning_ &&
                !owner_->temp_cleanup_cleaning_) {
                owner_->ScanTempFilesAsync();
                return;
            }
            RebuildRows();
        };

        if (scan.scanned && !scanning) {
            InlineActionBtn clean_btn{};
            clean_btn.label = cleaning
                ? std::wstring(TrZhEn(L"清理中...", L"Cleaning..."))
                : (selected_bytes > 0
                       ? (I18n::IsEnglish()
                              ? std::format(L"Clean ({})", FormatStorageBytes(selected_bytes))
                              : ZhUiStr(std::format(L"清理 ({})", FormatStorageBytes(selected_bytes))))
                       : std::wstring(TrZhEn(L"清理所选", L"Clean selected")));
            clean_btn.accent = true;
            clean_btn.enabled = !busy && selected_count > 0;
            clean_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    owner_->CleanSelectedTempFilesAsync();
                }
            };
            r.buttons.push_back(std::move(clean_btn));

            InlineActionBtn rescan_btn{};
            rescan_btn.label = std::wstring(TrZhEn(L"重新扫描", L"Rescan"));
            rescan_btn.enabled = !busy;
            rescan_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    owner_->ScanTempFilesAsync();
                }
            };
            r.buttons.push_back(std::move(rescan_btn));
        } else {
            InlineActionBtn scan_btn{};
            scan_btn.label = scanning
                ? std::wstring(TrZhEn(L"扫描中...", L"Scanning..."))
                : std::wstring(TrZhEn(L"扫描", L"Scan"));
            scan_btn.enabled = !busy;
            scan_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    owner_->temp_cleanup_expanded_ = true;
                    owner_->ScanTempFilesAsync();
                }
            };
            r.buttons.push_back(std::move(scan_btn));
        }
        rows_.push_back(std::move(r));

        if (owner_->temp_cleanup_expanded_ && !scan.scanned) {
            SettingRow hint{};
            hint.kind = RowKind::EmptyHint;
            hint.is_child_row = true;
            hint.title = scanning
                ? std::wstring(TrZhEn(L"正在扫描临时文件...", L"Scanning temporary files..."))
                : std::wstring(TrZhEn(L"点击「扫描」查看可清理项", L"Click Scan to check reclaimable files"));
            hint.height_dip = kCardRowCompactHeightDip;
            rows_.push_back(std::move(hint));
        } else if (owner_->temp_cleanup_expanded_ && scan.scanned) {
            auto cat_label = [](os::CleanupCategoryId id) -> std::wstring {
                switch (id) {
                    case os::CleanupCategoryId::RecycleBin:
                        return std::wstring(TrZhEn(L"回收站", L"Recycle Bin"));
                    case os::CleanupCategoryId::TempFiles:
                        return std::wstring(TrZhEn(L"临时文件", L"Temporary files"));
                    case os::CleanupCategoryId::ThumbnailCache:
                        return std::wstring(TrZhEn(L"缩略图缓存", L"Thumbnails"));
                    case os::CleanupCategoryId::DirectXShaderCache:
                        return std::wstring(TrZhEn(L"DirectX 着色器缓存", L"DirectX Shader Cache"));
                    case os::CleanupCategoryId::WindowsUpdateCache:
                        return std::wstring(TrZhEn(L"Windows 更新缓存", L"Windows Update cache"));
                }
                return {};
            };

            for (const auto& cat : scan.categories) {
                SettingRow cr{};
                cr.kind = RowKind::ActionPair;
                cr.is_child_row = true;
                cr.checkable = true;
                cr.checked = is_cat_selected(cat.id);
                cr.enabled = !busy;
                cr.requires_elevation = cat.requires_elevation;
                cr.title = cat_label(cat.id);
                cr.badge_text = FormatStorageBytes(cat.bytes);
                cr.badge_tone = 4;
                cr.height_dip = kCardRowCompactHeightDip;
                cr.on_check = [this, id = cat.id](bool next_checked) {
                    if (!owner_) return;
                    auto& vec = owner_->temp_cleanup_selected_;
                    if (!next_checked) {
                        vec.erase(std::remove(vec.begin(), vec.end(), id), vec.end());
                    } else if (std::find(vec.begin(), vec.end(), id) == vec.end()) {
                        vec.push_back(id);
                    }
                    RebuildRows();
                };
                rows_.push_back(std::move(cr));
            }
        }
    }

    // 3. Native Windows Storage Sense Policy (HKCU StoragePolicy -> StorageUsage.dll)
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.row_clickable = true;
        r.row_expanded = storage_sense_expanded_;
        r.on_row_click = [this]() {
            storage_sense_expanded_ = !storage_sense_expanded_;
            RebuildRows();
        };
        r.title = std::wstring(TrZhEn(L"存储感知", L"Storage Sense"));
        r.toggle_on = sense.enabled;
        r.height_dip = kCardRowCompactHeightDip;
        r.on_toggle = [this](bool next) {
            if (!owner_) return;
            auto updated = owner_->storage_sense_;
            updated.enabled = next;
            if (!os::ApplyStorageSenseSettings(updated)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"存储感知设置保存失败", L"Failed to save Storage Sense setting")));
            }
            owner_->storage_sense_ = os::QueryStorageSenseSettings();
            RebuildRows();
        };
        rows_.push_back(std::move(r));

        if (storage_sense_expanded_) {
            auto format_cadence = [](uint32_t c) -> std::wstring {
                switch (c) {
                    case 1:  return std::wstring(TrZhEn(L"每天", L"Every day"));
                    case 7:  return std::wstring(TrZhEn(L"每周", L"Every week"));
                    case 30: return std::wstring(TrZhEn(L"每月", L"Every month"));
                    default: return std::wstring(TrZhEn(L"磁盘空间不足时", L"Low disk space"));
                }
            };
            auto format_days = [](uint32_t d) -> std::wstring {
                if (d == 0) return std::wstring(TrZhEn(L"从不", L"Never"));
                if (d == 1) return std::wstring(TrZhEn(L"超过 1 天", L"Over 1 day"));
                return I18n::IsEnglish()
                    ? std::format(L"Over {} days", d)
                    : ZhUiStr(std::format(L"超过 {} 天", d));
            };

            {
                SettingRow cr{};
                cr.kind = RowKind::Dropdown;
                cr.is_child_row = true;
                cr.title = std::wstring(TrZhEn(L"运行频率", L"Run Storage Sense"));
                cr.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn combo{};
                combo.label = format_cadence(sense.run_cadence);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 132.0f;
                combo.on_click = [this, cur = sense.run_cadence](const RectI& anchor_px) {
                    ShowStorageSenseCadenceMenu(cur, anchor_px);
                };
                cr.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(cr));
            }
            {
                SettingRow cr{};
                cr.kind = RowKind::Toggle;
                cr.is_child_row = true;
                cr.title = std::wstring(TrZhEn(L"自动删除临时应用文件", L"Delete temporary app files"));
                cr.toggle_on = sense.clean_temp_files;
                cr.height_dip = kCardRowCompactHeightDip;
                cr.on_toggle = [this](bool next) {
                    if (!owner_) return;
                    auto updated = owner_->storage_sense_;
                    updated.clean_temp_files = next;
                    (void)os::ApplyStorageSenseSettings(updated);
                    owner_->storage_sense_ = os::QueryStorageSenseSettings();
                    RebuildRows();
                };
                rows_.push_back(std::move(cr));
            }
            {
                SettingRow cr{};
                cr.kind = RowKind::Dropdown;
                cr.is_child_row = true;
                cr.title = std::wstring(TrZhEn(L"删除回收站中的旧文件", L"Delete old files in Recycle Bin"));
                cr.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn combo{};
                combo.label = format_days(sense.recycle_bin_days);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 132.0f;
                combo.on_click = [this, cur = sense.recycle_bin_days](const RectI& anchor_px) {
                    ShowStorageSenseDaysMenu(cur, false, anchor_px);
                };
                cr.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(cr));
            }
            {
                SettingRow cr{};
                cr.kind = RowKind::Dropdown;
                cr.is_child_row = true;
                cr.title = std::wstring(TrZhEn(L"删除“下载”中未打开的旧文件", L"Delete unopened files in Downloads"));
                cr.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn combo{};
                combo.label = format_days(sense.downloads_days);
                combo.dropdown_chevron = true;
                combo.min_width_dip = 132.0f;
                combo.on_click = [this, cur = sense.downloads_days](const RectI& anchor_px) {
                    ShowStorageSenseDaysMenu(cur, true, anchor_px);
                };
                cr.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(cr));
            }
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::ShowMonitorDropdownMenu(const RectI& anchor_px) {
    if (!owner_ || owner_->displays_.size() <= 1) return;
    EnsureSharedPopupReady();

    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (size_t i = 0; i < owner_->displays_.size(); ++i) {
        ui::PopupMenuItem item{};
        item.label = owner_->displays_[i].friendly_name;
        item.is_checked = (i == owner_->selected_display_index_);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, i]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            owner_->selected_display_index_ = i;
            RebuildRows();
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowRefreshRateDropdownMenu(const RectI& anchor_px) {
    if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
    EnsureSharedPopupReady();

    const auto& disp = owner_->displays_[owner_->selected_display_index_];
    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (uint32_t hz : disp.supported_hz) {
        ui::PopupMenuItem item{};
        item.label = std::format(L"{} Hz", hz);
        item.is_checked = (!disp.adv.drr_enabled && hz == disp.current_hz);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, hz]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            (void)owner_->ApplySelectedDisplayRefreshRate(hz);
            RebuildRows();
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowColorProfileDropdownMenu(
    const RectI& anchor_px) {
    if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
    EnsureSharedPopupReady();

    const auto& disp = owner_->displays_[owner_->selected_display_index_];
    const std::wstring dev_name = disp.device_name;
    const auto& sdr_list = disp.adv.sdr_color_profiles;
    const auto& hdr_list = disp.adv.hdr_color_profiles;
    const std::wstring& sdr_def = disp.adv.default_sdr_color_profile_file;
    const std::wstring& hdr_def = disp.adv.default_hdr_color_profile_file;
    const bool has_sdr = !sdr_list.empty();
    const bool has_hdr = !hdr_list.empty();
    const bool hdr_supported = disp.adv.hdr_supported;
    auto alive = owner_->alive_token_;

    std::vector<ui::PopupMenuItem> items;

    auto append_profile_group = [&](bool is_hdr_profile,
                                    const std::vector<os::DisplayColorProfileEntry>& profiles,
                                    const std::wstring& cur_def_file,
                                    bool show_header) {
        if (show_header) {
            ui::PopupMenuItem header{};
            header.label = is_hdr_profile
                ? std::wstring(TrZhEn(L"HDR 配置文件", L"HDR profiles"))
                : std::wstring(TrZhEn(L"SDR 配置文件", L"SDR profiles"));
            header.is_enabled = false;
            items.push_back(std::move(header));
        }
        for (const auto& prof : profiles) {
            ui::PopupMenuItem item{};
            item.label = prof.display_name;
            item.is_checked =
                !cur_def_file.empty() &&
                (::_wcsicmp(prof.file_name.c_str(), cur_def_file.c_str()) == 0);
            item.is_radio_check = true;
            const std::wstring target_file = prof.file_name;
            item.on_invoke = [this, alive, dev_name, target_file, is_hdr_profile]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                if (!os::SetDisplayColorProfileDefault(dev_name, target_file, is_hdr_profile)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"无法切换颜色配置文件",
                        L"Failed to switch color profile")));
                }
                owner_->RefreshDisplaySnapshots();
                RebuildRows();
            };
            items.push_back(std::move(item));
        }
    };

    if (!has_sdr && !has_hdr) {
        ui::PopupMenuItem empty_item{};
        empty_item.label = std::wstring(TrZhEn(L"暂无配置文件", L"No profiles added"));
        empty_item.is_enabled = false;
        items.push_back(std::move(empty_item));
    } else {
        if (has_sdr) {
            append_profile_group(false, sdr_list, sdr_def, hdr_supported || has_hdr);
        }
        if (has_sdr && has_hdr) {
            items.push_back(ui::PopupMenuItem::Separator());
        }
        if (has_hdr) {
            append_profile_group(true, hdr_list, hdr_def, true);
        }
    }

    items.push_back(ui::PopupMenuItem::Separator());

    // Add profile action (submenu for SDR / HDR on HDR-capable displays; direct picker otherwise)
    {
        ui::PopupMenuItem add_item{};
        add_item.icon = core::FluentIconGlyph::Add;
        if (hdr_supported) {
            add_item.label = std::wstring(TrZhEn(L"添加配置文件", L"Add profile"));

            ui::PopupMenuItem add_sdr{};
            add_sdr.label = std::wstring(TrZhEn(L"添加为 SDR 配置文件", L"Add as SDR profile"));
            add_sdr.on_invoke = [this, alive, dev_name]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                owner_->BrowseAndAddDisplayColorProfile(dev_name, false);
            };
            add_item.submenu_items.push_back(std::move(add_sdr));

            ui::PopupMenuItem add_hdr{};
            add_hdr.label = std::wstring(TrZhEn(L"添加为 HDR 配置文件", L"Add as HDR profile"));
            add_hdr.on_invoke = [this, alive, dev_name]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                owner_->BrowseAndAddDisplayColorProfile(dev_name, true);
            };
            add_item.submenu_items.push_back(std::move(add_hdr));
        } else {
            add_item.label = std::wstring(TrZhEn(L"添加配置文件", L"Add profile"));
            add_item.on_invoke = [this, alive, dev_name]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                owner_->BrowseAndAddDisplayColorProfile(dev_name, false);
            };
        }
        items.push_back(std::move(add_item));
    }

    // Remove current profile action
    const bool has_sdr_def = !sdr_def.empty();
    const bool has_hdr_def = !hdr_def.empty();
    auto make_remove_handler = [this, alive, dev_name](std::wstring target_file, bool is_hdr_profile) {
        return [this, alive, dev_name, target_file = std::move(target_file), is_hdr_profile]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::RemoveDisplayColorProfileAssociation(dev_name, target_file, is_hdr_profile)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"无法移除颜色配置文件",
                    L"Failed to remove color profile")));
            }
            owner_->RefreshDisplaySnapshots();
            RebuildRows();
        };
    };

    if (has_sdr_def && has_hdr_def) {
        ui::PopupMenuItem remove_menu{};
        remove_menu.label = std::wstring(TrZhEn(L"移除当前配置", L"Remove current profile"));
        remove_menu.icon = core::FluentIconGlyph::Delete;
        remove_menu.is_danger = true;

        ui::PopupMenuItem rm_sdr{};
        rm_sdr.label = std::wstring(TrZhEn(L"移除当前 SDR 配置", L"Remove current SDR profile"));
        rm_sdr.is_danger = true;
        rm_sdr.on_invoke = make_remove_handler(sdr_def, false);
        remove_menu.submenu_items.push_back(std::move(rm_sdr));

        ui::PopupMenuItem rm_hdr{};
        rm_hdr.label = std::wstring(TrZhEn(L"移除当前 HDR 配置", L"Remove current HDR profile"));
        rm_hdr.is_danger = true;
        rm_hdr.on_invoke = make_remove_handler(hdr_def, true);
        remove_menu.submenu_items.push_back(std::move(rm_hdr));

        items.push_back(std::move(remove_menu));
    } else if (has_sdr_def || has_hdr_def) {
        const bool rm_is_hdr = has_hdr_def;
        ui::PopupMenuItem remove_item{};
        remove_item.label = std::wstring(TrZhEn(L"移除当前配置", L"Remove current profile"));
        remove_item.icon = core::FluentIconGlyph::Delete;
        remove_item.is_danger = true;
        remove_item.on_invoke = make_remove_handler(rm_is_hdr ? hdr_def : sdr_def, rm_is_hdr);
        items.push_back(std::move(remove_item));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
    placement.max_width_dip = 460.0f;
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::BrowseAndAddDisplayColorProfile(
    std::wstring dev_name,
    bool is_hdr_profile) {
    if (browse_modal_open_ || dev_name.empty()) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const bool hdr_supported =
        (selected_display_index_ < displays_.size()) &&
        displays_[selected_display_index_].adv.hdr_supported;
    const std::wstring title(is_hdr_profile
        ? TrZhEn(L"添加为 HDR 颜色配置文件", L"Add as HDR color profile")
        : (hdr_supported
            ? TrZhEn(L"添加为 SDR 颜色配置文件", L"Add as SDR color profile")
            : TrZhEn(L"添加颜色配置文件", L"Add color profile")));
    const std::wstring filter_lbl(TrZhEn(L"颜色配置文件", L"Color Profiles"));
    const auto picked = RunShellFileOrFolderDialog(
        GetHwnd(),
        false,
        title,
        {},
        false,
        filter_lbl,
        L"*.icc;*.icm");
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    if (!os::AddDisplayColorProfileAssociation(dev_name, *picked, is_hdr_profile, true)) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"无法添加该颜色配置文件",
            L"Failed to add color profile")));
        return;
    }

    RefreshDisplaySnapshots();
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::SettingsRootWidget::ShowDpiScaleDropdownMenu(const RectI& anchor_px) {
    if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
    EnsureSharedPopupReady();

    const auto& disp = owner_->displays_[owner_->selected_display_index_];
    const std::wstring dev_name = disp.device_name;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(disp.adv.dpi_values.size());
    auto alive = owner_->alive_token_;
    for (uint32_t dpi : disp.adv.dpi_values) {
        ui::PopupMenuItem item{};
        const bool is_rec = (dpi == disp.adv.recommended_dpi_percent);
        item.label = std::format(
            L"{}%{}",
            dpi,
            is_rec ? TrZhEn(L" (推荐)", L" (Recommended)") : std::wstring_view{});
        item.is_checked = (dpi == disp.adv.current_dpi_percent);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, dev_name, dpi]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetDisplayDpiScale(dev_name, dpi)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"显示缩放比例切换失败",
                    L"Failed to apply the selected display scale")));
            }
            owner_->RefreshDisplaySnapshots();
            RebuildRows();
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowOrientationDropdownMenu(const RectI& anchor_px) {
    if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
    EnsureSharedPopupReady();

    const auto& disp = owner_->displays_[owner_->selected_display_index_];
    static constexpr std::array<uint32_t, 4> kOrientations = {
        DMDO_DEFAULT,
        DMDO_90,
        DMDO_180,
        DMDO_270,
    };

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kOrientations.size());
    auto alive = owner_->alive_token_;
    for (uint32_t orient : kOrientations) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(FormatOrientationLabel(orient));
        item.is_checked = (orient == disp.adv.orientation);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, orient]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            (void)owner_->ApplySelectedDisplayOrientation(orient);
            RebuildRows();
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowPowerModeDropdownMenu(
    os::PowerPerformanceMode current_mode,
    const RectI& anchor_px,
    std::function<void(os::PowerPerformanceMode)> on_pick) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<os::PowerPerformanceMode, 3> kModes = {
        os::PowerPerformanceMode::BestPowerEfficiency,
        os::PowerPerformanceMode::Balanced,
        os::PowerPerformanceMode::BestPerformance,
    };

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kModes.size());
    auto alive = owner_->alive_token_;
    for (os::PowerPerformanceMode mode : kModes) {
        ui::PopupMenuItem item{};
        item.label = FormatPowerPerformanceModeLabel(mode);
        item.is_checked = (mode == current_mode);
        item.is_radio_check = true;
        item.on_invoke = [alive, on_pick, mode]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire)) return;
            if (on_pick) {
                on_pick(mode);
            }
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowPowerTimeoutDropdownMenu(
    uint32_t current_sec,
    const RectI& anchor_px,
    std::function<void(uint32_t)> on_pick) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<uint32_t, 9> kPresets = {
        60u, 180u, 300u, 600u, 900u, 1800u, 3600u, 7200u, 0u,
    };

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kPresets.size());
    auto alive = owner_->alive_token_;
    for (uint32_t sec : kPresets) {
        ui::PopupMenuItem item{};
        item.label = FormatTimeoutSecondsLabel(sec);
        item.is_checked = (sec == current_sec);
        item.is_radio_check = true;
        item.on_invoke = [alive, on_pick, sec]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire)) return;
            if (on_pick) {
                on_pick(sec);
            }
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowEnergySaverThresholdDropdownMenu(
    uint32_t current_pct,
    const RectI& anchor_px,
    std::function<void(uint32_t)> on_pick) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<uint32_t, 7> kPresets = {
        0u, 10u, 20u, 30u, 40u, 50u, 100u,
    };

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kPresets.size());
    auto alive = owner_->alive_token_;
    for (uint32_t pct : kPresets) {
        ui::PopupMenuItem item{};
        item.label = FormatEnergySaverThresholdLabel(pct);
        item.is_checked = (pct == current_pct);
        item.is_radio_check = true;
        item.on_invoke = [alive, on_pick, pct]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire)) return;
            if (on_pick) {
                on_pick(pct);
            }
        };
        items.push_back(std::move(item));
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

void SettingsDialogWindow::SettingsRootWidget::ShowResolutionDropdownMenu(const RectI& anchor_px) {
    if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
    EnsureSharedPopupReady();

    const auto& disp = owner_->displays_[owner_->selected_display_index_];
    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (const auto& res : disp.supported_resolutions) {
        ui::PopupMenuItem item{};
        const bool is_rec =
            (disp.adv.preferred_width > 0u && disp.adv.preferred_height > 0u &&
             res.width == disp.adv.preferred_width && res.height == disp.adv.preferred_height);
        item.label = std::format(
            L"{} \u00D7 {}{}",
            res.width,
            res.height,
            is_rec ? TrZhEn(L" (推荐)", L" (Recommended)") : std::wstring_view{});
        item.is_checked =
            (res.width == disp.current_width && res.height == disp.current_height);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, w = res.width, h = res.height]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            (void)owner_->ApplySelectedDisplayResolution(w, h);
            RebuildRows();
        };
        items.push_back(std::move(item));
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

std::wstring SettingsDialogWindow::SettingsRootWidget::FormatPowerButtonActionLabel(os::PowerButtonAction act) {
    switch (act) {
        case os::PowerButtonAction::DoNothing: return std::wstring(TrZhEn(L"无操作", L"Do nothing"));
        case os::PowerButtonAction::Sleep:     return std::wstring(TrZhEn(L"睡眠", L"Sleep"));
        case os::PowerButtonAction::Hibernate: return std::wstring(TrZhEn(L"休眠", L"Hibernate"));
        case os::PowerButtonAction::ShutDown:  return std::wstring(TrZhEn(L"关机", L"Shut down"));
    }
    return std::wstring(TrZhEn(L"睡眠", L"Sleep"));
}

void SettingsDialogWindow::SettingsRootWidget::ShowPowerButtonActionDropdownMenu(
    os::PowerButtonAction current,
    bool is_lid,
    bool on_battery,
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    std::vector<os::PowerButtonAction> opts = {
        os::PowerButtonAction::DoNothing,
        os::PowerButtonAction::Sleep,
    };
    if (owner_->power_snapshot_.hibernate_supported || current == os::PowerButtonAction::Hibernate) {
        opts.push_back(os::PowerButtonAction::Hibernate);
    }
    opts.push_back(os::PowerButtonAction::ShutDown);

    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (const auto act : opts) {
        ui::PopupMenuItem it{};
        it.label = FormatPowerButtonActionLabel(act);
        it.is_checked = (act == current);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, is_lid, on_battery, act]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            const bool ok = is_lid
                ? os::SetLidCloseAction(on_battery, act)
                : os::SetPowerButtonAction(on_battery, act);
            if (!ok) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"电源操作设置失败", L"Failed to update power action")));
            }
            owner_->RefreshSystemAndPowerSnapshots();
            RebuildRows();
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

void SettingsDialogWindow::SettingsRootWidget::ShowConsoleLockDropdownMenu(bool current, bool on_battery, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (const bool opt : {true, false}) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(opt ? TrZhEn(L"是", L"Yes") : TrZhEn(L"否", L"No"));
        it.is_checked = (opt == current);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, on_battery, opt]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            owner_->SetConsoleLockOnWakeAsync(on_battery, opt);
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

void SettingsDialogWindow::SettingsRootWidget::ShowStorageSenseCadenceMenu(uint32_t current, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    struct CadenceOpt {
        uint32_t value;
        const wchar_t* zh;
        const wchar_t* en;
    };
    static constexpr std::array<CadenceOpt, 4> kOpts = {{
        {0u,  L"磁盘空间不足时", L"Low disk space"},
        {1u,  L"每天",           L"Every day"},
        {7u,  L"每周",           L"Every week"},
        {30u, L"每月",           L"Every month"},
    }};

    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (const auto& opt : kOpts) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(TrZhEn(opt.zh, opt.en));
        it.is_checked = (opt.value == current);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, v = opt.value]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            auto updated = owner_->storage_sense_;
            updated.run_cadence = v;
            (void)os::ApplyStorageSenseSettings(updated);
            owner_->storage_sense_ = os::QueryStorageSenseSettings();
            RebuildRows();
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

void SettingsDialogWindow::SettingsRootWidget::ShowStorageSenseDaysMenu(uint32_t current, bool is_downloads, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<uint32_t, 5> kDays = {0u, 1u, 14u, 30u, 60u};
    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (const uint32_t d : kDays) {
        ui::PopupMenuItem it{};
        if (d == 0u) {
            it.label = std::wstring(TrZhEn(L"从不", L"Never"));
        } else if (d == 1u) {
            it.label = std::wstring(TrZhEn(L"超过 1 天", L"Over 1 day"));
        } else {
            it.label = I18n::IsEnglish()
                ? std::format(L"Over {} days", d)
                : ZhUiStr(std::format(L"超过 {} 天", d));
        }
        it.is_checked = (d == current);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, is_downloads, d]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            auto updated = owner_->storage_sense_;
            if (is_downloads) {
                updated.downloads_days = d;
            } else {
                updated.recycle_bin_days = d;
            }
            (void)os::ApplyStorageSenseSettings(updated);
            owner_->storage_sense_ = os::QueryStorageSenseSettings();
            RebuildRows();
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

std::vector<SettingsDialogWindow::DisplayAdapterSnapshot>
SettingsDialogWindow::CollectDisplaySnapshots(bool is_english) {
    std::vector<DisplayAdapterSnapshot> collected;

    // Query friendly monitor names via QueryDisplayConfig
    struct PathFriendlyInfo {
        std::wstring friendly_name;
        bool is_internal = false;
    };
    std::unordered_map<std::wstring, PathFriendlyInfo> gdi_to_friendly;

    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) == ERROR_SUCCESS &&
        path_count > 0) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
        if (::QueryDisplayConfig(
                QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) ==
            ERROR_SUCCESS) {
            paths.resize(path_count);
            for (const auto& p : paths) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
                src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                src_name.header.size = sizeof(src_name);
                src_name.header.adapterId = p.sourceInfo.adapterId;
                src_name.header.id = p.sourceInfo.id;
                if (::DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) {
                    continue;
                }

                DISPLAYCONFIG_TARGET_DEVICE_NAME tgt_name{};
                tgt_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                tgt_name.header.size = sizeof(tgt_name);
                tgt_name.header.adapterId = p.targetInfo.adapterId;
                tgt_name.header.id = p.targetInfo.id;

                PathFriendlyInfo info{};
                info.is_internal =
                    (p.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) ||
                    (p.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED);
                if (::DisplayConfigGetDeviceInfo(&tgt_name.header) == ERROR_SUCCESS &&
                    tgt_name.monitorFriendlyDeviceName[0] != L'\0') {
                    info.friendly_name = tgt_name.monitorFriendlyDeviceName;
                }
                gdi_to_friendly[src_name.viewGdiDeviceName] = std::move(info);
            }
        }
    }

    for (DWORD dev_idx = 0;; ++dev_idx) {
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (::EnumDisplayDevicesW(nullptr, dev_idx, &dd, 0) == FALSE) {
            break;
        }
        if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            continue;
        }

        DEVMODEW cur_dm{};
        cur_dm.dmSize = sizeof(cur_dm);
        if (::EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur_dm, 0) == FALSE) {
            continue;
        }

        DisplayAdapterSnapshot snap{};
        snap.device_name = dd.DeviceName;
        snap.is_primary = ((dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0);
        snap.current_width = cur_dm.dmPelsWidth;
        snap.current_height = cur_dm.dmPelsHeight;
        snap.current_hz = (cur_dm.dmDisplayFrequency > 1) ? cur_dm.dmDisplayFrequency : 60;

        const size_t disp_num = collected.size() + 1;
        auto fit = gdi_to_friendly.find(snap.device_name);
        if (fit != gdi_to_friendly.end() && !fit->second.friendly_name.empty()) {
            snap.friendly_name = std::format(L"{}: {}", disp_num, fit->second.friendly_name);
        } else if (fit != gdi_to_friendly.end() && fit->second.is_internal) {
            snap.friendly_name = std::format(
                L"{}: {}", disp_num, is_english ? L"Internal Display" : L"内建显示器");
        } else {
            snap.friendly_name = std::format(
                L"{}: {}", disp_num, is_english ? L"External Display" : L"外接显示器");
        }

        const bool cur_landscape = (cur_dm.dmPelsWidth >= cur_dm.dmPelsHeight);
        for (DWORD m_idx = 0;; ++m_idx) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (::EnumDisplaySettingsExW(dd.DeviceName, m_idx, &dm, 0) == FALSE) {
                break;
            }
            if (dm.dmBitsPerPel < 24 || dm.dmPelsWidth < 800 || dm.dmPelsHeight < 600) {
                continue;
            }
            const bool mode_landscape = (dm.dmPelsWidth >= dm.dmPelsHeight);
            if (mode_landscape != cur_landscape) {
                continue;
            }

            DisplayResolutionOption res_opt{dm.dmPelsWidth, dm.dmPelsHeight};
            if (std::find(
                    snap.supported_resolutions.begin(),
                    snap.supported_resolutions.end(),
                    res_opt) == snap.supported_resolutions.end()) {
                snap.supported_resolutions.push_back(res_opt);
            }

            if (dm.dmPelsWidth == snap.current_width &&
                dm.dmPelsHeight == snap.current_height &&
                dm.dmDisplayFrequency > 1) {
                if (std::find(
                        snap.supported_hz.begin(),
                        snap.supported_hz.end(),
                        dm.dmDisplayFrequency) == snap.supported_hz.end()) {
                    snap.supported_hz.push_back(dm.dmDisplayFrequency);
                }
            }
        }

        if (std::find(snap.supported_hz.begin(), snap.supported_hz.end(), snap.current_hz) ==
            snap.supported_hz.end()) {
            snap.supported_hz.push_back(snap.current_hz);
        }
        std::sort(snap.supported_hz.begin(), snap.supported_hz.end(), std::greater<uint32_t>());

        const DisplayResolutionOption cur_res{snap.current_width, snap.current_height};
        if (std::find(
                snap.supported_resolutions.begin(),
                snap.supported_resolutions.end(),
                cur_res) == snap.supported_resolutions.end()) {
            snap.supported_resolutions.push_back(cur_res);
        }
        std::sort(
            snap.supported_resolutions.begin(),
            snap.supported_resolutions.end(),
            [](const DisplayResolutionOption& a, const DisplayResolutionOption& b) noexcept {
                const uint64_t area_a = static_cast<uint64_t>(a.width) * a.height;
                const uint64_t area_b = static_cast<uint64_t>(b.width) * b.height;
                if (area_a != area_b) {
                    return area_a > area_b;
                }
                return a.width > b.width;
            });

        snap.adv = os::QueryDisplayAdvancedInfo(snap.device_name);
        collected.push_back(std::move(snap));
    }

    return collected;
}

void SettingsDialogWindow::ApplyCollectedDisplaySnapshots(
    std::vector<DisplayAdapterSnapshot> collected) {
    displays_ = std::move(collected);
    displays_loaded_ = true;
    displays_refreshed_at_ = std::chrono::steady_clock::now();
    if (selected_display_index_ >= displays_.size()) {
        selected_display_index_ = 0;
        for (size_t i = 0; i < displays_.size(); ++i) {
            if (displays_[i].is_primary) {
                selected_display_index_ = i;
                break;
            }
        }
    }
}

void SettingsDialogWindow::RefreshDisplaySnapshots() {
    ApplyCollectedDisplaySnapshots(CollectDisplaySnapshots(I18n::IsEnglish()));
}

void SettingsDialogWindow::RefreshSystemAndPowerSnapshots() {
    power_snapshot_ = os::QueryPowerSettings();
    graphics_snapshot_ = os::QueryGraphicsSettings();
    graphics_loaded_ = true;
    storage_sense_ = os::QueryStorageSenseSettings();
    storage_sense_loaded_ = true;
    system_power_snapshots_loaded_ = true;
    system_power_refreshed_at_ = std::chrono::steady_clock::now();
}

void SettingsDialogWindow::RefreshStorageOverviewAsync() {
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        storage_overview_ = os::QueryStorageOverview();
        storage_overview_loaded_ = true;
        storage_overview_loading_ = false;
        storage_overview_refreshed_at_ = std::chrono::steady_clock::now();
        return;
    }
    storage_overview_loading_ = true;
    const uint64_t seq = ++storage_overview_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, seq]() {
        os::StorageOverviewSnapshot snap = os::QueryStorageOverview();
        bus->PostCallbackToMainThread([this, weak_alive, seq, snap = std::move(snap)]() mutable {
            auto alive = weak_alive.lock();
            if (!alive || !alive->alive.load(std::memory_order_acquire) || seq != storage_overview_seq_) {
                return;
            }
            storage_overview_ = std::move(snap);
            storage_overview_loaded_ = true;
            storage_overview_loading_ = false;
            storage_overview_refreshed_at_ = std::chrono::steady_clock::now();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Display && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::RefreshDisplayAndPowerAsync(bool force) {
    constexpr auto kTtl = std::chrono::seconds(30);
    const bool displays_fresh = displays_loaded_ && IsSnapshotFresh(displays_refreshed_at_, kTtl);
    const bool power_fresh = system_power_snapshots_loaded_ && IsSnapshotFresh(system_power_refreshed_at_, kTtl);
    if (!force && displays_fresh && power_fresh) {
        return;
    }
    if (display_power_loading_ && !force) {
        return;
    }
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        RefreshDisplaySnapshots();
        RefreshSystemAndPowerSnapshots();
        return;
    }
    display_power_loading_ = true;
    const uint64_t req_seq = ++display_power_query_seq_;
    const bool is_english = I18n::IsEnglish();
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq, is_english]() {
        auto disps = CollectDisplaySnapshots(is_english);
        auto pwr = os::QueryPowerSettings();
        auto gfx = os::QueryGraphicsSettings();
        auto sense = os::QueryStorageSenseSettings();
        bus->PostCallbackToMainThread(
            [this, weak_alive, req_seq,
             disps = std::move(disps),
             pwr = std::move(pwr),
             gfx = std::move(gfx),
             sense = std::move(sense)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                    req_seq != display_power_query_seq_) {
                    return;
                }
                ApplyCollectedDisplaySnapshots(std::move(disps));
                power_snapshot_ = std::move(pwr);
                graphics_snapshot_ = std::move(gfx);
                graphics_loaded_ = true;
                storage_sense_ = std::move(sense);
                storage_sense_loaded_ = true;
                system_power_snapshots_loaded_ = true;
                system_power_refreshed_at_ = std::chrono::steady_clock::now();
                display_power_loading_ = false;
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Display && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    });
}

void SettingsDialogWindow::ToggleHagsAsync(bool enabled) {
    if (hags_busy_) return;
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        bool cancelled = false;
        if (!os::SetHagsEnabled(enabled, cancelled) && !cancelled) {
            ShowToastWarning(std::wstring(TrZhEn(
                L"硬件加速 GPU 计划设置失败",
                L"Failed to update hardware-accelerated GPU scheduling")));
        }
        graphics_snapshot_ = os::QueryGraphicsSettings();
        if (root_widget_) root_widget_->RebuildRows();
        return;
    }
    hags_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, enabled]() {
        bool cancelled = false;
        const bool ok = os::SetHagsEnabled(enabled, cancelled);
        os::GraphicsSettingsSnapshot next_snap = os::QueryGraphicsSettings();
        bus->PostCallbackToMainThread([this, weak_alive, ok, cancelled, next_snap]() {
            auto alive = weak_alive.lock();
            if (!alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }
            hags_busy_ = false;
            graphics_snapshot_ = next_snap;
            if (ok && next_snap.hags_reboot_pending) {
                ShowToastInfo(std::wstring(TrZhEn(
                    L"已保存更改，重启电脑后生效",
                    L"Saved. Restart your PC for changes to take effect")));
            } else if (!ok && !cancelled) {
                ShowToastWarning(std::wstring(TrZhEn(
                    L"硬件加速 GPU 计划设置失败",
                    L"Failed to update hardware-accelerated GPU scheduling")));
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Display && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::SetConsoleLockOnWakeAsync(bool on_battery, bool require_signin) {
    if (console_lock_busy_) return;
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        bool cancelled = false;
        if (!os::SetConsoleLockOnWake(on_battery, require_signin, &cancelled) && !cancelled) {
            ShowToastWarning(std::wstring(TrZhEn(
                L"唤醒登录设置更新失败",
                L"Failed to update wake sign-in setting")));
        }
        RefreshSystemAndPowerSnapshots();
        if (root_widget_) root_widget_->RebuildRows();
        return;
    }

    console_lock_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, on_battery, require_signin]() {
        bool cancelled = false;
        const bool ok = os::SetConsoleLockOnWake(on_battery, require_signin, &cancelled);
        os::PowerSettingsSnapshot next_pwr = os::QueryPowerSettings();
        bus->PostCallbackToMainThread([this, weak_alive, ok, cancelled, next_pwr]() {
            auto alive = weak_alive.lock();
            if (!alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }
            console_lock_busy_ = false;
            power_snapshot_ = next_pwr;
            if (!ok && !cancelled) {
                ShowToastWarning(std::wstring(TrZhEn(
                    L"唤醒登录设置更新失败",
                    L"Failed to update wake sign-in setting")));
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Display && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::ScanTempFilesAsync() {
    if (temp_cleanup_scanning_ || temp_cleanup_cleaning_) return;
    if (storage_scan_cancel_token_) {
        storage_scan_cancel_token_->store(true, std::memory_order_release);
    }
    storage_scan_cancel_token_ = std::make_shared<std::atomic<bool>>(false);
    auto cancel_tok = storage_scan_cancel_token_;
    const uint64_t seq = ++temp_cleanup_seq_;
    temp_cleanup_scanning_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        temp_cleanup_scan_ = os::ScanTemporaryFiles(cancel_tok.get());
        temp_cleanup_scanning_ = false;
        temp_cleanup_selected_.clear();
        for (const auto& cat : temp_cleanup_scan_.categories) {
            if (cat.default_selected && cat.bytes > 0) {
                temp_cleanup_selected_.push_back(cat.id);
            }
        }
        if (root_widget_) root_widget_->RebuildRows();
        return;
    }

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, seq, cancel_tok]() {
        os::TempCleanupScanSnapshot snap = os::ScanTemporaryFiles(cancel_tok.get());
        bus->PostCallbackToMainThread([this, weak_alive, seq, snap = std::move(snap)]() mutable {
            auto alive = weak_alive.lock();
            if (!alive || !alive->alive.load(std::memory_order_acquire) || seq != temp_cleanup_seq_) {
                return;
            }
            temp_cleanup_scanning_ = false;
            temp_cleanup_scan_ = std::move(snap);
            temp_cleanup_selected_.clear();
            for (const auto& cat : temp_cleanup_scan_.categories) {
                if (cat.default_selected && cat.bytes > 0) {
                    temp_cleanup_selected_.push_back(cat.id);
                }
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Display && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::CleanSelectedTempFilesAsync() {
    if (temp_cleanup_scanning_ || temp_cleanup_cleaning_ || temp_cleanup_selected_.empty()) return;
    if (storage_scan_cancel_token_) {
        storage_scan_cancel_token_->store(true, std::memory_order_release);
    }
    storage_scan_cancel_token_ = std::make_shared<std::atomic<bool>>(false);
    auto cancel_tok = storage_scan_cancel_token_;
    const uint64_t seq = ++temp_cleanup_seq_;
    auto selected_copy = temp_cleanup_selected_;
    temp_cleanup_cleaning_ = true;
    if (root_widget_) root_widget_->RebuildRows();

    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        (void)os::CleanSelectedTemporaryFiles(selected_copy, cancel_tok.get());
        temp_cleanup_cleaning_ = false;
        ScanTempFilesAsync();
        RefreshStorageOverviewAsync();
        return;
    }

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, seq, cancel_tok, selected_copy = std::move(selected_copy)]() {
        os::TempCleanupExecResult res = os::CleanSelectedTemporaryFiles(selected_copy, cancel_tok.get());
        os::TempCleanupScanSnapshot rescan = os::ScanTemporaryFiles(cancel_tok.get());
        bus->PostCallbackToMainThread([this, weak_alive, seq, res = std::move(res), rescan = std::move(rescan)]() mutable {
            auto alive = weak_alive.lock();
            if (!alive || !alive->alive.load(std::memory_order_acquire) || seq != temp_cleanup_seq_) {
                return;
            }
            temp_cleanup_cleaning_ = false;
            temp_cleanup_scan_ = std::move(rescan);
            temp_cleanup_selected_.clear();
            for (const auto& cat : temp_cleanup_scan_.categories) {
                if (cat.default_selected && cat.bytes > 0) {
                    temp_cleanup_selected_.push_back(cat.id);
                }
            }
            if (res.succeeded && res.freed_bytes > 0) {
                ShowToastInfo(I18n::IsEnglish()
                    ? std::format(L"Freed {}", SettingsRootWidget::FormatStorageBytes(res.freed_bytes))
                    : ZhUiStr(std::format(L"已释放 {}", SettingsRootWidget::FormatStorageBytes(res.freed_bytes))));
            } else if (!res.succeeded && !res.user_cancelled) {
                ShowToastWarning(std::wstring(TrZhEn(L"临时文件清理未完成", L"Cleanup did not complete")));
            }
            RefreshStorageOverviewAsync();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Display && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::RequestDisableVolumeEncryption(
    wchar_t drive_letter,
    std::wstring drive_label) {
    if (storage_decrypt_busy_letter_ != 0) return;

    if (ui::MessageDialogWindow::IsInitialized()) {
        auto alive = alive_token_;
        ui::MessageDialogRequest req{};
        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
        req.tone = ui::MessageDialogTone::Warning;
        req.title = std::wstring(TrZhEn(L"关闭设备加密？", L"Turn off device encryption?"));
        req.message = I18n::IsEnglish()
            ? std::format(
                  L"Decrypt {} in the background? Administrator permission is required, and decryption may take several minutes.",
                  drive_label)
            : ZhUiStr(std::format(
                  L"确定要关闭「{}」的设备加密吗？需要管理员权限，后台解密可能需要几分钟时间。",
                  drive_label));
        req.buttons.push_back(ui::MessageDialogButton{
            1, std::wstring(TrZhEn(L"关闭加密", L"Turn off")), ui::MessageDialogButtonStyle::Danger});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Primary});
        req.default_button_id = 2;
        req.cancel_button_id = 2;

        ui::MessageDialogResult mr{};
        {
            ScopedFlagGuard modal_guard(browse_modal_open_);
            mr = ui::MessageDialogWindow::ShowModal(req);
        }
        if (!alive || !alive->alive.load(std::memory_order_acquire) || mr.button_id != 1) {
            return;
        }
    }

    storage_decrypt_busy_letter_ = drive_letter;
    if (root_widget_) root_widget_->RebuildRows();

    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        bool cancelled = false;
        std::wstring err;
        (void)os::DisableVolumeEncryptionElevated(drive_letter, cancelled, err);
        storage_decrypt_busy_letter_ = 0;
        RefreshStorageOverviewAsync();
        return;
    }

    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, drive_letter]() {
        bool cancelled = false;
        std::wstring err;
        const bool ok = os::DisableVolumeEncryptionElevated(drive_letter, cancelled, err);
        bus->PostCallbackToMainThread([this, weak_alive, ok, cancelled]() {
            auto alive = weak_alive.lock();
            if (!alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }
            storage_decrypt_busy_letter_ = 0;
            if (ok) {
                ShowToastInfo(std::wstring(TrZhEn(
                    L"已开始后台解密，期间可正常使用电脑",
                    L"Decryption started in the background")));
            } else if (!cancelled) {
                ShowToastWarning(std::wstring(TrZhEn(
                    L"关闭设备加密失败", L"Failed to turn off device encryption")));
            }
            RefreshStorageOverviewAsync();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Display && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::OpenStorageDriveInExplorer(const std::wstring& root_path) {
    if (ctx_.eventBus == nullptr || root_path.empty()) return;
    events::RequestNavigateAndSelectEvent ev{};
    ev.folderOrVirtualPath = root_path;
    ev.openInNewTab = true;
    ctx_.eventBus->Publish(ev);
}

bool SettingsDialogWindow::ApplySelectedDisplayRefreshRate(uint32_t new_hz) {
    if (selected_display_index_ >= displays_.size()) {
        return false;
    }
    const std::wstring dev_name = displays_[selected_display_index_].device_name;
    const bool was_drr_enabled = displays_[selected_display_index_].adv.drr_enabled;
    if (was_drr_enabled) {
        (void)os::SetDisplayDrrEnabled(dev_name, false);
    }

    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (::EnumDisplaySettingsExW(dev_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) == FALSE) {
        RefreshDisplaySnapshots();
        return false;
    }
    if (dm.dmDisplayFrequency == new_hz) {
        if (was_drr_enabled) {
            RefreshDisplaySnapshots();
        }
        return true;
    }

    dm.dmDisplayFrequency = new_hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY |
                  DM_DISPLAYORIENTATION;

    LONG status = ::ChangeDisplaySettingsExW(dev_name.c_str(), &dm, nullptr, CDS_TEST, nullptr);
    if (status == DISP_CHANGE_SUCCESSFUL) {
        status = ::ChangeDisplaySettingsExW(
            dev_name.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    } else {
        DEVMODEW freq_only{};
        freq_only.dmSize = sizeof(freq_only);
        freq_only.dmDisplayFrequency = new_hz;
        freq_only.dmFields = DM_DISPLAYFREQUENCY;
        status = ::ChangeDisplaySettingsExW(
            dev_name.c_str(), &freq_only, nullptr, CDS_UPDATEREGISTRY, nullptr);
    }

    RefreshDisplaySnapshots();
    if (status != DISP_CHANGE_SUCCESSFUL) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"当前显示驱动不支持切换到该刷新率",
            L"The display driver rejected the requested refresh rate")));
        return false;
    }
    return true;
}

void SettingsDialogWindow::ArmDisplayRevertConfirmation(
    std::wstring dev_name,
    const DEVMODEW& prev_dm) {
    revert_display_device_ = std::move(dev_name);
    revert_display_devmode_ = prev_dm;
    has_pending_resolution_revert_ = true;
    resolution_revert_seconds_ = kResolutionRevertTimeoutSeconds;
    SetActiveModal(OverlayModalKind::ResolutionRevertConfirm);
    if (root_widget_) {
        root_widget_->SetColorPickerInputsVisible(false);
        root_widget_->RequestFocus();
    }

    user_dragged_position_ = false;
    if (IsValid()) {
        active_monitor_ = ResolveTargetMonitor(active_monitor_);
        ApplyWindowGeometryForCurrentState();
        (void)::SetTimer(GetHwnd(), kResolutionRevertTimerId, 1000, nullptr);
        (void)ForceActivateWindow(GetHwnd());
        ::SetFocus(GetHwnd());
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

bool SettingsDialogWindow::ApplySelectedDisplayOrientation(uint32_t new_orientation) {
    if (selected_display_index_ >= displays_.size()) {
        return false;
    }
    const auto& disp = displays_[selected_display_index_];
    if (disp.adv.orientation == new_orientation) {
        return true;
    }
    const std::wstring dev_name = disp.device_name;
    DEVMODEW prev_dm{};
    const bool ok = os::SetDisplayOrientation(dev_name, new_orientation, &prev_dm);
    RefreshDisplaySnapshots();
    if (!ok) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"显示方向切换失败",
            L"Failed to apply the selected display orientation")));
        return false;
    }

    ArmDisplayRevertConfirmation(dev_name, prev_dm);
    return true;
}

bool SettingsDialogWindow::ApplySelectedDisplayResolution(uint32_t width, uint32_t height) {
    if (selected_display_index_ >= displays_.size()) {
        return false;
    }
    const auto& disp = displays_[selected_display_index_];
    if (disp.current_width == width && disp.current_height == height) {
        return true;
    }
    const std::wstring dev_name = disp.device_name;
    const uint32_t preferred_hz = disp.current_hz;

    DEVMODEW prev_dm{};
    prev_dm.dmSize = sizeof(prev_dm);
    if (::EnumDisplaySettingsExW(dev_name.c_str(), ENUM_CURRENT_SETTINGS, &prev_dm, 0) == FALSE) {
        return false;
    }

    DEVMODEW best_dm{};
    bool found_mode = false;
    for (DWORD m_idx = 0;; ++m_idx) {
        DEVMODEW cand{};
        cand.dmSize = sizeof(cand);
        if (::EnumDisplaySettingsExW(dev_name.c_str(), m_idx, &cand, 0) == FALSE) {
            break;
        }
        if (cand.dmPelsWidth == width && cand.dmPelsHeight == height && cand.dmBitsPerPel >= 24) {
            if (!found_mode || cand.dmDisplayFrequency == preferred_hz ||
                (best_dm.dmDisplayFrequency != preferred_hz &&
                 cand.dmDisplayFrequency > best_dm.dmDisplayFrequency)) {
                best_dm = cand;
                found_mode = true;
            }
        }
    }

    if (!found_mode) {
        best_dm = prev_dm;
        best_dm.dmPelsWidth = width;
        best_dm.dmPelsHeight = height;
    }

    best_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    LONG status = ::ChangeDisplaySettingsExW(dev_name.c_str(), &best_dm, nullptr, CDS_TEST, nullptr);
    if (status == DISP_CHANGE_SUCCESSFUL) {
        status = ::ChangeDisplaySettingsExW(
            dev_name.c_str(), &best_dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    }

    RefreshDisplaySnapshots();
    if (status != DISP_CHANGE_SUCCESSFUL) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"显示器分辨率切换失败",
            L"Failed to apply the selected display resolution")));
        return false;
    }

    // Arm 15-second Windows-style revert confirmation overlay & recenter window on screen
    ArmDisplayRevertConfirmation(dev_name, prev_dm);
    return true;
}

void SettingsDialogWindow::ConfirmPendingResolutionChange() {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
    }
    has_pending_resolution_revert_ = false;
    revert_display_device_.clear();
    if (active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
        SetActiveModal(OverlayModalKind::None);
    }
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::RevertPendingResolutionChange() {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
    }
    if (has_pending_resolution_revert_ && !revert_display_device_.empty()) {
        has_pending_resolution_revert_ = false;
        DEVMODEW restore_dm = revert_display_devmode_;
        restore_dm.dmSize = sizeof(restore_dm);
        restore_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                              DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
        LONG st = ::ChangeDisplaySettingsExW(
            revert_display_device_.c_str(), &restore_dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        if (st != DISP_CHANGE_SUCCESSFUL) {
            restore_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
            (void)::ChangeDisplaySettingsExW(
                revert_display_device_.c_str(), &restore_dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        }
        revert_display_device_.clear();
        RefreshDisplaySnapshots();
    } else {
        has_pending_resolution_revert_ = false;
    }

    if (active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
        SetActiveModal(OverlayModalKind::None);
    }

    if (is_visible_ && IsValid()) {
        user_dragged_position_ = false;
        active_monitor_ = ResolveTargetMonitor(active_monitor_);
        ApplyWindowGeometryForCurrentState();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
    }
}

} // namespace liteshell::modules
