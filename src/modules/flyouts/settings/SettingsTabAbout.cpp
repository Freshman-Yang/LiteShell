#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildAboutTab() {
    if (!owner_->device_about_loaded_) {
        owner_->RefreshDeviceAboutAsync(false);
    }
    owner_->EnsureAboutWallpaperPreviewLoaded();
    const auto& dev = owner_->device_about_;
    const bool is_en = I18n::IsEnglish();

    const std::wstring edition_display = is_en
        ? os::ResolveDeviceWindowsEdition(dev, true)
        : ZhUiStr(os::ResolveDeviceWindowsEdition(dev, false));

    const std::wstring model_val = !dev.model_display.empty()
        ? dev.model_display
        : ((!dev.manufacturer.empty() && !dev.product_model.empty())
            ? (dev.manufacturer + L" " + dev.product_model)
            : (!dev.product_model.empty() ? dev.product_model : dev.manufacturer));

    std::wstring hero_os_line = edition_display;
    if (!dev.windows_display_version.empty()) {
        hero_os_line += L" · " + dev.windows_display_version;
    }

    // Core / thread compact summary (avoid redundant "12C / 12T" on non-SMT / ARM64)
    std::wstring cores_short;
    if (dev.physical_cores > 0u && dev.logical_cores > 0u) {
        if (dev.logical_cores > dev.physical_cores) {
            cores_short = is_en
                ? std::format(L"{}C / {}T", dev.physical_cores, dev.logical_cores)
                : ZhUiStr(std::format(L"{} 核 {} 线程", dev.physical_cores, dev.logical_cores));
        } else {
            cores_short = is_en
                ? std::format(L"{} cores", dev.physical_cores)
                : ZhUiStr(std::format(L"{} 核", dev.physical_cores));
        }
    } else if (dev.logical_cores > 0u) {
        cores_short = is_en
            ? std::format(L"{} cores", dev.logical_cores)
            : ZhUiStr(std::format(L"{} 核", dev.logical_cores));
    }

    auto contains_ci = [](std::wstring_view hay, std::wstring_view needle) noexcept -> bool {
        if (needle.empty() || hay.size() < needle.size()) {
            return false;
        }
        for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
            bool match = true;
            for (size_t j = 0; j < needle.size(); ++j) {
                if (std::towlower(hay[i + j]) != std::towlower(needle[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return true;
            }
        }
        return false;
    };

    std::wstring cpu_full = dev.cpu_name.empty()
        ? std::wstring(TrZhEn(L"未知", L"Unknown"))
        : dev.cpu_name;
    if (!dev.cpu_name.empty()) {
        if (!dev.cpu_freq_display.empty() &&
            !contains_ci(dev.cpu_name, L"GHz") &&
            !contains_ci(dev.cpu_name, L"MHz")) {
            cpu_full += L" · " + dev.cpu_freq_display;
        }
        if (!cores_short.empty()) {
            cpu_full += is_en
                ? std::format(L" ({})", cores_short)
                : ZhUiStr(std::format(L"（{}）", cores_short));
        }
    }

    std::wstring cpu_card_sub;
    if (!cores_short.empty() && !dev.cpu_freq_display.empty()) {
        cpu_card_sub = cores_short + L" · " + dev.cpu_freq_display;
    } else if (!cores_short.empty()) {
        cpu_card_sub = cores_short;
    } else if (!dev.cpu_freq_display.empty()) {
        cpu_card_sub = dev.cpu_freq_display;
    } else {
        cpu_card_sub = dev.arch_name;
    }

    const std::wstring ram_full = !dev.ram_detail_display.empty()
        ? dev.ram_detail_display
        : (dev.ram_display.empty() ? std::wstring(L"\u2014") : dev.ram_display);

    auto format_gpu_spec_line = [is_en](const os::DeviceGpuInfo& g) -> std::wstring {
        if (g.name.empty()) {
            return {};
        }
        if (!g.vram_display.empty()) {
            return g.is_integrated
                ? (is_en
                    ? std::format(L"{} ({}, Integrated)", g.name, g.vram_display)
                    : ZhUiStr(std::format(L"{}（{}，集成显卡）", g.name, g.vram_display)))
                : std::format(L"{} ({})", g.name, g.vram_display);
        }
        if (g.is_integrated) {
            return is_en
                ? std::format(L"{} (Integrated)", g.name)
                : ZhUiStr(std::format(L"{}（集成显卡）", g.name));
        }
        return g.name;
    };

    std::wstring gpu_full_multiline;
    if (!dev.gpus.empty()) {
        for (const auto& g : dev.gpus) {
            const std::wstring line = format_gpu_spec_line(g);
            if (!line.empty()) {
                if (!gpu_full_multiline.empty()) {
                    gpu_full_multiline += L"\n";
                }
                gpu_full_multiline += line;
            }
        }
    } else if (!dev.gpu_name.empty()) {
        gpu_full_multiline = !dev.gpu_vram_display.empty()
            ? std::format(L"{} ({})", dev.gpu_name, dev.gpu_vram_display)
            : dev.gpu_name;
    }

    std::wstring storage_used_summary;
    if (!dev.storage_total_display.empty() && !dev.storage_used_display.empty()) {
        storage_used_summary = is_en
            ? std::format(L"{} of {} used", dev.storage_used_display, dev.storage_total_display)
            : ZhUiStr(std::format(L"已使用 {} 中的 {}", dev.storage_total_display, dev.storage_used_display));
    }
    const std::wstring storage_full = !storage_used_summary.empty()
        ? storage_used_summary
        : dev.storage_total_display;

    // Group 1: Frameless Device Identity Hero (image-mode wallpaper thumbnail only; concise OS subtitle)
    {
        SettingRow hero{};
        hero.kind = RowKind::AboutHero;
        const bool pending = dev.has_pending_rename && !dev.pending_computer_name.empty();
        hero.title = pending
            ? dev.pending_computer_name
            : (dev.computer_name.empty()
                ? std::wstring(TrZhEn(L"此电脑", L"This PC"))
                : dev.computer_name);
        if (pending) {
            hero.badge_text = std::wstring(TrZhEn(L"重启后生效", L"Restart to apply"));
        }
        hero.subtitle = std::move(hero_os_line);

        InlineActionBtn ren_btn{};
        ren_btn.label = owner_->device_renaming_
            ? std::wstring(TrZhEn(L"重命名中...", L"Renaming..."))
            : std::wstring(TrZhEn(L"重命名", L"Rename"));
        ren_btn.icon = core::FluentIconGlyph::Rename;
        ren_btn.enabled = !owner_->device_renaming_;
        ren_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->OpenRenamePcModal();
        };
        hero.buttons.push_back(std::move(ren_btn));

        InlineActionBtn copy_btn{};
        copy_btn.label = std::wstring(TrZhEn(L"复制规格", L"Copy specs"));
        copy_btn.icon = core::FluentIconGlyph::Copy;
        copy_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->CopyDeviceSpecsToClipboard();
        };
        hero.buttons.push_back(std::move(copy_btn));

        rows_.push_back(std::move(hero));
    }

    // Group 2: Spacious 4-card Hardware Overview (Processor, Graphics, Memory, Storage)
    {
        SettingRow cards{};
        cards.kind = RowKind::AboutSpecCards;

        // Card 1: Processor (model name first, cores/threads + base frequency second)
        {
            SpecField sf{};
            sf.label = std::wstring(TrZhEn(L"处理器", L"Processor"));
            const std::wstring cpu_title = !dev.cpu_short_name.empty()
                ? dev.cpu_short_name
                : dev.cpu_name;
            sf.value = cpu_title.empty() ? std::wstring(L"\u2014") : cpu_title;
            sf.sub_value = cpu_card_sub;
            sf.copy_value = cpu_full;
            cards.spec_fields.push_back(std::move(sf));
        }

        // Card 2: Graphics (model name first; handles iGPU, dGPU, hybrid iGPU+dGPU, and multi-dGPU)
        {
            SpecField sf{};
            sf.label = std::wstring(TrZhEn(L"显卡", L"Graphics"));
            if (dev.gpus.empty()) {
                sf.value = dev.gpu_name.empty() ? std::wstring(L"\u2014") : dev.gpu_name;
            } else {
                const auto& g0 = dev.gpus.front();
                const std::wstring g0_title = !g0.short_name.empty() ? g0.short_name : g0.name;
                if (dev.gpus.size() == 1u) {
                    sf.value = g0_title;
                    if (!g0.vram_display.empty()) {
                        if (g0.is_integrated) {
                            sf.sub_value = is_en
                                ? std::format(L"Integrated · {} dedicated", g0.vram_display)
                                : ZhUiStr(std::format(L"集成显卡 · {} 专用", g0.vram_display));
                        } else {
                            sf.sub_value = is_en
                                ? std::format(L"{} VRAM", g0.vram_display)
                                : ZhUiStr(std::format(L"{} 显存", g0.vram_display));
                        }
                    } else if (g0.is_integrated) {
                        sf.sub_value = std::wstring(TrZhEn(L"集成显卡 · 共享显存", L"Integrated · Shared memory"));
                    } else {
                        sf.sub_value = std::wstring(TrZhEn(L"独立显卡", L"Dedicated GPU"));
                    }
                } else {
                    bool all_same = true;
                    for (size_t gi = 1u; gi < dev.gpus.size(); ++gi) {
                        if (dev.gpus[gi].name != g0.name) {
                            all_same = false;
                            break;
                        }
                    }
                    if (all_same) {
                        sf.value = std::format(L"{}\u00D7 {}", dev.gpus.size(), g0_title);
                        if (!g0.vram_display.empty()) {
                            sf.sub_value = is_en
                                ? std::format(L"{} VRAM each", g0.vram_display)
                                : ZhUiStr(std::format(L"每卡 {} 显存", g0.vram_display));
                        } else {
                            sf.sub_value = is_en
                                ? std::format(L"{} GPUs", dev.gpus.size())
                                : ZhUiStr(std::format(L"共 {} 块显卡", dev.gpus.size()));
                        }
                    } else {
                        sf.value = g0_title;
                        std::wstring primary_meta;
                        if (!g0.vram_display.empty()) {
                            primary_meta = is_en
                                ? std::format(L"{} VRAM", g0.vram_display)
                                : ZhUiStr(std::format(L"{} 显存", g0.vram_display));
                        } else if (g0.is_integrated) {
                            primary_meta = std::wstring(TrZhEn(L"集成显卡", L"Integrated"));
                        }
                        if (dev.gpus.size() == 2u) {
                            const auto& g1 = dev.gpus[1];
                            const std::wstring g1_title = !g1.short_name.empty() ? g1.short_name : g1.name;
                            sf.sub_value = !primary_meta.empty()
                                ? std::format(L"{} · + {}", primary_meta, g1_title)
                                : std::format(L"+ {}", g1_title);
                        } else {
                            const std::wstring count_tag = is_en
                                ? std::format(L"{} GPUs", dev.gpus.size())
                                : ZhUiStr(std::format(L"共 {} 块显卡", dev.gpus.size()));
                            sf.sub_value = !primary_meta.empty()
                                ? (primary_meta + L" · " + count_tag)
                                : count_tag;
                        }
                    }
                }
            }
            sf.copy_value = gpu_full_multiline;
            cards.spec_fields.push_back(std::move(sf));
        }

        // Card 3: Memory
        {
            SpecField sf{};
            sf.label = std::wstring(TrZhEn(L"内存", L"Memory"));
            sf.value = dev.ram_display.empty() ? std::wstring(L"\u2014") : dev.ram_display;
            if (dev.ram_speed_mts > 0u && !dev.ram_type.empty()) {
                sf.sub_value = std::format(L"{} · {} MT/s", dev.ram_type, dev.ram_speed_mts);
            } else if (dev.ram_speed_mts > 0u) {
                sf.sub_value = std::format(L"{} MT/s", dev.ram_speed_mts);
            } else if (!dev.ram_type.empty()) {
                sf.sub_value = dev.ram_type;
            } else {
                sf.sub_value = dev.arch_name;
            }
            sf.copy_value = ram_full;
            cards.spec_fields.push_back(std::move(sf));
        }

        // Card 4: Storage
        {
            SpecField sf{};
            sf.label = std::wstring(TrZhEn(L"存储", L"Storage"));
            sf.value = dev.storage_total_display.empty()
                ? std::wstring(L"\u2014")
                : dev.storage_total_display;
            sf.sub_value = storage_used_summary;
            sf.copy_value = storage_full;
            cards.spec_fields.push_back(std::move(sf));
        }

        rows_.push_back(std::move(cards));
    }

    // Group 3: Frameless Device Information (static read-only info, click any row to copy)
    {
        AddSectionHeader(std::wstring(TrZhEn(L"设备信息", L"Device information")));

        SettingRow grid{};
        grid.kind = RowKind::SpecGrid;
        grid.spec_inline_kv = true;
        grid.spec_frameless = true;

        {
            SpecField name_f{};
            name_f.label = std::wstring(TrZhEn(L"设备名称", L"Device name"));
            if (dev.has_pending_rename && !dev.pending_computer_name.empty()) {
                name_f.value = is_en
                    ? std::format(L"{} (Pending restart · current: {})",
                        dev.pending_computer_name, dev.computer_name)
                    : ZhUiStr(std::format(L"{}（重启后生效 · 当前：{}）",
                        dev.pending_computer_name, dev.computer_name));
                name_f.copy_value = dev.pending_computer_name;
            } else {
                name_f.value = dev.computer_name.empty() ? std::wstring(L"\u2014") : dev.computer_name;
            }
            grid.spec_fields.push_back(std::move(name_f));
        }

        grid.spec_fields.push_back(SpecField{
            std::wstring(TrZhEn(L"处理器", L"Processor")),
            cpu_full,
            true});

        grid.spec_fields.push_back(SpecField{
            std::wstring(TrZhEn(L"已安装内存", L"Installed RAM")),
            ram_full,
            true});

        if (!gpu_full_multiline.empty()) {
            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"图形卡", L"Graphics card")),
                gpu_full_multiline,
                true});
        }

        if (!storage_full.empty()) {
            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"存储空间", L"Storage")),
                storage_full,
                true});
        }

        grid.spec_fields.push_back(SpecField{
            std::wstring(TrZhEn(L"系统类型", L"System type")),
            is_en
                ? std::format(L"64-bit operating system, {}-based processor", dev.arch_name)
                : ZhUiStr(std::format(L"64 位操作系统，基于 {} 的处理器", dev.arch_name)),
            true});

        if (!model_val.empty()) {
            grid.spec_fields.push_back(SpecField{
                dev.model_is_motherboard
                    ? std::wstring(TrZhEn(L"主板", L"Motherboard"))
                    : std::wstring(TrZhEn(L"设备型号", L"Device model")),
                model_val,
                true});
        }

        if (!dev.device_id.empty()) {
            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"设备 ID", L"Device ID")),
                dev.device_id,
                true});
        }

        if (!dev.product_id.empty()) {
            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"产品 ID", L"Product ID")),
                dev.product_id,
                true});
        }

        rows_.push_back(std::move(grid));
    }

    // Group 4: Frameless Windows Specifications & Activation (unified column alignment)
    {
        AddSectionHeader(std::wstring(TrZhEn(L"Windows 规格与激活", L"Windows specifications & activation")));

        SettingRow wgrid{};
        wgrid.kind = RowKind::SpecGrid;
        wgrid.spec_inline_kv = true;
        wgrid.spec_frameless = true;
        wgrid.spec_fields.push_back(SpecField{
            std::wstring(TrZhEn(L"版本", L"Edition")),
            edition_display,
            true});
        wgrid.spec_fields.push_back(SpecField{
            std::wstring(TrZhEn(L"版本号", L"Version")),
            dev.windows_display_version.empty() ? std::wstring(L"\u2014") : dev.windows_display_version,
            true});
        wgrid.spec_fields.push_back(SpecField{
            std::wstring(TrZhEn(L"操作系统内部版本", L"OS build")),
            dev.windows_build.empty() ? std::wstring(L"\u2014") : dev.windows_build,
            true});
        if (!dev.install_date_display.empty()) {
            wgrid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"安装日期", L"Installed on")),
                dev.install_date_display,
                true});
        }
        rows_.push_back(std::move(wgrid));

        // Frameless Activation row aligned directly with Windows specs columns above
        {
            const auto& act = owner_->activation_snapshot_;
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.spec_frameless = true;
            r.title = std::wstring(TrZhEn(L"激活状态", L"Activation state"));
            if (owner_->product_key_installing_) {
                r.badge_text = std::wstring(TrZhEn(L"安装中...", L"Installing..."));
                r.badge_tone = 0;
            } else if (owner_->activation_loading_ && !act.queried) {
                r.badge_text = std::wstring(TrZhEn(L"检测中...", L"Checking..."));
                r.badge_tone = 4;
            } else if (act.queried && act.query_succeeded) {
                if (act.status == os::WindowsLicenseStatus::Licensed) {
                    r.badge_text = std::wstring(TrZhEn(L"已激活", L"Active"));
                    r.badge_tone = 1; // Success green
                } else if (act.status == os::WindowsLicenseStatus::OobGrace ||
                           act.status == os::WindowsLicenseStatus::OotGrace ||
                           act.status == os::WindowsLicenseStatus::ExtendedGrace) {
                    r.badge_text = std::wstring(TrZhEn(L"宽限期", L"Grace period"));
                    r.badge_tone = 2; // Warning amber
                } else {
                    r.badge_text = std::wstring(TrZhEn(L"未激活", L"Not active"));
                    r.badge_tone = 3; // Danger red
                }
            } else {
                r.badge_text = std::wstring(TrZhEn(L"未知", L"Unknown"));
                r.badge_tone = 4;
            }
            r.height_dip = 38.0f;
            r.exclude_from_unified_width = true;

            InlineActionBtn key_btn{};
            key_btn.label = std::wstring(TrZhEn(L"更改产品密钥", L"Change product key"));
            key_btn.icon = core::FluentIconGlyph::ShieldAdmin;
            key_btn.enabled = !owner_->product_key_installing_;
            key_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenProductKeyModal();
            };
            r.buttons.push_back(std::move(key_btn));
            rows_.push_back(std::move(r));
        }
    }
}

