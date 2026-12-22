#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildPersonalizationTab(
    const core::AppConfig& app_cfg,
    const core::ThemeConfig& theme_cfg) {
    // Group 1: Theme & appearance
    AddSectionHeader(std::wstring(TrZhEn(L"外观与主题", L"Theme & appearance")));

    // 1. Color Mode (Light / Dark)
    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"颜色模式", L"Color mode"));
        r.height_dip = kCardRowCompactHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"浅色", L"Light")),
            std::wstring(TrZhEn(L"深色", L"Dark")),
        };
        bool is_dark_now = true;
        if (owner_ && owner_->ctx_.themeManager != nullptr) {
            is_dark_now = owner_->ctx_.themeManager->GetResolvedTheme().is_dark_mode;
        } else {
            const auto mode_enum = theme_cfg.mode.GetColorModeEnum();
            is_dark_now = (mode_enum == core::ThemeColorMode::Light)
                ? false
                : ((mode_enum == core::ThemeColorMode::Dark)
                       ? true
                       : SettingsDialogWindow::QuerySystemAppsDarkMode());
        }
        r.active_segment = is_dark_now ? 1 : 0;
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            const bool want_dark = (idx == 1);
            (void)SettingsDialogWindow::SetSystemAppsAndShellDarkMode(want_dark);
            auto th = owner_->ctx_.configCenter->GetThemeConfig();
            if (th.mode.color_mode != "system") {
                th.mode.color_mode = "system";
                (void)owner_->ctx_.configCenter->SaveThemeConfig(th, true);
            }
            if (owner_->ctx_.themeManager != nullptr) {
                (void)owner_->ctx_.themeManager->RefreshTheme(true);
            }
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (owner_) {
        owner_->last_known_power_saver_active_ =
            os::PowerAndSession::IsEffectivePowerSaverActive();
    }

    // 2. Window Material (Frosted glass / Win11)
    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"窗口材质", L"Window material"));
        r.height_dip = kCardRowCompactHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"毛玻璃", L"Frosted")),
            std::wstring(TrZhEn(L"Win11", L"Win11")),
        };
        r.active_segment =
            (theme_cfg.materials.GetStyleEnum() == core::ShellMaterialStyle::Win11) ? 1 : 0;
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto th = owner_->ctx_.configCenter->GetThemeConfig();
            th.materials.style = (idx == 1) ? "win11" : "blur";
            (void)owner_->ctx_.configCenter->SaveThemeConfig(th, true);
        };
        rows_.push_back(std::move(r));
    }

    // 3. Transparency Effects
    {
        const bool suppressed_by_power_saver =
            core::ThemeManager::QuerySystemTransparencyEnabled() &&
            core::ThemeManager::IsPowerSaverTransparencySuppressed();
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"透明效果", L"Transparency effects"));
        if (suppressed_by_power_saver) {
            r.subtitle = std::wstring(TrZhEn(
                L"已由节电模式临时关闭",
                L"Temporarily off in Energy Saver"));
        }
        r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
        r.toggle_on = core::ThemeManager::QueryEffectiveTransparencyEnabled();
        r.on_toggle = [this](bool on) {
            const bool saver_active = os::PowerAndSession::IsEffectivePowerSaverActive();
            if (saver_active) {
                if (on) {
                    const bool sys_pref_already_on =
                        core::ThemeManager::QuerySystemTransparencyEnabled();
                    core::ThemeManager::SetPowerSaverTransparencyOverride(
                        true,
                        /*mutated_registry=*/!sys_pref_already_on);
                    if (!sys_pref_already_on) {
                        (void)SettingsDialogWindow::SetSystemTransparencyEnabled(true);
                    } else {
                        (void)core::ThemeManager::PublishSystemTransparencyPolicy(
                            core::ThemeManager::QueryEffectiveTransparencyEnabled(),
                            /*force_update=*/true);
                    }
                } else {
                    const bool had_mutated_reg =
                        core::ThemeManager::DidPowerSaverTransparencyOverrideMutateRegistry();
                    core::ThemeManager::SetPowerSaverTransparencyOverride(false);
                    if (had_mutated_reg) {
                        (void)SettingsDialogWindow::SetSystemTransparencyEnabled(false);
                    } else {
                        (void)core::ThemeManager::PublishSystemTransparencyPolicy(
                            core::ThemeManager::QueryEffectiveTransparencyEnabled(),
                            /*force_update=*/true);
                    }
                }
            } else {
                core::ThemeManager::SetPowerSaverTransparencyOverride(false);
                (void)SettingsDialogWindow::SetSystemTransparencyEnabled(on);
            }
            if (owner_ && owner_->ctx_.themeManager) {
                (void)owner_->ctx_.themeManager->RefreshTheme(true);
            }
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    // 4. Animation Effects
    {
        const bool rdp_active = os::PowerAndSession::IsRemoteDesktopSession();
        const bool sys_anim_pref = os::PowerAndSession::QuerySystemUiAnimationsPreference();
        const bool suppressed_by_power_saver =
            !rdp_active &&
            sys_anim_pref &&
            os::PowerAndSession::IsPowerSaverAnimationsSuppressed();
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"动画效果", L"Animation effects"));
        if (rdp_active) {
            r.subtitle = std::wstring(TrZhEn(
                L"远程桌面会话中已临时关闭",
                L"Temporarily off in Remote Desktop"));
        } else if (suppressed_by_power_saver) {
            r.subtitle = std::wstring(TrZhEn(
                L"已由节电模式临时关闭",
                L"Temporarily off in Energy Saver"));
        } else {
            r.subtitle = std::wstring(TrZhEn(
                L"控制平滑滚动与界面过渡动画",
                L"Smooth scrolling and UI transition animations"));
        }
        r.height_dip = kCardRowTallHeightDip;
        r.enabled = !rdp_active;
        r.toggle_on = os::PowerAndSession::AreSystemUiAnimationsEnabled();
        r.on_toggle = [this](bool on) {
            if (os::PowerAndSession::IsRemoteDesktopSession()) {
                RebuildRows();
                return;
            }
            const bool saver_active = os::PowerAndSession::IsEffectivePowerSaverActive();
            if (saver_active) {
                if (on) {
                    const bool sys_pref_already_on =
                        os::PowerAndSession::QuerySystemUiAnimationsPreference();
                    os::PowerAndSession::SetPowerSaverAnimationsOverride(
                        true,
                        /*mutated_system_pref=*/!sys_pref_already_on);
                    if (!sys_pref_already_on) {
                        (void)os::PowerAndSession::SetSystemUiAnimationsPreference(true);
                    }
                } else {
                    const bool had_mutated_pref =
                        os::PowerAndSession::DidPowerSaverAnimationsOverrideMutateSystemPref();
                    os::PowerAndSession::SetPowerSaverAnimationsOverride(false);
                    if (had_mutated_pref) {
                        (void)os::PowerAndSession::SetSystemUiAnimationsPreference(false);
                    }
                }
            } else {
                os::PowerAndSession::SetPowerSaverAnimationsOverride(false);
                (void)os::PowerAndSession::SetSystemUiAnimationsPreference(on);
            }
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    // 5. Accent Color (sleek color preview pill + in-app Fluent Color Picker modal)
    {
        const ColorRgba active_accent = (owner_ && owner_->ctx_.themeManager != nullptr)
            ? owner_->ctx_.themeManager->GetResolvedTheme().accent_base
            : theme_cfg.mode.custom_accent_color;

        SettingRow r{};
        r.kind = RowKind::ColorButton;
        r.title = std::wstring(TrZhEn(L"主题色", L"Accent color"));
        r.height_dip = kCardRowCompactHeightDip;

        InlineActionBtn color_btn{};
        color_btn.label = FormatColorHexW(active_accent);
        color_btn.has_color_preview = true;
        color_btn.preview_color = active_accent;
        color_btn.on_click = [this, active_accent](const RectI&) {
            OpenColorPickerModal(ColorPickerTarget::AccentColor, active_accent);
        };
        r.buttons.push_back(std::move(color_btn));
        rows_.push_back(std::move(r));
    }

    // 6. Accent on title bars & borders
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(
            L"标题栏与窗口边框着色",
            L"Accent on title bars & borders"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = core::ThemeManager::QuerySystemColorPrevalence();
        r.on_toggle = [this](bool next) {
            (void)core::ThemeManager::ApplySystemColorPrevalence(next);
            if (owner_ && owner_->ctx_.themeManager) {
                (void)owner_->ctx_.themeManager->RefreshTheme(true);
            }
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    // 7. Desktop icons (collapsible disclosure merged into Theme & appearance)
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(L"桌面图标", L"Desktop icons"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = desktop_icons_expanded_;
        r.on_toggle = [this](bool next_val) {
            desktop_icons_expanded_ = next_val;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (desktop_icons_expanded_) {
        auto add_desktop_icon_toggle = [&](std::wstring label, bool current_val, auto mutator) {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.is_child_row = true;
            r.title = std::move(label);
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = current_val;
            r.on_toggle = [this, mutator](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                mutator(cfg.desktop, on);
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        };

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopThisPc)),
            app_cfg.desktop.show_this_pc,
            [](core::DesktopConfig& d, bool v) { d.show_this_pc = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopRecycleBin)),
            app_cfg.desktop.show_recycle_bin,
            [](core::DesktopConfig& d, bool v) { d.show_recycle_bin = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopControlPanel)),
            app_cfg.desktop.show_control_panel,
            [](core::DesktopConfig& d, bool v) { d.show_control_panel = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopUserFolder)),
            app_cfg.desktop.show_user_folder,
            [](core::DesktopConfig& d, bool v) { d.show_user_folder = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopNetwork)),
            app_cfg.desktop.show_network,
            [](core::DesktopConfig& d, bool v) { d.show_network = v; });

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.is_child_row = true;
            r.title = std::wstring(TrZhEn(L"快捷方式角标", L"Shortcut arrow overlay"));
            r.subtitle = std::wstring(TrZhEn(
                L"显示桌面快捷方式左下角的小箭头",
                L"Show the small arrow badge on desktop shortcuts"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = theme_cfg.wallpaper.show_shortcut_arrow;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto th = owner_->ctx_.configCenter->GetThemeConfig();
                th.wallpaper.show_shortcut_arrow = on;
                (void)owner_->ctx_.configCenter->SaveThemeConfig(th, true);
            };
            rows_.push_back(std::move(r));
        }
    }

    // Group 2: Desktop background
    AddSectionHeader(std::wstring(TrZhEn(L"桌面背景", L"Desktop background")));

    const core::MonitorOrientationAspect mon_orient =
        core::QueryMonitorOrientationAspect(owner_ ? owner_->active_monitor_ : nullptr);
    const bool mon_is_portrait = mon_orient.is_portrait;

    const core::WallpaperMode wp_mode = theme_cfg.wallpaper.GetModeEnum();
    const core::WallpaperFitMode cur_fit = theme_cfg.wallpaper.GetFitModeEnum();
    std::wstring effective_landscape = theme_cfg.wallpaper.wallpaper_landscape;
    if (effective_landscape.empty() && owner_ && owner_->ctx_.themeManager != nullptr) {
        effective_landscape = owner_->ctx_.themeManager->GetResolvedTheme().landscape_wallpaper_path;
    }
    const bool has_portrait_wp = !theme_cfg.wallpaper.wallpaper_portrait.empty();
    const bool edit_wp_portrait_primary = (mon_is_portrait && has_portrait_wp);
    const std::wstring& active_primary_wp =
        edit_wp_portrait_primary ? theme_cfg.wallpaper.wallpaper_portrait : effective_landscape;

    if (owner_) {
        owner_->EnsurePersonalizationWallpapersLoaded(false);
    }

    // Visual live desktop preview card (current monitor orientation first + paired orientation + primary action)
    {
        SettingRow r{};
        r.kind = RowKind::WallpaperPreview;
        r.height_dip = 148.0f;
        r.wallpaper_preview_is_solid = (wp_mode == core::WallpaperMode::Solid);
        r.wallpaper_preview_has_portrait = (wp_mode == core::WallpaperMode::Image && has_portrait_wp);
        r.wallpaper_preview_solid_color = theme_cfg.wallpaper.fallback_solid_color;

        if (wp_mode == core::WallpaperMode::Image) {
            InlineActionBtn browse_btn{};
            browse_btn.label = std::wstring(TrZhEn(L"浏览图片", L"Browse photos"));
            browse_btn.icon = core::FluentIconGlyph::FolderOpen;
            browse_btn.on_click = [this, edit_wp_portrait_primary](const RectI&) {
                if (owner_) owner_->BrowseWallpaperPath(edit_wp_portrait_primary);
            };
            r.buttons.push_back(std::move(browse_btn));
        } else {
            const ColorRgba active_solid = theme_cfg.wallpaper.fallback_solid_color;
            InlineActionBtn color_btn{};
            color_btn.label = FormatColorHexW(active_solid);
            color_btn.has_color_preview = true;
            color_btn.preview_color = active_solid;
            color_btn.on_click = [this, active_solid](const RectI&) {
                OpenColorPickerModal(ColorPickerTarget::SolidWallpaper, active_solid);
            };
            r.buttons.push_back(std::move(color_btn));
        }
        rows_.push_back(std::move(r));
    }

    // Recent images thumbnail strip (matches current monitor orientation; uses portrait history when editing portrait)
    if (wp_mode == core::WallpaperMode::Image && owner_ && !owner_->pers_wp_recent_.empty()) {
        SettingRow r{};
        r.kind = RowKind::WallpaperGallery;
        r.gallery_targets_portrait = edit_wp_portrait_primary;
        r.title = std::wstring(TrZhEn(L"最近使用的图像", L"Recent images"));
        r.height_dip = 98.0f;
        r.gallery_tiles.reserve(owner_->pers_wp_recent_.size());
        for (size_t idx = 0; idx < owner_->pers_wp_recent_.size(); ++idx) {
            WallpaperGalleryTile tile{};
            tile.path = owner_->pers_wp_recent_[idx].path;
            tile.recent_index = idx;
            tile.is_active = (!active_primary_wp.empty() &&
                ::_wcsicmp(tile.path.c_str(), active_primary_wp.c_str()) == 0);
            r.gallery_tiles.push_back(std::move(tile));
        }
        rows_.push_back(std::move(r));
    }

    // Background Type (Image / Solid — always preserves OS wallpaper path!)
    {
        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"背景类型", L"Background type"));
        r.height_dip = kCardRowCompactHeightDip;
        r.segments = {
            std::wstring(TrZhEn(L"图片", L"Picture")),
            std::wstring(TrZhEn(L"纯色", L"Solid color")),
        };
        r.active_segment = (wp_mode == core::WallpaperMode::Solid) ? 1 : 0;
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto updated = owner_->ctx_.configCenter->GetThemeConfig();
            if (idx == 1) {
                if (updated.wallpaper.wallpaper_landscape.empty()) {
                    const std::wstring sys_wp = core::ThemeManager::QuerySystemDesktopWallpaperPath();
                    if (!sys_wp.empty()) {
                        updated.wallpaper.wallpaper_landscape = sys_wp;
                    }
                }
                updated.wallpaper.mode = "solid";
                (void)owner_->ctx_.configCenter->SaveThemeConfig(updated, true);
                (void)core::ThemeManager::ApplySystemSolidColorWallpaper(
                    updated.wallpaper.fallback_solid_color);
            } else {
                updated.wallpaper.mode = "image";
                (void)core::ThemeManager::ApplySystemWallpaperFitStyle(
                    updated.wallpaper.GetFitModeEnum());
                if (!updated.wallpaper.wallpaper_landscape.empty()) {
                    SettingsDialogWindow::SetSystemDesktopWallpaper(
                        updated.wallpaper.wallpaper_landscape);
                }
                (void)owner_->ctx_.configCenter->SaveThemeConfig(updated, true);
            }
            if (owner_->ctx_.themeManager) {
                (void)owner_->ctx_.themeManager->RefreshTheme(false);
            }
            owner_->EnsurePersonalizationWallpapersLoaded(false);
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (wp_mode == core::WallpaperMode::Image) {
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            if (mon_is_portrait) {
                r.title = std::wstring(TrZhEn(L"横屏壁纸", L"Landscape wallpaper"));
                if (!has_portrait_wp) {
                    r.subtitle = std::wstring(TrZhEn(
                        L"与当前竖屏共用同一张壁纸",
                        L"Shared with current portrait wallpaper"));
                }
                r.height_dip = has_portrait_wp ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                if (has_portrait_wp) {
                    InlineActionBtn clear_btn{};
                    clear_btn.label = std::wstring(TrZhEn(L"恢复跟随", L"Reset"));
                    clear_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->ClearPortraitWallpaperPath();
                    };
                    r.buttons.push_back(std::move(clear_btn));
                }

                InlineActionBtn browse_btn{};
                browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
                browse_btn.icon = core::FluentIconGlyph::FolderOpen;
                browse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseWallpaperPath(false, true);
                };
                r.buttons.push_back(std::move(browse_btn));
            } else {
                r.title = std::wstring(TrZhEn(L"竖屏壁纸", L"Portrait wallpaper"));
                if (!has_portrait_wp) {
                    r.subtitle = std::wstring(TrZhEn(
                        L"跟随横屏壁纸",
                        L"Follows landscape wallpaper"));
                }
                r.height_dip = has_portrait_wp ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                if (has_portrait_wp) {
                    InlineActionBtn clear_btn{};
                    clear_btn.label = std::wstring(TrZhEn(L"恢复跟随", L"Reset"));
                    clear_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->ClearPortraitWallpaperPath();
                    };
                    r.buttons.push_back(std::move(clear_btn));
                }

                InlineActionBtn browse_btn{};
                browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
                browse_btn.icon = core::FluentIconGlyph::FolderOpen;
                browse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseWallpaperPath(true);
                };
                r.buttons.push_back(std::move(browse_btn));
            }
            rows_.push_back(std::move(r));
        }

        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"填充方式", L"Wallpaper fit"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = std::wstring(FormatWallpaperFitLabel(cur_fit));
            combo.dropdown_chevron = true;
            combo.on_click = [this, cur_fit](const RectI& anchor_px) {
                ShowWallpaperFitDropdownMenu(cur_fit, anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }
    }

    // Group 2.5: Lock screen background & sign-in preferences
    {
        if (!owner_->lock_screen_loaded_) {
            owner_->RefreshLockScreenInfoAsync(false);
        }
        if (owner_) {
            owner_->EnsurePersonalizationLockScreenLoaded(false);
        }
        AddSectionHeader(std::wstring(TrZhEn(L"锁屏界面", L"Lock screen")));

        const bool has_portrait_lock = !theme_cfg.wallpaper.lockscreen_portrait.empty();
        const bool edit_lock_portrait_primary = (mon_is_portrait && has_portrait_lock);
        std::wstring effective_lock_landscape = theme_cfg.wallpaper.lockscreen_landscape;
        if (effective_lock_landscape.empty()) {
            effective_lock_landscape = owner_->lock_screen_info_.current_image_path;
        }
        const std::wstring& active_primary_lock = edit_lock_portrait_primary
            ? theme_cfg.wallpaper.lockscreen_portrait
            : effective_lock_landscape;

        // Visual lock screen preview card (current monitor orientation first + optional paired orientation)
        {
            SettingRow r{};
            r.kind = RowKind::WallpaperPreview;
            r.height_dip = 148.0f;
            r.wallpaper_preview_is_lock_screen = true;
            r.wallpaper_preview_has_portrait = has_portrait_lock;

            InlineActionBtn browse_btn{};
            browse_btn.label = owner_->lock_screen_busy_
                ? std::wstring(TrZhEn(L"正在应用...", L"Applying..."))
                : std::wstring(TrZhEn(L"浏览图片", L"Browse photos"));
            browse_btn.icon = core::FluentIconGlyph::FolderOpen;
            browse_btn.enabled = !owner_->lock_screen_busy_;
            browse_btn.on_click = [this, edit_lock_portrait_primary](const RectI&) {
                if (owner_) owner_->BrowseLockScreenWallpaper(edit_lock_portrait_primary);
            };
            r.buttons.push_back(std::move(browse_btn));
            rows_.push_back(std::move(r));
        }

        // Recent lock screen images thumbnail strip (orientation-aware + portrait history when editing portrait)
        if (owner_ && !owner_->pers_lock_recent_.empty()) {
            SettingRow r{};
            r.kind = RowKind::WallpaperGallery;
            r.gallery_is_lock_screen = true;
            r.gallery_targets_portrait = edit_lock_portrait_primary;
            r.title = std::wstring(TrZhEn(L"最近使用的图像", L"Recent images"));
            r.height_dip = 98.0f;
            r.gallery_tiles.reserve(owner_->pers_lock_recent_.size());
            for (size_t idx = 0; idx < owner_->pers_lock_recent_.size(); ++idx) {
                WallpaperGalleryTile tile{};
                tile.path = owner_->pers_lock_recent_[idx].path;
                tile.recent_index = idx;
                tile.is_active = (!active_primary_lock.empty() &&
                    ::_wcsicmp(tile.path.c_str(), active_primary_lock.c_str()) == 0);
                r.gallery_tiles.push_back(std::move(tile));
            }
            rows_.push_back(std::move(r));
        }

        // Paired-orientation lock screen action row (rotates OS lock screen automatically on orientation change)
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            if (mon_is_portrait) {
                r.title = std::wstring(TrZhEn(L"横屏锁屏", L"Landscape lock screen"));
                if (!has_portrait_lock) {
                    r.subtitle = std::wstring(TrZhEn(
                        L"与当前竖屏共用同一张锁屏",
                        L"Shared with current portrait lock screen"));
                }
                r.height_dip = has_portrait_lock ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                if (has_portrait_lock) {
                    InlineActionBtn clear_btn{};
                    clear_btn.label = std::wstring(TrZhEn(L"恢复跟随", L"Reset"));
                    clear_btn.enabled = !owner_->lock_screen_busy_;
                    clear_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->ClearPortraitLockScreenPath();
                    };
                    r.buttons.push_back(std::move(clear_btn));
                }

                InlineActionBtn browse_btn{};
                browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
                browse_btn.icon = core::FluentIconGlyph::FolderOpen;
                browse_btn.enabled = !owner_->lock_screen_busy_;
                browse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseLockScreenWallpaper(false, true);
                };
                r.buttons.push_back(std::move(browse_btn));
            } else {
                r.title = std::wstring(TrZhEn(L"竖屏锁屏", L"Portrait lock screen"));
                if (!has_portrait_lock) {
                    r.subtitle = std::wstring(TrZhEn(
                        L"跟随横屏锁屏",
                        L"Follows landscape lock screen"));
                }
                r.height_dip = has_portrait_lock ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                if (has_portrait_lock) {
                    InlineActionBtn clear_btn{};
                    clear_btn.label = std::wstring(TrZhEn(L"恢复跟随", L"Reset"));
                    clear_btn.enabled = !owner_->lock_screen_busy_;
                    clear_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->ClearPortraitLockScreenPath();
                    };
                    r.buttons.push_back(std::move(clear_btn));
                }

                InlineActionBtn browse_btn{};
                browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
                browse_btn.icon = core::FluentIconGlyph::FolderOpen;
                browse_btn.enabled = !owner_->lock_screen_busy_;
                browse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseLockScreenWallpaper(true);
                };
                r.buttons.push_back(std::move(browse_btn));
            }
            rows_.push_back(std::move(r));
        }

        // Show lock screen background picture on the sign-in (PIN) screen
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(
                L"在登录界面显示锁屏背景图片",
                L"Show lock screen background on sign-in screen"));
            r.height_dip = kCardRowCompactHeightDip;
            r.requires_elevation = true;
            r.enabled = !owner_->lock_screen_policy_busy_;
            r.toggle_on = owner_->lock_screen_info_.show_background_on_signin;
            r.on_toggle = [this](bool on) {
                if (owner_) owner_->ToggleLockScreenPolicyAsync(0, on);
            };
            rows_.push_back(std::move(r));
        }

        // Sign-in screen acrylic background blur
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(
                L"登录界面背景模糊",
                L"Sign-in screen background blur"));
            r.height_dip = kCardRowCompactHeightDip;
            r.requires_elevation = true;
            r.enabled = !owner_->lock_screen_policy_busy_ &&
                        owner_->lock_screen_info_.show_background_on_signin;
            r.toggle_on = owner_->lock_screen_info_.signin_background_blur;
            r.on_toggle = [this](bool on) {
                if (owner_) owner_->ToggleLockScreenPolicyAsync(1, on);
            };
            rows_.push_back(std::move(r));
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::ShowWallpaperFitDropdownMenu(core::WallpaperFitMode current_fit, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<core::WallpaperFitMode, 5> kFits = {
        core::WallpaperFitMode::Fill,
        core::WallpaperFitMode::Fit,
        core::WallpaperFitMode::Stretch,
        core::WallpaperFitMode::Tile,
        core::WallpaperFitMode::Center,
    };

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kFits.size());
    auto alive = owner_->alive_token_;
    for (core::WallpaperFitMode fit : kFits) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(FormatWallpaperFitLabel(fit));
        item.is_checked = (fit == current_fit);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, fit]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto updated = owner_->ctx_.configCenter->GetThemeConfig();
            updated.wallpaper.fit_mode = WallpaperFitModeToConfigString(fit);
            (void)core::ThemeManager::ApplySystemWallpaperFitStyle(fit);
            (void)owner_->ctx_.configCenter->SaveThemeConfig(updated, true);
            if (owner_->ctx_.themeManager) {
                (void)owner_->ctx_.themeManager->RefreshTheme(false);
            }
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

