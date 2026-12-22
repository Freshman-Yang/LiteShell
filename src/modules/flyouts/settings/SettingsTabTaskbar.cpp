#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildTaskbarAndPanelsTab(const core::AppConfig& app_cfg) {
    // Group 1: Taskbar
    AddSectionHeader(std::wstring(TrZhEn(L"任务栏", L"Taskbar")));

    // 1. Taskbar alignment (Left / Center)
    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"图标对齐", L"Icon alignment"));
        r.height_dip = kCardRowCompactHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"靠左", L"Left")),
            std::wstring(TrZhEn(L"居中", L"Center")),
        };
        r.active_segment = (app_cfg.taskbar.alignment == "left") ? 0 : 1;
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.taskbar.alignment = (idx == 0) ? "left" : "center";
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // 2. Taskbar behavior (Always / Half-hidden / Auto-hide)
    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"任务栏行为", L"Taskbar behavior"));
        r.subtitle = std::wstring(TrZhEn(
            L"自动半隐藏会保留状态区以显示时间等信息",
            L"Half-hide keeps a compact status strip to show time and status"));
        r.height_dip = kCardRowTallHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"始终显示", L"Always")),
            std::wstring(TrZhEn(L"自动半隐藏", L"Half-hide")),
            std::wstring(TrZhEn(L"自动隐藏", L"Auto-hide")),
        };
        const auto vis_mode = app_cfg.taskbar.GetVisibilityModeEnum();
        r.active_segment = (vis_mode == events::TaskbarVisibilityMode::HalfHidden)
            ? 1
            : ((vis_mode == events::TaskbarVisibilityMode::AutoHide) ? 2 : 0);
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.taskbar.visibility_mode = (idx == 1)
                ? "half_hidden"
                : ((idx == 2) ? "auto_hide" : "always_visible");
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // 3. Secondary monitor taskbar
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"副屏显示任务栏", L"Show taskbar on secondary monitors"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = app_cfg.taskbar.show_on_secondary_monitors;
        r.on_toggle = [this](bool on) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.taskbar.show_on_secondary_monitors = on;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // 4. Task View (virtual desktops) taskbar button
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"任务视图", L"Task View"));
        r.subtitle = std::wstring(TrZhEn(
            L"在任务栏显示虚拟桌面与任务视图按钮 (Win+Tab)",
            L"Show the Task View button for virtual desktops on the taskbar (Win+Tab)"));
        r.height_dip = kCardRowTallHeightDip;
        r.toggle_on = app_cfg.taskbar.show_task_view_button;
        r.on_toggle = [this](bool on) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.taskbar.show_task_view_button = on;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // 5. Taskbar touch keyboard icon policy (auto / always / never)
    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"触摸键盘图标", L"Touch keyboard icon"));
        r.height_dip = kCardRowCompactHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"无键盘时", L"No keyboard")),
            std::wstring(TrZhEn(L"始终", L"Always")),
            std::wstring(TrZhEn(L"从不", L"Never")),
        };
        const auto& tk_mode = app_cfg.taskbar.touch_keyboard_icon;
        r.active_segment = (tk_mode == "always") ? 1u : ((tk_mode == "never") ? 2u : 0u);
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.taskbar.touch_keyboard_icon = (idx == 1u)
                ? "always"
                : ((idx == 2u) ? "never" : "auto");
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // Group 2: Flyout panels
    AddSectionHeader(std::wstring(TrZhEn(L"弹出面板", L"Flyout panels")));

    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"快捷设置布局", L"Quick Settings layout"));
        r.height_dip = kCardRowCompactHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"现代卡片", L"Modern Bento")),
            std::wstring(TrZhEn(L"Win11 经典", L"Win11 Grid")),
        };
        r.active_segment =
            (app_cfg.flyouts.GetQuickSettingsStyleEnum() == core::QuickSettingsLayoutStyle::Win11) ? 1 : 0;
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.flyouts.quick_settings_style = (idx == 1) ? "win11" : "bento";
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"隐藏开始菜单用户头像", L"Hide Start menu user avatar"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = app_cfg.start_menu.hide_user_avatar;
        r.on_toggle = [this](bool on) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.start_menu.hide_user_avatar = on;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"隐藏开始菜单用户名", L"Hide Start menu user name"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = app_cfg.start_menu.hide_user_name;
        r.on_toggle = [this](bool on) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.start_menu.hide_user_name = on;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // Group 3: Notifications
    {
        std::vector<InlineActionBtn> notif_hdr_btns;
        if (!app_cfg.flyouts.notification_muted_apps.empty()) {
            InlineActionBtn clear_btn{};
            clear_btn.label = std::wstring(TrZhEn(L"清空屏蔽", L"Clear all"));
            clear_btn.on_click = [this](const RectI&) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.flyouts.notification_muted_apps.clear();
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            notif_hdr_btns.push_back(std::move(clear_btn));
        }
        notifications_section_row_index_ = rows_.size();
        AddSectionHeader(
            std::wstring(TrZhEn(L"通知", L"Notifications")),
            std::move(notif_hdr_btns));

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"通知提示音", L"Notification sound"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = app_cfg.flyouts.notification_sound_enabled;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.flyouts.notification_sound_enabled = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"勿扰模式", L"Do not disturb"));
            r.subtitle = std::wstring(TrZhEn(
                L"静音并隐藏弹窗，通知仅收纳到通知中心",
                L"Silence banners and sounds; keep notifications in Notification Center"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = dnd_rules_expanded_;
            r.on_toggle = [this](bool next) {
                dnd_rules_expanded_ = next;
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (dnd_rules_expanded_) {
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"开启勿扰模式", L"Turn on do not disturb"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = owner_ ? owner_->GetEffectiveDoNotDisturb()
                                     : app_cfg.flyouts.notification_do_not_disturb;
                r.on_toggle = [this](bool on) {
                    if (!owner_) return;
                    owner_->SetEffectiveDoNotDisturb(on);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"定时勿扰", L"Schedule do not disturb"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = app_cfg.flyouts.notification_dnd_schedule_enabled;
                r.on_toggle = [this](bool on) {
                    if (!owner_) return;
                    owner_->SetDoNotDisturbScheduleEnabled(on);
                    RebuildRows();
                };
                const int32_t start_h = static_cast<int32_t>(
                    app_cfg.flyouts.notification_dnd_schedule_start_hour % 24u);
                const int32_t end_h = static_cast<int32_t>(
                    app_cfg.flyouts.notification_dnd_schedule_end_hour % 24u);

                InlineActionBtn time_btn{};
                time_btn.label = std::format(L"{:02d}:00 – {:02d}:00", start_h, end_h);
                time_btn.dropdown_chevron = true;
                time_btn.min_width_dip = 124.0f;
                time_btn.on_click = [this, start_h, end_h](const RectI&) {
                    OpenActiveHoursPickerModal(
                        start_h,
                        end_h,
                        SettingsDialogWindow::TimeRangePickerTarget::DndSchedule);
                };
                r.buttons.push_back(std::move(time_btn));
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"投影屏幕时", L"When duplicating your display"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = app_cfg.flyouts.notification_dnd_when_duplicating;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.flyouts.notification_dnd_when_duplicating = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"全屏应用时", L"When using full-screen apps"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = app_cfg.flyouts.notification_dnd_when_fullscreen;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.flyouts.notification_dnd_when_fullscreen = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(
                    L"Windows 功能更新后的第一小时",
                    L"First hour after a Windows feature update"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = app_cfg.flyouts.notification_dnd_after_feature_update;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.flyouts.notification_dnd_after_feature_update = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
        }

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"任务栏未读标记", L"Taskbar unread indicator"));
            r.subtitle = std::wstring(TrZhEn(
                L"有未读通知时在任务栏角落显示圆点",
                L"Show a corner dot on the taskbar for unread notifications"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = app_cfg.flyouts.notification_show_unread_indicator;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.flyouts.notification_show_unread_indicator = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        {
            const uint32_t cur_ms = std::clamp(app_cfg.flyouts.notification_timeout_ms, 1500u, 30000u);
            const uint32_t cur_sec = (cur_ms + 500u) / 1000u;
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"通知弹窗时长", L"Notification duration"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            if (cur_ms == 5000u) {
                combo.label = std::wstring(TrZhEn(L"5 秒 (默认)", L"5 s (Default)"));
            } else {
                combo.label = std::format(L"{} {}", cur_sec, TrZhEn(L"秒", L"s"));
            }
            combo.dropdown_chevron = true;
            combo.min_width_dip = 112.0f;
            combo.on_click = [this, cur_ms](const RectI& anchor_px) {
                ShowNotificationTimeoutDropdownMenu(cur_ms, anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        {
            SettingRow r{};
            r.kind = RowKind::TagChips;
            r.title = std::wstring(TrZhEn(L"已屏蔽应用", L"Blocked apps"));
            r.subtitle = std::wstring(TrZhEn(
                L"暂无已屏蔽应用，可在通知卡片右上角屏蔽",
                L"None (block an app from the top-right of its notification)"));
            r.height_dip = kCardRowTallHeightDip;
            for (const auto& muted_utf8 : app_cfg.flyouts.notification_muted_apps) {
                if (muted_utf8.empty()) {
                    continue;
                }
                InlineActionBtn chip{};
                chip.label = os::FileSystemUtils::Utf8ToWide(muted_utf8);
                chip.icon = core::FluentIconGlyph::Cancel;
                chip.on_click = [this, muted_utf8](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    auto& list = cfg.flyouts.notification_muted_apps;
                    list.erase(
                        std::remove(list.begin(), list.end(), muted_utf8),
                        list.end());
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                r.buttons.push_back(std::move(chip));
            }
            rows_.push_back(std::move(r));
        }
    }

    // Group 4: Context Menu Extensions (Autoruns-style non-destructive manager)
    {
        std::vector<InlineActionBtn> ext_hdr_btns;
        if (app_cfg.file_manager.enable_third_party_context_menu &&
            !app_cfg.file_manager.blocked_context_menu_clsids.empty()) {
            InlineActionBtn enable_all_btn{};
            enable_all_btn.label = std::wstring(TrZhEn(L"全部启用", L"Enable all"));
            enable_all_btn.on_click = [this](const RectI&) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.file_manager.blocked_context_menu_clsids.clear();
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            ext_hdr_btns.push_back(std::move(enable_all_btn));
        }
        {
            InlineActionBtn rescan_btn{};
            rescan_btn.label = std::wstring(TrZhEn(L"重新扫描", L"Rescan"));
            rescan_btn.icon = core::FluentIconGlyph::Refresh;
            rescan_btn.on_click = [this](const RectI&) {
                shell_view::ShellContextExtensionManager::Instance().RefreshCatalog();
                RebuildRows();
            };
            ext_hdr_btns.push_back(std::move(rescan_btn));
        }
        AddSectionHeader(
            std::wstring(TrZhEn(L"右键菜单", L"Context menu")),
            std::move(ext_hdr_btns));

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.row_clickable = true;
            r.row_expanded = context_menu_ext_expanded_;
            r.on_row_click = [this]() {
                context_menu_ext_expanded_ = !context_menu_ext_expanded_;
                RebuildRows();
            };
            r.title = std::wstring(TrZhEn(L"启用第三方右键扩展", L"Enable third-party context menu items"));
            r.subtitle = std::wstring(TrZhEn(
                L"显示其他软件注册的右键菜单项（如压缩、终端、编辑器等）",
                L"Show context menu items registered by third-party apps"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = app_cfg.file_manager.enable_third_party_context_menu;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.file_manager.enable_third_party_context_menu = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (context_menu_ext_expanded_) {
            const auto extensions =
                shell_view::ShellContextExtensionManager::Instance().GetCatalogSnapshot(false);
            if (extensions.empty()) {
                SettingRow r{};
                r.kind = RowKind::EmptyHint;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(
                    L"未检测到第三方右键扩展",
                    L"No third-party context menu extensions detected"));
                r.height_dip = kCardRowHeightDip;
                rows_.push_back(std::move(r));
            } else {
                for (const auto& ext : extensions) {
                    SettingRow r{};
                    r.kind = RowKind::Toggle;
                    r.is_child_row = true;
                    r.title = ext.display_name;
                    r.subtitle = ext.source_detail;
                    r.height_dip = kCardRowTallHeightDip;
                    r.toggle_on = !shell_view::ShellContextExtensionManager::IsExtensionBlocked(
                        app_cfg.file_manager.blocked_context_menu_clsids, ext.id);
                    r.on_toggle = [this, ext_id = ext.id](bool on) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        shell_view::ShellContextExtensionManager::SetExtensionBlocked(
                            cfg.file_manager.blocked_context_menu_clsids, ext_id, !on);
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                        RebuildRows();
                    };
                    rows_.push_back(std::move(r));
                }
            }
        }
    }
}

std::wstring SettingsDialogWindow::SettingsRootWidget::FormatClockDateFormatLabel(std::string_view fmt_key, bool pad_zero) const {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    const unsigned yy = static_cast<unsigned>(st.wYear % 100u);
    if (fmt_key == "yyyy-MM-dd") {
        return pad_zero
            ? std::format(L"{:04}-{:02}-{:02}", st.wYear, st.wMonth, st.wDay)
            : std::format(L"{:04}-{}-{}", st.wYear, st.wMonth, st.wDay);
    }
    if (fmt_key == "yyyy.MM.dd") {
        return pad_zero
            ? std::format(L"{:04}.{:02}.{:02}", st.wYear, st.wMonth, st.wDay)
            : std::format(L"{:04}.{}.{}", st.wYear, st.wMonth, st.wDay);
    }
    if (fmt_key == "yy/MM/dd") {
        return pad_zero
            ? std::format(L"{:02}/{:02}/{:02}", yy, st.wMonth, st.wDay)
            : std::format(L"{:02}/{}/{}", yy, st.wMonth, st.wDay);
    }
    if (fmt_key == "MM/dd/yyyy") {
        return pad_zero
            ? std::format(L"{:02}/{:02}/{:04}", st.wMonth, st.wDay, st.wYear)
            : std::format(L"{}/{}/{:04}", st.wMonth, st.wDay, st.wYear);
    }
    if (fmt_key == "MM/dd") {
        return pad_zero
            ? std::format(L"{:02}/{:02}", st.wMonth, st.wDay)
            : std::format(L"{}/{}", st.wMonth, st.wDay);
    }
    if (fmt_key == "MM/dd_weekday") {
        static constexpr std::array<std::wstring_view, 7> kShortWeekdaysZh = {
            L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"
        };
        static constexpr std::array<std::wstring_view, 7> kShortWeekdaysEn = {
            L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"
        };
        const size_t wday_idx = (st.wDayOfWeek < 7) ? st.wDayOfWeek : 0;
        const std::wstring md = pad_zero
            ? std::format(L"{:02}/{:02}", st.wMonth, st.wDay)
            : std::format(L"{}/{}", st.wMonth, st.wDay);
        const Language lang = I18n::GetLanguage();
        if (lang == Language::EnUS) {
            return std::format(L"{} {}", md, kShortWeekdaysEn[wday_idx]);
        }
        std::wstring text = std::format(L"{} {}", md, kShortWeekdaysZh[wday_idx]);
        return (lang == Language::ZhTW) ? I18n::ToTraditionalUiString(std::move(text)) : text;
    }
    return pad_zero
        ? std::format(L"{:04}/{:02}/{:02}", st.wYear, st.wMonth, st.wDay)
        : std::format(L"{:04}/{}/{}", st.wYear, st.wMonth, st.wDay);
}

void SettingsDialogWindow::SettingsRootWidget::ShowClockDateFormatDropdownMenu(
    const std::string& current_fmt,
    bool pad_zero,
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<const char*, 7> kFormats = {
        "yyyy/MM/dd",
        "yyyy-MM-dd",
        "yyyy.MM.dd",
        "yy/MM/dd",
        "MM/dd/yyyy",
        "MM/dd",
        "MM/dd_weekday",
    };
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kFormats.size());
    auto alive = owner_->alive_token_;
    for (const char* fmt_cstr : kFormats) {
        std::string fmt_key(fmt_cstr);
        ui::PopupMenuItem item{};
        item.label = FormatClockDateFormatLabel(fmt_key, pad_zero);
        item.is_checked = (fmt_key == current_fmt);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, fmt_key]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.taskbar.clock_date_format = fmt_key;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            RebuildRows();
        };
        items.push_back(std::move(item));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.left, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::SettingsRootWidget::ShowNotificationTimeoutDropdownMenu(
    uint32_t current_ms,
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<uint32_t, 6> kPresetsMs = {
        3000u, 5000u, 7000u, 10000u, 15000u, 30000u,
    };
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kPresetsMs.size());
    auto alive = owner_->alive_token_;
    for (const uint32_t ms : kPresetsMs) {
        const uint32_t sec = ms / 1000u;
        ui::PopupMenuItem item{};
        item.label = (ms == 5000u)
            ? std::wstring(TrZhEn(L"5 秒 (默认)", L"5 s (Default)"))
            : std::format(L"{} {}", sec, TrZhEn(L"秒", L"s"));
        item.is_checked = (current_ms == ms);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, ms]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.flyouts.notification_timeout_ms = ms;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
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

} // namespace liteshell::modules