void SettingsDialogWindow::RefreshDeviceAboutAsync(bool force) {
    constexpr auto kTtl = std::chrono::seconds(300);
    if (!force && device_about_loaded_ && IsSnapshotFresh(device_about_refreshed_at_, kTtl)) {
        return;
    }
    if (device_about_loading_ && !force) {
        return;
    }
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        RefreshDeviceAboutSnapshot();
        return;
    }
    device_about_loading_ = true;
    const uint64_t req_seq = ++device_about_query_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
        auto dev = os::QueryDeviceAboutSnapshot();
        bus->PostCallbackToMainThread([this, weak_alive, req_seq, dev = std::move(dev)]() mutable {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                req_seq != device_about_query_seq_) {
                return;
            }
            device_about_ = std::move(dev);
            device_about_loaded_ = true;
            device_about_loading_ = false;
            device_about_refreshed_at_ = std::chrono::steady_clock::now();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::About && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::RefreshDeviceAboutSnapshot() {
    device_about_ = os::QueryDeviceAboutSnapshot();
    device_about_loaded_ = true;
    device_about_refreshed_at_ = std::chrono::steady_clock::now();
}

void SettingsDialogWindow::ReleaseAboutWallpaperPreview(bool keep_cpu_pixels) noexcept {
    about_wp_bitmap_.Reset();
    about_wp_bitmap_dc_ = nullptr;
    if (!keep_cpu_pixels) {
        ++about_wp_seq_;
        about_wp_loading_ = false;
        about_wp_key_.clear();
        about_wp_snap_gen_ = 0;
        about_wp_px_w_ = 0;
        about_wp_px_h_ = 0;
        about_wp_pixels_.clear();
        about_wp_pixels_.shrink_to_fit();
    }
}

void SettingsDialogWindow::EnsureAboutWallpaperPreviewLoaded() {
    core::WallpaperMode wp_mode = core::WallpaperMode::Image;
    core::WallpaperFitMode fit_mode = core::WallpaperFitMode::Fill;
    std::wstring wp_path;
    ColorRgba fallback_col = ColorRgba::FromHex("#1E1E2E");

    const core::MonitorOrientationAspect orient = core::QueryMonitorOrientationAspect(active_monitor_);
    const AboutHeroThumbSizeDip thumb_sz = ComputeAboutHeroThumbSizeDip(orient);
    const uint32_t target_px_w = std::max<uint32_t>(72u, static_cast<uint32_t>(std::lround(thumb_sz.thumb_w * 2.0f)));
    const uint32_t target_px_h = std::max<uint32_t>(72u, static_cast<uint32_t>(std::lround(thumb_sz.thumb_h * 2.0f)));

    if (ctx_.configCenter != nullptr) {
        const auto theme_cfg = ctx_.configCenter->GetThemeConfig();
        wp_mode = theme_cfg.wallpaper.GetModeEnum();
        fit_mode = theme_cfg.wallpaper.GetFitModeEnum();
        fallback_col = theme_cfg.wallpaper.fallback_solid_color;
        if (orient.is_portrait && !theme_cfg.wallpaper.wallpaper_portrait.empty()) {
            wp_path = theme_cfg.wallpaper.wallpaper_portrait;
        } else {
            wp_path = theme_cfg.wallpaper.wallpaper_landscape;
        }
    }
    if (wp_mode == core::WallpaperMode::Image && wp_path.empty() && ctx_.themeManager != nullptr) {
        const auto resolved = ctx_.themeManager->GetResolvedTheme();
        fit_mode = resolved.wallpaper_fit_mode;
        wp_path = (orient.is_portrait && !resolved.portrait_wallpaper_path.empty())
            ? resolved.portrait_wallpaper_path
            : resolved.landscape_wallpaper_path;
    }
    if (wp_mode == core::WallpaperMode::Image && wp_path.empty()) {
        wp_path = core::ThemeManager::QuerySystemDesktopWallpaperPath();
    }

    about_wp_fallback_color_ = fallback_col;

    if (wp_mode == core::WallpaperMode::Solid || wp_path.empty()) {
        ++about_wp_seq_;
        about_wp_is_solid_ = true;
        about_wp_loading_ = false;
        about_wp_key_ = L"solid";
        about_wp_snap_gen_ = 0;
        about_wp_bitmap_.Reset();
        about_wp_bitmap_dc_ = nullptr;
        about_wp_pixels_.clear();
        about_wp_px_w_ = 0;
        about_wp_px_h_ = 0;
        return;
    }

    const std::wstring desired_key = std::format(L"{}|{}x{}", wp_path, target_px_w, target_px_h);

    // Fast path: derive monitor-aspect rounded thumbnail synchronously (<0.2ms) from
    // ThemeManager's resident DesktopWallpaperThumbCache for 0ms cold-start paint.
    if (ctx_.themeManager != nullptr) {
        if (auto snap = ctx_.themeManager->GetDesktopWallpaperThumb();
            snap && snap->mode == core::WallpaperMode::Image &&
            ::_wcsicmp(snap->path.c_str(), wp_path.c_str()) == 0) {
            if (snap->failed) {
                ++about_wp_seq_;
                about_wp_key_ = desired_key;
                about_wp_snap_gen_ = snap->generation;
                about_wp_is_solid_ = true;
                about_wp_loading_ = false;
                about_wp_bitmap_.Reset();
                about_wp_bitmap_dc_ = nullptr;
                about_wp_pixels_.clear();
                about_wp_px_w_ = 0;
                about_wp_px_h_ = 0;
                return;
            }
            const bool snap_orient_matches =
                !snap->main_pixels.empty() &&
                snap->main_w > 0u && snap->main_h > 0u &&
                ((snap->main_h > snap->main_w) == orient.is_portrait);
            if (snap->fit_mode == core::WallpaperFitMode::Fill && snap_orient_matches) {
                if (::_wcsicmp(about_wp_key_.c_str(), desired_key.c_str()) == 0 &&
                    about_wp_snap_gen_ == snap->generation &&
                    !about_wp_is_solid_ && (!about_wp_pixels_.empty() || about_wp_bitmap_ != nullptr)) {
                    return;
                }
                std::vector<uint8_t> derived = core::CropAndScalePbgra(
                    snap->main_pixels, snap->main_w, snap->main_h, target_px_w, target_px_h);
                if (!derived.empty()) {
                    core::BakeRoundedCornersAndBezelPbgra(derived, target_px_w, target_px_h, 12.0f, true);
                    ++about_wp_seq_;
                    about_wp_key_ = desired_key;
                    about_wp_snap_gen_ = snap->generation;
                    about_wp_is_solid_ = false;
                    about_wp_loading_ = false;
                    about_wp_bitmap_.Reset();
                    about_wp_bitmap_dc_ = nullptr;
                    about_wp_pixels_ = std::move(derived);
                    about_wp_px_w_ = target_px_w;
                    about_wp_px_h_ = target_px_h;
                    return;
                }
            }
        }

        if (fit_mode == core::WallpaperFitMode::Fill &&
            ctx_.themeManager->IsDesktopWallpaperThumbPendingForPathAndOrientation(wp_path, orient.is_portrait)) {
            about_wp_key_ = desired_key;
            about_wp_is_solid_ = false;
            about_wp_loading_ = true;
            return;
        }
    }

    if (::_wcsicmp(about_wp_key_.c_str(), desired_key.c_str()) == 0 && !about_wp_is_solid_ &&
        (!about_wp_pixels_.empty() || about_wp_bitmap_ != nullptr || about_wp_loading_)) {
        return;
    }

    about_wp_key_ = desired_key;
    about_wp_snap_gen_ = 0;
    about_wp_is_solid_ = false;
    about_wp_loading_ = true;
    const uint64_t req_seq = ++about_wp_seq_;

    auto decode_thumb = [fallback_col, target_px_w, target_px_h](const std::wstring& path) -> std::vector<uint8_t> {
        std::vector<uint8_t> pixels = core::DecodeWallpaperThumbPbgra(
            path, target_px_w, target_px_h, core::WallpaperFitMode::Fill, fallback_col);
        if (!pixels.empty()) {
            core::BakeRoundedCornersAndBezelPbgra(pixels, target_px_w, target_px_h, 12.0f, true);
        }
        return pixels;
    };

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, req_seq, target_px_w, target_px_h, path = wp_path, decode_thumb]() {
                std::vector<uint8_t> decoded = decode_thumb(path);
                bus->PostCallbackToMainThread(
                    [this, weak_alive, req_seq, target_px_w, target_px_h, decoded = std::move(decoded)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            req_seq != about_wp_seq_) {
                            return;
                        }
                        about_wp_loading_ = false;
                        about_wp_bitmap_.Reset();
                        about_wp_bitmap_dc_ = nullptr;
                        const bool became_solid = decoded.empty();
                        if (!became_solid) {
                            about_wp_pixels_ = std::move(decoded);
                            about_wp_px_w_ = target_px_w;
                            about_wp_px_h_ = target_px_h;
                        } else {
                            about_wp_is_solid_ = true;
                            about_wp_pixels_.clear();
                            about_wp_px_w_ = 0;
                            about_wp_px_h_ = 0;
                        }
                        if (is_visible_ && active_tab_ == NavTab::About && root_widget_) {
                            if (became_solid) {
                                root_widget_->RebuildRows();
                            }
                            root_widget_->Invalidate();
                            if (surface_.IsValid()) {
                                surface_.Invalidate();
                                widget_host_.RenderToSurface();
                            }
                        }
                    });
            });
    } else {
        std::vector<uint8_t> decoded = decode_thumb(wp_path);
        about_wp_loading_ = false;
        about_wp_bitmap_.Reset();
        about_wp_bitmap_dc_ = nullptr;
        if (!decoded.empty()) {
            about_wp_pixels_ = std::move(decoded);
            about_wp_px_w_ = target_px_w;
            about_wp_px_h_ = target_px_h;
        } else {
            about_wp_is_solid_ = true;
        }
    }
}