void SettingsDialogWindow::RefreshLockScreenInfoAsync(bool force) {
    constexpr auto kTtl = std::chrono::seconds(30);
    if (!force && lock_screen_loaded_ && IsSnapshotFresh(lock_screen_refreshed_at_, kTtl)) {
        return;
    }
    if (lock_screen_loading_ && !force) {
        return;
    }
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        RefreshLockScreenInfo();
        return;
    }
    used_winrt_apis_ = true;
    lock_screen_loading_ = true;
    const uint64_t req_seq = ++lock_screen_query_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
        os::LockScreenWallpaperInfo info = os::QueryLockScreenWallpaperInfo();
        bus->PostCallbackToMainThread([this, weak_alive, req_seq, info = std::move(info)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                req_seq != lock_screen_query_seq_) {
                return;
            }
            const bool changed = !lock_screen_loaded_ ||
                lock_screen_info_.current_image_path != info.current_image_path ||
                lock_screen_info_.show_background_on_signin != info.show_background_on_signin ||
                lock_screen_info_.signin_background_blur != info.signin_background_blur ||
                lock_screen_info_.recent_paths != info.recent_paths;
            lock_screen_info_ = std::move(info);
            lock_screen_loaded_ = true;
            lock_screen_loading_ = false;
            lock_screen_refreshed_at_ = std::chrono::steady_clock::now();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Personalization) {
                EnsurePersonalizationLockScreenLoaded(changed);
                if (changed && root_widget_) {
                    root_widget_->RebuildRows();
                }
            }
        });
    });
}

void SettingsDialogWindow::ApplyColorPickerResult(ColorPickerTarget target, ColorRgba chosen) {
    if (ctx_.configCenter == nullptr) {
        return;
    }
    const ColorRgba opaque{
        std::clamp(chosen.r, 0.0f, 1.0f),
        std::clamp(chosen.g, 0.0f, 1.0f),
        std::clamp(chosen.b, 0.0f, 1.0f),
        1.0f};
    auto updated = ctx_.configCenter->GetThemeConfig();
    if (target == ColorPickerTarget::AccentColor) {
        (void)core::ThemeManager::ApplySystemAccentColor(opaque);
        updated.mode.use_system_accent = true;
        updated.mode.custom_accent_color = opaque;
        updated.mode.custom_accent_color_hex = FormatColorHex(opaque);
        (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    } else {
        if (updated.wallpaper.wallpaper_landscape.empty()) {
            const std::wstring sys_wp = core::ThemeManager::QuerySystemDesktopWallpaperPath();
            if (!sys_wp.empty()) {
                updated.wallpaper.wallpaper_landscape = sys_wp;
            }
        }
        updated.wallpaper.mode = "solid";
        updated.wallpaper.fallback_solid_color = opaque;
        updated.wallpaper.fallback_solid_color_hex = FormatColorHex(opaque);
        (void)ctx_.configCenter->SaveThemeConfig(updated, true);
        (void)core::ThemeManager::ApplySystemSolidColorWallpaper(opaque);
    }
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(false);
    }
    if (active_tab_ == NavTab::Personalization) {
        EnsurePersonalizationWallpapersLoaded(false);
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

bool SettingsDialogWindow::QuerySystemAppsDarkMode() noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            kPersonalizeRegSubKey,
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &val,
            &cb) == ERROR_SUCCESS) {
        return val == 0;
    }
    return core::ThemeManager::QuerySystemDarkMode();
}