void SettingsDialogWindow::RefreshWindowsActivationAsync() {
    activation_loading_ = true;
    const uint64_t req_seq = ++activation_query_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            os::WindowsActivationSnapshot snap = os::QueryWindowsActivationSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != activation_query_seq_) {
                        return;
                    }
                    activation_snapshot_ = std::move(snap);
                    activation_loading_ = false;
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::About && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        activation_snapshot_ = os::QueryWindowsActivationSnapshot();
        activation_loading_ = false;
    }
}

void SettingsDialogWindow::OpenRenamePcModal() {
    if (!root_widget_) {
        return;
    }
    const std::wstring initial = device_about_.has_pending_rename && !device_about_.pending_computer_name.empty()
        ? device_about_.pending_computer_name
        : device_about_.computer_name;
    root_widget_->OpenTextPromptModal(OverlayModalKind::RenamePcPrompt, initial, 15);
}

void SettingsDialogWindow::CommitRenamePcFromModal(const std::wstring& new_name) {
    if (device_renaming_) {
        return;
    }
    std::wstring trimmed = new_name;
    while (!trimmed.empty() && std::iswspace(trimmed.front())) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::iswspace(trimmed.back())) trimmed.pop_back();

    std::wstring reason;
    if (!os::ValidateComputerName(trimmed, reason, I18n::IsEnglish())) {
        prompt_modal_error_ = std::move(reason);
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        return;
    }

    if (trimmed == device_about_.computer_name && !device_about_.has_pending_rename) {
        if (root_widget_) {
            root_widget_->CloseActiveModal();
        }
        return;
    }
    if (device_about_.has_pending_rename && trimmed == device_about_.pending_computer_name) {
        if (root_widget_) {
            root_widget_->CloseActiveModal();
        }
        return;
    }

    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }

    device_renaming_ = true;
    if (root_widget_) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, target = trimmed]() {
            std::wstring err;
            const bool ok = os::RenameComputer(target, err);
            os::DeviceAboutSnapshot refreshed = os::QueryDeviceAboutSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, ok, refreshed = std::move(refreshed)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    device_renaming_ = false;
                    device_about_ = std::move(refreshed);
                    if (ok) {
                        if (device_about_.has_pending_rename) {
                            ShowToastInfo(std::wstring(TrZhEn(
                                L"设备名称已更新，重启电脑后生效",
                                L"Device renamed. Restart your PC to apply.")));
                        } else {
                            ShowToastInfo(std::wstring(TrZhEn(
                                L"设备名称已恢复为当前名称",
                                L"Device name restored to current name.")));
                        }
                    } else {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"重命名失败（需要管理员权限）",
                            L"Failed to rename PC (admin permission required)")));
                    }
                    if (is_visible_ && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        std::wstring err;
        const bool ok = os::RenameComputer(trimmed, err);
        device_renaming_ = false;
        device_about_ = os::QueryDeviceAboutSnapshot();
        if (ok) {
            ShowToastInfo(std::wstring(TrZhEn(
                L"设备名称已更新，重启电脑后生效",
                L"Device renamed. Restart your PC to apply.")));
        } else {
            ShowToastWarning(std::wstring(TrZhEn(
                L"重命名失败（需要管理员权限）",
                L"Failed to rename PC (admin permission required)")));
        }
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    }
}