bool SettingsDialogWindow::SetSystemAppsAndShellDarkMode(bool dark_mode) noexcept {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kPersonalizeRegSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return false;
    }

    const DWORD light_val = dark_mode ? 0u : 1u;
    (void)::RegSetValueExW(
        hkey,
        L"AppsUseLightTheme",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&light_val),
        sizeof(light_val));
    (void)::RegSetValueExW(
        hkey,
        L"SystemUsesLightTheme",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&light_val),
        sizeof(light_val));
    ::RegCloseKey(hkey);

    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    return true;
}

bool SettingsDialogWindow::SetSystemTransparencyEnabled(bool enabled) noexcept {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kPersonalizeRegSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return false;
    }

    const DWORD trans_val = enabled ? 1u : 0u;
    (void)::RegSetValueExW(
        hkey,
        L"EnableTransparency",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&trans_val),
        sizeof(trans_val));
    ::RegCloseKey(hkey);

    (void)core::ThemeManager::PublishSystemTransparencyPolicy(
        core::ThemeManager::QueryEffectiveTransparencyEnabled());
    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    return true;
}

void SettingsDialogWindow::SetSystemDesktopWallpaper(std::wstring_view wallpaper_path) noexcept {
    const std::wstring path_str(wallpaper_path);
    // Update both live win32k desktop wallpaper state and HKCU\Control Panel\Desktop\Wallpaper
    // without SPIF_SENDWININICHANGE (avoids synchronous SendMessageTimeout stalls on hung 3rd-party windows).
    (void)::SystemParametersInfoW(
        SPI_SETDESKWALLPAPER,
        0,
        const_cast<wchar_t*>(path_str.c_str()),
        SPIF_UPDATEINIFILE);
    core::ThemeManager::RecordSystemWallpaperHistory(wallpaper_path);
}

void SettingsDialogWindow::ApplyLandscapeWallpaperPath(
    const std::wstring& path,
    bool separate_from_portrait) {
    if (ctx_.configCenter == nullptr || path.empty()) {
        return;
    }
    auto updated = ctx_.configCenter->GetThemeConfig();
    std::wstring prev_landscape = updated.wallpaper.wallpaper_landscape;
    if (prev_landscape.empty()) {
        prev_landscape = core::ThemeManager::QuerySystemDesktopWallpaperPath();
    }
    bool moved_prev_to_portrait = false;
    if (separate_from_portrait && updated.wallpaper.wallpaper_portrait.empty() &&
        !prev_landscape.empty() && ::_wcsicmp(prev_landscape.c_str(), path.c_str()) != 0) {
        // Move the currently displayed portrait wallpaper to portrait ownership and remove it
        // from Windows' landscape BackgroundHistoryPath0..4 so it never leaks into landscape history.
        updated.wallpaper.wallpaper_portrait = prev_landscape;
        RecordPortraitHistoryEntry(updated.wallpaper.wallpaper_portrait_history, prev_landscape);
        core::ThemeManager::RemoveSystemWallpaperHistory(prev_landscape);
        moved_prev_to_portrait = true;
    }
    updated.wallpaper.mode = "image";
    updated.wallpaper.wallpaper_landscape = path;
    (void)core::ThemeManager::ApplySystemWallpaperFitStyle(updated.wallpaper.GetFitModeEnum());
    if (!moved_prev_to_portrait &&
        !prev_landscape.empty() && ::_wcsicmp(prev_landscape.c_str(), path.c_str()) != 0) {
        core::ThemeManager::RecordSystemWallpaperHistory(prev_landscape);
    }
    SetSystemDesktopWallpaper(path);
    (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(false);
    }
    EnsurePersonalizationWallpapersLoaded(true);
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::ApplyPortraitWallpaperPath(const std::wstring& path) {
    if (ctx_.configCenter == nullptr || path.empty()) {
        return;
    }
    auto updated = ctx_.configCenter->GetThemeConfig();
    const std::wstring prev_portrait = updated.wallpaper.wallpaper_portrait;
    updated.wallpaper.mode = "image";
    updated.wallpaper.wallpaper_portrait = path;
    if (!prev_portrait.empty() && ::_wcsicmp(prev_portrait.c_str(), path.c_str()) != 0) {
        RecordPortraitHistoryEntry(updated.wallpaper.wallpaper_portrait_history, prev_portrait);
    }
    RecordPortraitHistoryEntry(updated.wallpaper.wallpaper_portrait_history, path);
    (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(false);
    }
    EnsurePersonalizationWallpapersLoaded(true);
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::ClearPortraitWallpaperPath() {
    if (ctx_.configCenter == nullptr) {
        return;
    }
    auto updated = ctx_.configCenter->GetThemeConfig();
    if (updated.wallpaper.wallpaper_portrait.empty()) {
        return;
    }
    const std::wstring prev_portrait = updated.wallpaper.wallpaper_portrait;
    RecordPortraitHistoryEntry(updated.wallpaper.wallpaper_portrait_history, prev_portrait);
    const bool mon_is_portrait = core::QueryMonitorOrientationAspect(active_monitor_).is_portrait;
    if (mon_is_portrait) {
        // In portrait mode, "Landscape wallpaper -> Reset" makes landscape follow the active portrait wallpaper.
        const std::wstring prev_landscape = updated.wallpaper.wallpaper_landscape;
        updated.wallpaper.wallpaper_landscape = prev_portrait;
        updated.wallpaper.wallpaper_portrait.clear();
        if (!prev_landscape.empty() && ::_wcsicmp(prev_landscape.c_str(), prev_portrait.c_str()) != 0) {
            core::ThemeManager::RecordSystemWallpaperHistory(prev_landscape);
        }
        SetSystemDesktopWallpaper(prev_portrait);
    } else {
        updated.wallpaper.wallpaper_portrait.clear();
    }
    (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(false);
    }
    EnsurePersonalizationWallpapersLoaded(true);
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::BrowseWallpaperPath(bool is_portrait, bool separate_from_portrait) {
    if (browse_modal_open_ || ctx_.configCenter == nullptr) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const bool mon_is_portrait = core::QueryMonitorOrientationAspect(active_monitor_).is_portrait;
    const auto cur_theme = ctx_.configCenter->GetThemeConfig();
    std::wstring init_path = is_portrait
        ? cur_theme.wallpaper.wallpaper_portrait
        : cur_theme.wallpaper.wallpaper_landscape;
    if (!is_portrait && init_path.empty() && ctx_.themeManager != nullptr) {
        init_path = ctx_.themeManager->GetResolvedTheme().landscape_wallpaper_path;
    }
    const std::wstring title(
        is_portrait
            ? TrZhEn(L"选择竖屏桌面壁纸", L"Select Portrait Wallpaper")
            : ((mon_is_portrait && !separate_from_portrait)
                ? TrZhEn(L"选择桌面壁纸", L"Select Desktop Wallpaper")
                : TrZhEn(L"选择横屏桌面壁纸", L"Select Landscape Wallpaper")));

    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), false, title, init_path);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    if (is_portrait) {
        ApplyPortraitWallpaperPath(*picked);
    } else {
        ApplyLandscapeWallpaperPath(*picked, separate_from_portrait);
    }
}

void SettingsDialogWindow::RefreshLockScreenInfo() {
    used_winrt_apis_ = true;
    lock_screen_info_ = os::QueryLockScreenWallpaperInfo();
    lock_screen_loaded_ = true;
    lock_screen_refreshed_at_ = std::chrono::steady_clock::now();
}

void SettingsDialogWindow::BrowseLockScreenWallpaper(bool is_portrait, bool separate_from_portrait) {
    if (browse_modal_open_ || lock_screen_busy_) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    std::wstring init_path = lock_screen_info_.current_image_path;
    if (ctx_.configCenter != nullptr) {
        const auto cur_theme = ctx_.configCenter->GetThemeConfig();
        if (is_portrait && !cur_theme.wallpaper.lockscreen_portrait.empty()) {
            init_path = cur_theme.wallpaper.lockscreen_portrait;
        } else if (!is_portrait && !cur_theme.wallpaper.lockscreen_landscape.empty()) {
            init_path = cur_theme.wallpaper.lockscreen_landscape;
        }
    }

    const std::wstring title(
        is_portrait
            ? TrZhEn(L"选择竖屏锁屏壁纸", L"Select Portrait Lock Screen Image")
            : (separate_from_portrait
                ? TrZhEn(L"选择横屏锁屏壁纸", L"Select Landscape Lock Screen Image")
                : TrZhEn(L"选择锁屏壁纸", L"Select Lock Screen Image")));
    const auto picked = RunShellFileOrFolderDialog(
        GetHwnd(), false, title, init_path);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    ApplyLockScreenWallpaperPath(*picked, is_portrait, separate_from_portrait);
}

void SettingsDialogWindow::ApplyLockScreenWallpaperPath(
    const std::wstring& chosen_path,
    bool is_portrait,
    bool separate_from_portrait) {
    if (chosen_path.empty() || lock_screen_busy_) {
        return;
    }

    const bool mon_is_portrait = core::QueryMonitorOrientationAspect(active_monitor_).is_portrait;
    bool has_portrait_lock = is_portrait;

    if (ctx_.configCenter != nullptr) {
        auto updated = ctx_.configCenter->GetThemeConfig();
        if (is_portrait) {
            const std::wstring prev_portrait = updated.wallpaper.lockscreen_portrait;
            if (updated.wallpaper.lockscreen_landscape.empty() &&
                !lock_screen_info_.current_image_path.empty() &&
                ::_wcsicmp(lock_screen_info_.current_image_path.c_str(), chosen_path.c_str()) != 0) {
                updated.wallpaper.lockscreen_landscape = lock_screen_info_.current_image_path;
            }
            updated.wallpaper.lockscreen_portrait = chosen_path;
            if (!prev_portrait.empty() && ::_wcsicmp(prev_portrait.c_str(), chosen_path.c_str()) != 0) {
                RecordPortraitHistoryEntry(updated.wallpaper.lockscreen_portrait_history, prev_portrait);
            }
            RecordPortraitHistoryEntry(updated.wallpaper.lockscreen_portrait_history, chosen_path);
        } else {
            if (separate_from_portrait && updated.wallpaper.lockscreen_portrait.empty()) {
                const std::wstring prev_active = !updated.wallpaper.lockscreen_landscape.empty()
                    ? updated.wallpaper.lockscreen_landscape
                    : lock_screen_info_.current_image_path;
                if (!prev_active.empty() && ::_wcsicmp(prev_active.c_str(), chosen_path.c_str()) != 0) {
                    updated.wallpaper.lockscreen_portrait = prev_active;
                    RecordPortraitHistoryEntry(updated.wallpaper.lockscreen_portrait_history, prev_active);
                }
            }
            updated.wallpaper.lockscreen_landscape = chosen_path;
        }
        has_portrait_lock = !updated.wallpaper.lockscreen_portrait.empty();
        (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    }

    // Only apply immediately to Windows LockScreen when editing the currently active orientation.
    // Otherwise keep the active OS lock screen untouched; ShellHostApp swaps on WM_DISPLAYCHANGE.
    const bool apply_to_os_now =
        (is_portrait && mon_is_portrait) ||
        (!is_portrait && (!mon_is_portrait || !has_portrait_lock));

    if (!apply_to_os_now) {
        EnsurePersonalizationLockScreenLoaded(true);
        ShowToastInfo(std::wstring(TrZhEn(
            L"已保存，旋转屏幕时将自动切换",
            L"Saved; will switch automatically on rotation")));
        if (is_visible_ && root_widget_) {
            root_widget_->RebuildRows();
        }
        if (is_visible_ && surface_.IsValid()) {
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
        return;
    }

    lock_screen_busy_ = true;
    if (root_widget_) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, chosen_path]() {
            std::wstring err;
            const bool ok = os::SetLockScreenWallpaper(chosen_path, err);
            os::LockScreenWallpaperInfo next_info{};
            if (ok) {
                next_info = os::QueryLockScreenWallpaperInfo();
                if (next_info.current_image_path.empty()) {
                    next_info.current_image_path = chosen_path;
                }
            }
            bus->PostCallbackToMainThread([this, weak_alive, ok, chosen_path, next_info = std::move(next_info)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                lock_screen_busy_ = false;
                if (ok) {
                    lock_screen_info_ = std::move(next_info);
                    lock_screen_loaded_ = true;
                    EnsurePersonalizationLockScreenLoaded(true);
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"锁屏壁纸已更新", L"Lock screen image updated")));
                } else {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"锁屏壁纸设置失败，请确认图片格式有效",
                        L"Failed to update lock screen image")));
                }
                if (is_visible_ && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    } else {
        std::wstring err;
        const bool ok = os::SetLockScreenWallpaper(chosen_path, err);
        lock_screen_busy_ = false;
        if (ok) {
            RefreshLockScreenInfo();
            if (lock_screen_info_.current_image_path.empty()) {
                lock_screen_info_.current_image_path = chosen_path;
            }
            EnsurePersonalizationLockScreenLoaded(true);
            ShowToastInfo(std::wstring(TrZhEn(L"锁屏壁纸已更新", L"Lock screen image updated")));
        } else {
            ShowToastWarning(std::wstring(TrZhEn(
                L"锁屏壁纸设置失败", L"Failed to update lock screen image")));
        }
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    }
}

void SettingsDialogWindow::ClearPortraitLockScreenPath() {
    if (ctx_.configCenter == nullptr || lock_screen_busy_) {
        return;
    }
    auto updated = ctx_.configCenter->GetThemeConfig();
    if (updated.wallpaper.lockscreen_portrait.empty()) {
        return;
    }
    const std::wstring prev_portrait = updated.wallpaper.lockscreen_portrait;
    RecordPortraitHistoryEntry(updated.wallpaper.lockscreen_portrait_history, prev_portrait);
    const bool mon_is_portrait = core::QueryMonitorOrientationAspect(active_monitor_).is_portrait;
    if (mon_is_portrait) {
        // In portrait mode, "Landscape lock screen -> Reset" makes landscape follow the active portrait lock screen.
        updated.wallpaper.lockscreen_landscape = prev_portrait;
        updated.wallpaper.lockscreen_portrait.clear();
        (void)ctx_.configCenter->SaveThemeConfig(updated, true);

        const DWORD attrs = ::GetFileAttributesW(prev_portrait.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            ::_wcsicmp(lock_screen_info_.current_image_path.c_str(), prev_portrait.c_str()) != 0) {
            ApplyLockScreenWallpaperPath(prev_portrait, false, false);
            return;
        }
    } else {
        updated.wallpaper.lockscreen_portrait.clear();
        (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    }

    EnsurePersonalizationLockScreenLoaded(true);
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::ToggleLockScreenPolicyAsync(uint8_t policy_kind, bool enable) {
    if (lock_screen_policy_busy_) {
        return;
    }
    auto apply_policy = [policy_kind, enable](bool* cancelled) -> bool {
        switch (policy_kind) {
            case 0: return os::SetShowLockScreenBackgroundOnSignIn(enable, cancelled);
            case 1: return os::SetSignInBackgroundBlur(enable, cancelled);
            default: return false;
        }
    };

    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        bool cancelled = false;
        if (!apply_policy(&cancelled) && !cancelled) {
            ShowToastWarning(std::wstring(TrZhEn(
                L"锁屏登录设置更新失败",
                L"Failed to update lock screen sign-in setting")));
        }
        RefreshLockScreenInfo();
        if (root_widget_) root_widget_->RebuildRows();
        return;
    }

    lock_screen_policy_busy_ = true;
    if (root_widget_) root_widget_->RebuildRows();
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, apply_policy]() {
        bool cancelled = false;
        const bool ok = apply_policy(&cancelled);
        os::LockScreenWallpaperInfo next_info = os::QueryLockScreenWallpaperInfo();
        bus->PostCallbackToMainThread([this, weak_alive, ok, cancelled, next_info = std::move(next_info)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            lock_screen_policy_busy_ = false;
            lock_screen_info_ = std::move(next_info);
            lock_screen_loaded_ = true;
            if (!ok && !cancelled) {
                ShowToastWarning(std::wstring(TrZhEn(
                    L"锁屏登录设置更新失败",
                    L"Failed to update lock screen sign-in setting")));
            }
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Personalization && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::ReleasePersonalizationWallpaperPreviews(bool keep_cpu_pixels) noexcept {
    pers_wp_main_.bitmap.Reset();
    pers_wp_main_.bitmap_dc = nullptr;
    pers_wp_portrait_.bitmap.Reset();
    pers_wp_portrait_.bitmap_dc = nullptr;
    for (auto& entry : pers_wp_recent_) {
        entry.bitmap.Reset();
        entry.bitmap_dc = nullptr;
    }
    pers_lock_main_.bitmap.Reset();
    pers_lock_main_.bitmap_dc = nullptr;
    pers_lock_secondary_.bitmap.Reset();
    pers_lock_secondary_.bitmap_dc = nullptr;
    for (auto& entry : pers_lock_recent_) {
        entry.bitmap.Reset();
        entry.bitmap_dc = nullptr;
    }
    if (!keep_cpu_pixels) {
        ++pers_wp_seq_;
        pers_wp_main_waiting_shared_ = false;
        pers_wp_loading_ = false;
        pers_wp_state_key_.clear();
        pers_wp_main_ = {};
        pers_wp_main_.pixels.shrink_to_fit();
        pers_wp_portrait_ = {};
        pers_wp_portrait_.pixels.shrink_to_fit();
        pers_wp_recent_.clear();
        pers_wp_recent_.shrink_to_fit();

        ++pers_lock_seq_;
        pers_lock_loading_ = false;
        pers_lock_state_key_.clear();
        pers_lock_main_ = {};
        pers_lock_main_.pixels.shrink_to_fit();
        pers_lock_secondary_ = {};
        pers_lock_secondary_.pixels.shrink_to_fit();
        pers_lock_recent_.clear();
        pers_lock_recent_.shrink_to_fit();
    }
}

void SettingsDialogWindow::EnsurePersonalizationWallpapersLoaded(bool force_refresh_history) {
    core::WallpaperMode wp_mode = core::WallpaperMode::Image;
    core::WallpaperFitMode fit_mode = core::WallpaperFitMode::Fill;
    ColorRgba fallback_col = ColorRgba::FromHex("#1E1E2E");
    std::wstring landscape_path;
    std::wstring portrait_path;
    std::vector<std::wstring> portrait_history;

    if (ctx_.configCenter != nullptr) {
        const auto theme_cfg = ctx_.configCenter->GetThemeConfig();
        wp_mode = theme_cfg.wallpaper.GetModeEnum();
        fit_mode = theme_cfg.wallpaper.GetFitModeEnum();
        fallback_col = theme_cfg.wallpaper.fallback_solid_color;
        landscape_path = theme_cfg.wallpaper.wallpaper_landscape;
        portrait_path = theme_cfg.wallpaper.wallpaper_portrait;
        portrait_history = theme_cfg.wallpaper.wallpaper_portrait_history;
    }
    if (landscape_path.empty() && ctx_.themeManager != nullptr) {
        landscape_path = ctx_.themeManager->GetResolvedTheme().landscape_wallpaper_path;
    }
    if (landscape_path.empty()) {
        landscape_path = core::ThemeManager::QuerySystemDesktopWallpaperPath();
    }

    if (wp_mode == core::WallpaperMode::Solid) {
        if (pers_wp_state_key_ != L"solid") {
            ++pers_wp_seq_;
            pers_wp_main_waiting_shared_ = false;
            pers_wp_loading_ = false;
            pers_wp_main_ = {};
            pers_wp_main_.pixels.shrink_to_fit();
            pers_wp_portrait_ = {};
            pers_wp_portrait_.pixels.shrink_to_fit();
            pers_wp_recent_.clear();
            pers_wp_recent_.shrink_to_fit();
            pers_wp_state_key_ = L"solid";
        }
        return;
    }

    const core::MonitorOrientationAspect orient = core::QueryMonitorOrientationAspect(active_monitor_);
    const bool mon_is_portrait = orient.is_portrait;
    const bool has_portrait_wp = !portrait_path.empty();
    const bool edit_portrait_primary = (mon_is_portrait && has_portrait_wp);

    const std::wstring& primary_path = edit_portrait_primary ? portrait_path : landscape_path;
    const std::wstring secondary_path = has_portrait_wp
        ? (mon_is_portrait ? landscape_path : portrait_path)
        : std::wstring{};

    const auto [main_px_w, main_px_h] = core::ComputeDesktopWallpaperMainThumbSize(orient.actual_aspect);
    const auto [sec_px_w, sec_px_h] = core::ComputeDesktopWallpaperMainThumbSize(1.0f / orient.actual_aspect);
    const uint32_t rec_px_w = mon_is_portrait ? 160u : 288u;
    const uint32_t rec_px_h = mon_is_portrait
        ? std::max<uint32_t>(160u, static_cast<uint32_t>(std::lround(static_cast<float>(rec_px_w) / orient.actual_aspect)))
        : std::max<uint32_t>(96u, static_cast<uint32_t>(std::lround(static_cast<float>(rec_px_w) / orient.actual_aspect)));

    // Build ordered recent-5 list matching the active editing orientation:
    // - Portrait + independent portrait wallpaper: portrait_wallpaper + wallpaper_portrait_history (padded with OS recent)
    // - Otherwise (landscape, or single-wallpaper portrait): landscape_path + OS BackgroundHistoryPath0..4
    std::vector<std::wstring> desired_recent;
    desired_recent.reserve(5);
    auto append_unique_valid = [&](const std::wstring& p) {
        if (desired_recent.size() >= 5u || p.empty()) return;
        const DWORD attrs = ::GetFileAttributesW(p.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return;
        for (const auto& cur : desired_recent) {
            if (::_wcsicmp(cur.c_str(), p.c_str()) == 0) return;
        }
        desired_recent.push_back(p);
    };

    if (edit_portrait_primary) {
        append_unique_valid(portrait_path);
        for (const auto& p : portrait_history) {
            append_unique_valid(p);
        }
        if (desired_recent.size() < 5u) {
            AppendBuiltinDesktopWallpapers(append_unique_valid);
        }
    } else if (!force_refresh_history && !pers_wp_recent_.empty()) {
        append_unique_valid(landscape_path);
        for (const auto& existing : pers_wp_recent_) {
            append_unique_valid(existing.path);
        }
    } else {
        append_unique_valid(landscape_path);
        const auto os_recent = core::ThemeManager::QuerySystemRecentWallpaperPaths(5);
        for (const auto& p : os_recent) {
            append_unique_valid(p);
        }
    }

    const uint32_t bg_packed = core::ThemeManager::PackColorRgbaToUint32(fallback_col);
    const auto shared_snap = (ctx_.themeManager != nullptr)
        ? ctx_.themeManager->GetDesktopWallpaperThumb()
        : nullptr;
    const uint64_t snap_gen = shared_snap ? shared_snap->generation : 0u;

    std::wstring next_key = std::format(
        L"{}x{}|{}x{}|{}x{}|{}|{:08X}|{}|{}|{}|",
        main_px_w,
        main_px_h,
        sec_px_w,
        sec_px_h,
        rec_px_w,
        rec_px_h,
        static_cast<int>(fit_mode),
        bg_packed,
        snap_gen,
        primary_path,
        secondary_path);
    for (const auto& p : desired_recent) {
        next_key += p;
        next_key.push_back(L';');
    }

    if (!force_refresh_history && pers_wp_state_key_ == next_key) {
        return;
    }
    const bool preview_params_changed =
        (pers_wp_main_.px_w != main_px_w || pers_wp_main_.px_h != main_px_h ||
         (!secondary_path.empty() && (pers_wp_portrait_.px_w != sec_px_w || pers_wp_portrait_.px_h != sec_px_h)) ||
         pers_wp_state_key_.find(std::format(L"|{}|{:08X}|", static_cast<int>(fit_mode), bg_packed)) == std::wstring::npos);
    pers_wp_state_key_ = next_key;

    struct DecodeJob {
        enum class Target : uint8_t { Main = 0, Portrait = 1, Recent = 2 };
        Target target = Target::Main;
        size_t recent_index = 0;
        std::wstring path;
        uint32_t w = 0;
        uint32_t h = 0;
        float radius = kRecentThumbRadiusPx;
        core::WallpaperFitMode fit = core::WallpaperFitMode::Fill;
        ColorRgba bg{};
    };
    std::vector<DecodeJob> jobs;

    // 1. Primary (current monitor orientation) preview: hit shared DesktopWallpaperThumbCache
    // synchronously (<0.15ms) whenever path, orientation, fit_mode, fallback_color & dimensions match.
    if (preview_params_changed ||
        pers_wp_main_waiting_shared_ ||
        ::_wcsicmp(pers_wp_main_.path.c_str(), primary_path.c_str()) != 0 ||
        (pers_wp_main_.pixels.empty() && !pers_wp_main_.bitmap && !pers_wp_main_.failed && !primary_path.empty())) {
        bool main_resolved = false;
        if (!primary_path.empty() && shared_snap &&
            shared_snap->mode == core::WallpaperMode::Image &&
            ::_wcsicmp(shared_snap->path.c_str(), primary_path.c_str()) == 0 &&
            shared_snap->fit_mode == fit_mode &&
            shared_snap->fallback_solid_rgba == bg_packed &&
            shared_snap->is_portrait == mon_is_portrait) {
            if (shared_snap->failed) {
                pers_wp_main_ = {};
                pers_wp_main_.path = primary_path;
                pers_wp_main_.failed = true;
                pers_wp_main_waiting_shared_ = false;
                main_resolved = true;
            } else if (!shared_snap->main_pixels.empty() &&
                       ((shared_snap->main_w == main_px_w && shared_snap->main_h == main_px_h) ||
                        (fit_mode == core::WallpaperFitMode::Fill &&
                         shared_snap->main_w >= main_px_w && shared_snap->main_h >= main_px_h))) {
                std::vector<uint8_t> derived = core::CropAndScalePbgra(
                    shared_snap->main_pixels, shared_snap->main_w, shared_snap->main_h, main_px_w, main_px_h);
                if (!derived.empty()) {
                    core::BakeRoundedCornersAndBezelPbgra(derived, main_px_w, main_px_h, 10.0f, true);
                    pers_wp_main_.bitmap.Reset();
                    pers_wp_main_.bitmap_dc = nullptr;
                    pers_wp_main_.path = primary_path;
                    pers_wp_main_.px_w = main_px_w;
                    pers_wp_main_.px_h = main_px_h;
                    pers_wp_main_.pixels = std::move(derived);
                    pers_wp_main_.failed = false;
                    pers_wp_main_waiting_shared_ = false;
                    main_resolved = true;
                }
            }
        }
        if (!main_resolved) {
            const bool shared_pending =
                !primary_path.empty() &&
                ctx_.themeManager != nullptr &&
                ctx_.themeManager->IsDesktopWallpaperThumbPendingFor(
                    primary_path, main_px_w, main_px_h, fit_mode, bg_packed);
            if (shared_pending) {
                pers_wp_main_.path = primary_path;
                pers_wp_main_.failed = false;
                pers_wp_main_waiting_shared_ = true;
            } else {
                pers_wp_main_waiting_shared_ = false;
                pers_wp_main_ = {};
                pers_wp_main_.path = primary_path;
                if (!primary_path.empty()) {
                    jobs.push_back({DecodeJob::Target::Main, 0, primary_path, main_px_w, main_px_h, 10.0f, fit_mode, fallback_col});
                }
            }
        }
    }

    // 2. Optional secondary (paired opposite orientation) preview (strictly on-demand, released on close).
    if (secondary_path.empty()) {
        pers_wp_portrait_ = {};
        pers_wp_portrait_.pixels.shrink_to_fit();
    } else if (preview_params_changed ||
               ::_wcsicmp(pers_wp_portrait_.path.c_str(), secondary_path.c_str()) != 0 ||
               (pers_wp_portrait_.pixels.empty() && !pers_wp_portrait_.bitmap && !pers_wp_portrait_.failed)) {
        pers_wp_portrait_ = {};
        pers_wp_portrait_.path = secondary_path;
        jobs.push_back({DecodeJob::Target::Portrait, 0, secondary_path, sec_px_w, sec_px_h, 10.0f, fit_mode, fallback_col});
    }

    // 3. Recent-5 gallery: reuse existing entries, derive any matching active wallpaper
    // synchronously from the shared resident cache when orientation & fit_mode == Fill match.
    std::vector<WallpaperThumbEntry> next_recent;
    next_recent.reserve(desired_recent.size());
    for (size_t idx = 0; idx < desired_recent.size(); ++idx) {
        const auto& p = desired_recent[idx];
        bool reused = false;
        for (auto& old : pers_wp_recent_) {
            if (::_wcsicmp(old.path.c_str(), p.c_str()) == 0 &&
                (!old.pixels.empty() || old.bitmap != nullptr) &&
                old.px_w == rec_px_w && old.px_h == rec_px_h) {
                next_recent.push_back(std::move(old));
                reused = true;
                break;
            }
        }
        if (!reused && shared_snap && !shared_snap->failed &&
            shared_snap->mode == core::WallpaperMode::Image &&
            shared_snap->fit_mode == core::WallpaperFitMode::Fill &&
            shared_snap->is_portrait == mon_is_portrait &&
            !shared_snap->main_pixels.empty() &&
            ::_wcsicmp(shared_snap->path.c_str(), p.c_str()) == 0) {
            std::vector<uint8_t> derived = core::CropAndScalePbgra(
                shared_snap->main_pixels, shared_snap->main_w, shared_snap->main_h, rec_px_w, rec_px_h);
            if (!derived.empty()) {
                core::BakeRoundedCornersAndBezelPbgra(derived, rec_px_w, rec_px_h, kRecentThumbRadiusPx, true);
                WallpaperThumbEntry entry{};
                entry.path = p;
                entry.px_w = rec_px_w;
                entry.px_h = rec_px_h;
                entry.pixels = std::move(derived);
                entry.failed = false;
                next_recent.push_back(std::move(entry));
                reused = true;
            }
        }
        if (!reused) {
            WallpaperThumbEntry entry{};
            entry.path = p;
            next_recent.push_back(std::move(entry));
            const bool wait_shared =
                (fit_mode == core::WallpaperFitMode::Fill) &&
                (ctx_.themeManager != nullptr) &&
                ctx_.themeManager->IsDesktopWallpaperThumbPendingForPathAndOrientation(p, mon_is_portrait);
            if (!wait_shared) {
                jobs.push_back({DecodeJob::Target::Recent, idx, p, rec_px_w, rec_px_h, kRecentThumbRadiusPx, core::WallpaperFitMode::Fill, fallback_col});
            }
        }
    }
    pers_wp_recent_ = std::move(next_recent);

    if (jobs.empty()) {
        pers_wp_loading_ = false;
        return;
    }

    pers_wp_loading_ = true;
    const uint64_t req_seq = ++pers_wp_seq_;

    struct DecodedResult {
        DecodeJob::Target target = DecodeJob::Target::Main;
        size_t recent_index = 0;
        std::wstring path;
        uint32_t w = 0;
        uint32_t h = 0;
        std::vector<uint8_t> pixels;
    };

    auto apply_one = [this](DecodedResult&& r) {
        WallpaperThumbEntry* dst = nullptr;
        if (r.target == DecodeJob::Target::Main) {
            if (::_wcsicmp(pers_wp_main_.path.c_str(), r.path.c_str()) == 0) {
                dst = &pers_wp_main_;
            }
        } else if (r.target == DecodeJob::Target::Portrait) {
            if (::_wcsicmp(pers_wp_portrait_.path.c_str(), r.path.c_str()) == 0) {
                dst = &pers_wp_portrait_;
            }
        } else if (r.recent_index < pers_wp_recent_.size() &&
                   ::_wcsicmp(pers_wp_recent_[r.recent_index].path.c_str(), r.path.c_str()) == 0) {
            dst = &pers_wp_recent_[r.recent_index];
        }
        if (dst != nullptr) {
            dst->bitmap.Reset();
            dst->bitmap_dc = nullptr;
            if (!r.pixels.empty()) {
                dst->pixels = std::move(r.pixels);
                dst->px_w = r.w;
                dst->px_h = r.h;
                dst->failed = false;
            } else {
                dst->pixels.clear();
                dst->px_w = 0;
                dst->px_h = 0;
                dst->failed = true;
            }
        }
    };

    auto decode_one = [](const DecodeJob& j,
                         std::wstring& cached_fill_path,
                         std::vector<uint8_t>& cached_fill_raw,
                         uint32_t& cached_fill_w,
                         uint32_t& cached_fill_h) -> DecodedResult {
        DecodedResult res{};
        res.target = j.target;
        res.recent_index = j.recent_index;
        res.path = j.path;
        res.w = j.w;
        res.h = j.h;

        std::vector<uint8_t> raw;
        if (j.fit == core::WallpaperFitMode::Fill &&
            !cached_fill_raw.empty() &&
            ::_wcsicmp(cached_fill_path.c_str(), j.path.c_str()) == 0) {
            raw = core::CropAndScalePbgra(cached_fill_raw, cached_fill_w, cached_fill_h, j.w, j.h);
        } else {
            raw = core::DecodeWallpaperThumbPbgra(j.path, j.w, j.h, j.fit, j.bg);
            if (!raw.empty() && j.target == DecodeJob::Target::Main && j.fit == core::WallpaperFitMode::Fill) {
                cached_fill_path = j.path;
                cached_fill_raw = raw;
                cached_fill_w = j.w;
                cached_fill_h = j.h;
            }
        }
        if (!raw.empty()) {
            core::BakeRoundedCornersAndBezelPbgra(raw, j.w, j.h, j.radius, true);
            res.pixels = std::move(raw);
        }
        return res;
    };

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        // Stream each decoded thumbnail back to the main thread immediately as it finishes
        // so Main/Portrait previews are never blocked behind slow history images.
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, req_seq, jobs = std::move(jobs), apply_one, decode_one]() mutable {
                std::wstring cached_fill_path;
                std::vector<uint8_t> cached_fill_raw;
                uint32_t cached_fill_w = 0u;
                uint32_t cached_fill_h = 0u;
                const size_t total = jobs.size();
                for (size_t idx = 0; idx < total; ++idx) {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    DecodedResult res = decode_one(
                        jobs[idx], cached_fill_path, cached_fill_raw, cached_fill_w, cached_fill_h);
                    const bool is_last = (idx + 1u == total);
                    bus->PostCallbackToMainThread(
                        [this, weak_alive, req_seq, res = std::move(res), is_last, apply_one]() mutable {
                            auto inner_guard = weak_alive.lock();
                            if (!inner_guard || !inner_guard->alive.load(std::memory_order_acquire) ||
                                req_seq != pers_wp_seq_) {
                                return;
                            }
                            if (is_last) {
                                pers_wp_loading_ = false;
                            }
                            apply_one(std::move(res));
                            if (is_visible_ && active_tab_ == NavTab::Personalization && root_widget_) {
                                root_widget_->Invalidate();
                                if (surface_.IsValid()) {
                                    surface_.Invalidate();
                                    widget_host_.RenderToSurface();
                                }
                            }
                        });
                }
            });
    } else {
        std::wstring cached_fill_path;
        std::vector<uint8_t> cached_fill_raw;
        uint32_t cached_fill_w = 0u;
        uint32_t cached_fill_h = 0u;
        for (const auto& j : jobs) {
            apply_one(decode_one(j, cached_fill_path, cached_fill_raw, cached_fill_w, cached_fill_h));
        }
        pers_wp_loading_ = false;
    }
}

void SettingsDialogWindow::EnsurePersonalizationLockScreenLoaded(bool force_refresh) {
    if (!lock_screen_loaded_) {
        RefreshLockScreenInfoAsync(false);
    }

    std::wstring landscape_path;
    std::wstring portrait_path;
    std::vector<std::wstring> portrait_history;
    if (ctx_.configCenter != nullptr) {
        const auto theme_cfg = ctx_.configCenter->GetThemeConfig();
        landscape_path = theme_cfg.wallpaper.lockscreen_landscape;
        portrait_path = theme_cfg.wallpaper.lockscreen_portrait;
        portrait_history = theme_cfg.wallpaper.lockscreen_portrait_history;
    }
    if (landscape_path.empty()) {
        landscape_path = lock_screen_info_.current_image_path;
    }

    const core::MonitorOrientationAspect orient = core::QueryMonitorOrientationAspect(active_monitor_);
    const bool mon_is_portrait = orient.is_portrait;
    const bool has_portrait_lock = !portrait_path.empty();
    const bool edit_portrait_primary = (mon_is_portrait && has_portrait_lock);

    const std::wstring& primary_path = edit_portrait_primary ? portrait_path : landscape_path;
    const std::wstring secondary_path = has_portrait_lock
        ? (mon_is_portrait ? landscape_path : portrait_path)
        : std::wstring{};

    const auto [main_px_w, main_px_h] = core::ComputeDesktopWallpaperMainThumbSize(orient.actual_aspect);
    const auto [sec_px_w, sec_px_h] = core::ComputeDesktopWallpaperMainThumbSize(1.0f / orient.actual_aspect);
    const uint32_t rec_px_w = mon_is_portrait ? 160u : 288u;
    const uint32_t rec_px_h = mon_is_portrait
        ? std::max<uint32_t>(160u, static_cast<uint32_t>(std::lround(static_cast<float>(rec_px_w) / orient.actual_aspect)))
        : std::max<uint32_t>(96u, static_cast<uint32_t>(std::lround(static_cast<float>(rec_px_w) / orient.actual_aspect)));

    std::vector<std::wstring> desired_recent;
    desired_recent.reserve(5);
    auto append_unique_valid = [&](const std::wstring& p) {
        if (desired_recent.size() >= 5u || p.empty()) return;
        const DWORD attrs = ::GetFileAttributesW(p.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return;
        for (const auto& cur : desired_recent) {
            if (::_wcsicmp(cur.c_str(), p.c_str()) == 0) return;
        }
        desired_recent.push_back(p);
    };

    if (edit_portrait_primary) {
        append_unique_valid(portrait_path);
        for (const auto& p : portrait_history) {
            append_unique_valid(p);
        }
        if (desired_recent.size() < 5u) {
            AppendBuiltinLockScreenWallpapers(append_unique_valid);
        }
    } else {
        append_unique_valid(landscape_path);
        for (const auto& p : lock_screen_info_.recent_paths) {
            append_unique_valid(p);
        }
    }

    std::wstring next_key = std::format(
        L"{}x{}|{}x{}|{}x{}|{}|{}|",
        main_px_w,
        main_px_h,
        sec_px_w,
        sec_px_h,
        rec_px_w,
        rec_px_h,
        primary_path,
        secondary_path);
    for (const auto& p : desired_recent) {
        next_key += p;
        next_key.push_back(L';');
    }

    if (!force_refresh && pers_lock_state_key_ == next_key) {
        return;
    }
    const bool dims_changed =
        (pers_lock_main_.px_w != main_px_w || pers_lock_main_.px_h != main_px_h ||
         (!secondary_path.empty() && (pers_lock_secondary_.px_w != sec_px_w || pers_lock_secondary_.px_h != sec_px_h)));
    pers_lock_state_key_ = next_key;

    struct LockDecodeJob {
        enum class Target : uint8_t { Main = 0, Secondary = 1, Recent = 2 };
        Target target = Target::Main;
        size_t recent_index = 0;
        std::wstring path;
        uint32_t w = 0;
        uint32_t h = 0;
        float radius = kRecentThumbRadiusPx;
    };
    std::vector<LockDecodeJob> jobs;

    if (dims_changed ||
        ::_wcsicmp(pers_lock_main_.path.c_str(), primary_path.c_str()) != 0 ||
        (pers_lock_main_.pixels.empty() && !pers_lock_main_.bitmap && !pers_lock_main_.failed && !primary_path.empty())) {
        pers_lock_main_ = {};
        pers_lock_main_.path = primary_path;
        if (!primary_path.empty()) {
            jobs.push_back({LockDecodeJob::Target::Main, 0, primary_path, main_px_w, main_px_h, 10.0f});
        }
    }

    if (secondary_path.empty()) {
        pers_lock_secondary_ = {};
        pers_lock_secondary_.pixels.shrink_to_fit();
    } else if (dims_changed ||
               ::_wcsicmp(pers_lock_secondary_.path.c_str(), secondary_path.c_str()) != 0 ||
               (pers_lock_secondary_.pixels.empty() && !pers_lock_secondary_.bitmap && !pers_lock_secondary_.failed)) {
        pers_lock_secondary_ = {};
        pers_lock_secondary_.path = secondary_path;
        jobs.push_back({LockDecodeJob::Target::Secondary, 0, secondary_path, sec_px_w, sec_px_h, 10.0f});
    }

    std::vector<WallpaperThumbEntry> next_recent;
    next_recent.reserve(desired_recent.size());
    for (size_t idx = 0; idx < desired_recent.size(); ++idx) {
        const auto& p = desired_recent[idx];
        bool reused = false;
        for (auto& old : pers_lock_recent_) {
            if (::_wcsicmp(old.path.c_str(), p.c_str()) == 0 &&
                (!old.pixels.empty() || old.bitmap != nullptr) &&
                old.px_w == rec_px_w && old.px_h == rec_px_h) {
                next_recent.push_back(std::move(old));
                reused = true;
                break;
            }
        }
        if (!reused) {
            WallpaperThumbEntry entry{};
            entry.path = p;
            next_recent.push_back(std::move(entry));
            jobs.push_back({LockDecodeJob::Target::Recent, idx, p, rec_px_w, rec_px_h, kRecentThumbRadiusPx});
        }
    }
    pers_lock_recent_ = std::move(next_recent);

    if (jobs.empty()) {
        pers_lock_loading_ = false;
        return;
    }

    pers_lock_loading_ = true;
    const uint64_t req_seq = ++pers_lock_seq_;
    const ColorRgba bg_col = ColorRgba::FromHex("#14161D");

    struct LockDecodedResult {
        LockDecodeJob::Target target = LockDecodeJob::Target::Main;
        size_t recent_index = 0;
        std::wstring path;
        uint32_t w = 0;
        uint32_t h = 0;
        std::vector<uint8_t> pixels;
    };

    auto apply_one = [this](LockDecodedResult&& r) {
        WallpaperThumbEntry* dst = nullptr;
        if (r.target == LockDecodeJob::Target::Main) {
            if (::_wcsicmp(pers_lock_main_.path.c_str(), r.path.c_str()) == 0) {
                dst = &pers_lock_main_;
            }
        } else if (r.target == LockDecodeJob::Target::Secondary) {
            if (::_wcsicmp(pers_lock_secondary_.path.c_str(), r.path.c_str()) == 0) {
                dst = &pers_lock_secondary_;
            }
        } else if (r.recent_index < pers_lock_recent_.size() &&
                   ::_wcsicmp(pers_lock_recent_[r.recent_index].path.c_str(), r.path.c_str()) == 0) {
            dst = &pers_lock_recent_[r.recent_index];
        }
        if (dst != nullptr) {
            dst->bitmap.Reset();
            dst->bitmap_dc = nullptr;
            if (!r.pixels.empty()) {
                dst->pixels = std::move(r.pixels);
                dst->px_w = r.w;
                dst->px_h = r.h;
                dst->failed = false;
            } else {
                dst->pixels.clear();
                dst->px_w = 0;
                dst->px_h = 0;
                dst->failed = true;
            }
        }
    };

    auto decode_one = [bg_col](const LockDecodeJob& j,
                               std::wstring& cached_main_path,
                               std::vector<uint8_t>& cached_main_raw,
                               uint32_t& cached_main_w,
                               uint32_t& cached_main_h) -> LockDecodedResult {
        LockDecodedResult res{};
        res.target = j.target;
        res.recent_index = j.recent_index;
        res.path = j.path;
        res.w = j.w;
        res.h = j.h;

        std::vector<uint8_t> raw;
        if (j.target == LockDecodeJob::Target::Recent && !cached_main_raw.empty() &&
            ::_wcsicmp(cached_main_path.c_str(), j.path.c_str()) == 0) {
            raw = core::CropAndScalePbgra(cached_main_raw, cached_main_w, cached_main_h, j.w, j.h);
        } else {
            raw = core::DecodeWallpaperThumbPbgra(
                j.path, j.w, j.h, core::WallpaperFitMode::Fill, bg_col);
            if (!raw.empty() && j.target == LockDecodeJob::Target::Main) {
                cached_main_path = j.path;
                cached_main_raw = raw;
                cached_main_w = j.w;
                cached_main_h = j.h;
            }
        }
        if (!raw.empty()) {
            core::BakeRoundedCornersAndBezelPbgra(raw, j.w, j.h, j.radius, true);
            res.pixels = std::move(raw);
        }
        return res;
    };

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, req_seq, jobs = std::move(jobs), apply_one, decode_one]() mutable {
                std::wstring cached_main_path;
                std::vector<uint8_t> cached_main_raw;
                uint32_t cached_main_w = 0u;
                uint32_t cached_main_h = 0u;
                const size_t total = jobs.size();
                for (size_t idx = 0; idx < total; ++idx) {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    LockDecodedResult res = decode_one(
                        jobs[idx], cached_main_path, cached_main_raw, cached_main_w, cached_main_h);
                    const bool is_last = (idx + 1u == total);
                    bus->PostCallbackToMainThread(
                        [this, weak_alive, req_seq, res = std::move(res), is_last, apply_one]() mutable {
                            auto inner_guard = weak_alive.lock();
                            if (!inner_guard || !inner_guard->alive.load(std::memory_order_acquire) ||
                                req_seq != pers_lock_seq_) {
                                return;
                            }
                            if (is_last) {
                                pers_lock_loading_ = false;
                            }
                            apply_one(std::move(res));
                            if (is_visible_ && active_tab_ == NavTab::Personalization && root_widget_) {
                                root_widget_->Invalidate();
                                if (surface_.IsValid()) {
                                    surface_.Invalidate();
                                    widget_host_.RenderToSurface();
                                }
                            }
                        });
                }
            });
    } else {
        std::wstring cached_main_path;
        std::vector<uint8_t> cached_main_raw;
        uint32_t cached_main_w = 0u;
        uint32_t cached_main_h = 0u;
        for (const auto& j : jobs) {
            apply_one(decode_one(j, cached_main_path, cached_main_raw, cached_main_w, cached_main_h));
        }
        pers_lock_loading_ = false;
    }
}

} // namespace liteshell::modules