void SettingsDialogWindow::OpenProductKeyModal() {
    if (!root_widget_ || product_key_installing_) {
        return;
    }
    root_widget_->OpenTextPromptModal(OverlayModalKind::ProductKeyPrompt, L"", 29);
}

void SettingsDialogWindow::CommitProductKeyFromModal(const std::wstring& key_text) {
    if (product_key_installing_) {
        return;
    }
    std::wstring formatted;
    std::wstring reason;
    if (!os::ValidateProductKey(key_text, formatted, reason, I18n::IsEnglish())) {
        prompt_modal_error_ = std::move(reason);
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        return;
    }

    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }

    product_key_installing_ = true;
    if (root_widget_) {
        root_widget_->RebuildRows();
    }

    const bool is_english = I18n::IsEnglish();
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, formatted, is_english]() {
            std::wstring msg;
            bool cancelled = false;
            const bool ok = os::InstallWindowsProductKey(formatted, msg, cancelled, is_english);
            os::WindowsActivationSnapshot refreshed = ok
                ? os::QueryWindowsActivationSnapshot()
                : os::WindowsActivationSnapshot{};
            bus->PostCallbackToMainThread(
                [this, weak_alive, ok, cancelled, msg = std::move(msg), refreshed = std::move(refreshed)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    product_key_installing_ = false;
                    if (ok) {
                        activation_snapshot_ = std::move(refreshed);
                        ShowToastInfo(std::move(msg));
                    } else if (!cancelled) {
                        ShowToastWarning(std::move(msg));
                    }
                    if (is_visible_ && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        std::wstring msg;
        bool cancelled = false;
        const bool ok = os::InstallWindowsProductKey(formatted, msg, cancelled, is_english);
        product_key_installing_ = false;
        if (ok) {
            activation_snapshot_ = os::QueryWindowsActivationSnapshot();
            ShowToastInfo(std::move(msg));
        } else if (!cancelled) {
            ShowToastWarning(std::move(msg));
        }
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    }
}

void SettingsDialogWindow::CopyDeviceSpecsToClipboard() {
    const std::wstring text = os::FormatDeviceSpecsText(device_about_, I18n::IsEnglish());
    if (text.empty()) {
        return;
    }
    if (::OpenClipboard(GetHwnd()) != FALSE) {
        ::EmptyClipboard();
        const size_t bytes = (text.size() + 1u) * sizeof(wchar_t);
        if (HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes); hmem != nullptr) {
            if (void* dst = ::GlobalLock(hmem); dst != nullptr) {
                std::memcpy(dst, text.c_str(), bytes);
                ::GlobalUnlock(hmem);
            }
            if (::SetClipboardData(CF_UNICODETEXT, hmem) == nullptr) {
                ::GlobalFree(hmem);
            }
        }
        ::CloseClipboard();
        ShowToastInfo(std::wstring(TrZhEn(
            L"已复制设备规格到剪贴板", L"Device specs copied to clipboard")));
    }
}

} // namespace liteshell::modules
