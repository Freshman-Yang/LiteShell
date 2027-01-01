#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildLauncherTab(const core::AppConfig& app_cfg) {
    AddSectionHeader(std::wstring(TrZhEn(L"LiteShell 组件", L"LiteShell components")));

    // --- 1. Launcher (Win+S) Component ---
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(
            L"启动器 (Win+S)",
            L"Launcher (Win+S)"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = launcher_roots_expanded_;
        r.on_toggle = [this](bool next_val) {
            launcher_roots_expanded_ = next_val;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (launcher_roots_expanded_) {
        const auto defaults = core::QueryDefaultLauncherScanSources();
        const auto effective_roots = core::ResolveEffectiveLauncherScanRoots(app_cfg.launcher_plugin);
        const bool is_default_state = core::AreLauncherScanRootsDefault(app_cfg.launcher_plugin);

        // Setting header row: "启动器检索目录" with "+ 添加目录" and "恢复默认" on the right
        {
            SettingRow header_row{};
            header_row.kind = RowKind::ActionPair;
            header_row.is_child_row = true;
            header_row.exclude_from_unified_width = true;
            header_row.title = std::wstring(TrZhEn(
                L"启动器检索目录",
                L"Launcher search folders"));
            header_row.height_dip = kCardRowCompactHeightDip;
            {
                InlineActionBtn add_btn{};
                add_btn.label = std::wstring(TrZhEn(L"添加目录", L"Add folder"));
                add_btn.icon = core::FluentIconGlyph::Add;
                add_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseAndAddCustomScanFolder();
                };
                header_row.buttons.push_back(std::move(add_btn));
            }
            {
                InlineActionBtn restore_btn{};
                restore_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Restore defaults"));
                restore_btn.icon = core::FluentIconGlyph::History;
                restore_btn.enabled = !is_default_state;
                restore_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.launcher_plugin.scan_roots_customized = false;
                    cfg.launcher_plugin.scan_roots.clear();
                    cfg.launcher_plugin.custom_roots.clear();
                    cfg.launcher_plugin.custom_paths.clear();
                    cfg.launcher_plugin.disabled_default_sources.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
                header_row.buttons.push_back(std::move(restore_btn));
            }
            rows_.push_back(std::move(header_row));
        }

        if (effective_roots.empty()) {
            SettingRow empty_r{};
            empty_r.kind = RowKind::EmptyHint;
            empty_r.is_child_row = true;
            empty_r.title = std::wstring(TrZhEn(
                L"暂无搜索目录，可点击上方“添加目录”或“恢复默认”",
                L"No folders configured. Click 'Add folder' or 'Restore defaults' above."));
            empty_r.height_dip = 48.0f;
            rows_.push_back(std::move(empty_r));
        } else {
            for (size_t i = 0; i < effective_roots.size(); ++i) {
                const auto& root = effective_roots[i];
                SettingRow r{};
                r.kind = RowKind::CustomScanRoot;
                r.is_child_row = true;
                r.title = ResolveScanRootDisplayTitle(root.path, defaults);
                r.subtitle = root.path;
                r.height_dip = 56.0f;

                InlineActionBtn depth_btn{};
                depth_btn.label = I18n::IsEnglish()
                    ? std::format(L"Depth {} \u25BE", root.max_depth)
                    : ZhUiStr(std::format(L"{} 层 \u25BE", root.max_depth));
                const int32_t cur_depth = root.max_depth;
                depth_btn.on_click = [this, i, cur_depth](const RectI& anchor_px) {
                    ShowDepthDropdownMenu(i, cur_depth, anchor_px);
                };
                r.buttons.push_back(std::move(depth_btn));

                InlineActionBtn del_btn{};
                del_btn.icon = core::FluentIconGlyph::Delete;
                del_btn.danger = true;
                del_btn.on_click = [this, i](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    auto roots = core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin);
                    if (i < roots.size()) {
                        roots.erase(roots.begin() + static_cast<ptrdiff_t>(i));
                        cfg.launcher_plugin.scan_roots_customized = true;
                        cfg.launcher_plugin.scan_roots = std::move(roots);
                        cfg.launcher_plugin.custom_roots.clear();
                        cfg.launcher_plugin.custom_paths.clear();
                        cfg.launcher_plugin.disabled_default_sources.clear();
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    }
                };
                r.buttons.push_back(std::move(del_btn));

                rows_.push_back(std::move(r));
            }
        }
    }

    // --- 2. Clipboard History (Win+V) Component ---
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(
            L"剪贴板历史 (Win+V)",
            L"Clipboard history (Win+V)"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = clipboard_component_expanded_;
        r.on_toggle = [this](bool next_val) {
            clipboard_component_expanded_ = next_val;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (clipboard_component_expanded_) {
        {
            SettingRow clip_enable_row{};
            clip_enable_row.kind = RowKind::Toggle;
            clip_enable_row.is_child_row = true;
            clip_enable_row.title = std::wstring(TrZhEn(
                L"启用剪贴板历史",
                L"Enable clipboard history"));
            clip_enable_row.height_dip = kCardRowCompactHeightDip;
            clip_enable_row.toggle_on = app_cfg.clipboard_plugin.enabled;
            clip_enable_row.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.clipboard_plugin.enabled = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(clip_enable_row));
        }

        {
            const bool clip_on = app_cfg.clipboard_plugin.enabled;
            const uint32_t cur_limit = app_cfg.clipboard_plugin.max_history_items;
            SettingRow clip_limit_row{};
            clip_limit_row.kind = RowKind::Dropdown;
            clip_limit_row.is_child_row = true;
            clip_limit_row.title = std::wstring(TrZhEn(
                L"历史记录上限",
                L"History limit"));
            clip_limit_row.subtitle = std::wstring(TrZhEn(
                L"仅限未固定项，重启后自动清空",
                L"Unpinned items only; cleared on restart"));
            clip_limit_row.height_dip = kCardRowTallHeightDip;
            clip_limit_row.enabled = clip_on;

            InlineActionBtn combo{};
            combo.label = FormatClipboardLimitLabel(cur_limit);
            combo.dropdown_chevron = true;
            combo.enabled = clip_on;
            combo.on_click = [this, cur_limit](const RectI& anchor_px) {
                ShowClipboardLimitDropdownMenu(cur_limit, anchor_px);
            };
            clip_limit_row.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(clip_limit_row));
        }
    }

    // --- 3. Screen Snip (Win+Shift+S / PrtSc) Component ---
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(
            L"截图 (Win+Shift+S / PrtSc)",
            L"Screenshots (Win+Shift+S / PrtSc)"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = snip_component_expanded_;
        r.on_toggle = [this](bool next_val) {
            snip_component_expanded_ = next_val;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (snip_component_expanded_) {
        {
            SettingRow snip_auto_row{};
            snip_auto_row.kind = RowKind::Toggle;
            snip_auto_row.is_child_row = true;
            snip_auto_row.title = std::wstring(TrZhEn(
                L"自动保存到本地",
                L"Auto-save screenshots"));
            snip_auto_row.height_dip = kCardRowCompactHeightDip;
            snip_auto_row.toggle_on = app_cfg.screen_capture_plugin.snip_auto_save;
            snip_auto_row.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.snip_auto_save = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(snip_auto_row));
        }

        {
            const bool auto_save_on = app_cfg.screen_capture_plugin.snip_auto_save;
            const std::wstring& custom_snip_dir = app_cfg.screen_capture_plugin.snip_save_dir;
            SettingRow snip_dir_row{};
            snip_dir_row.kind = RowKind::ActionPair;
            snip_dir_row.is_child_row = true;
            snip_dir_row.title = std::wstring(TrZhEn(
                L"保存目录",
                L"Save folder"));
            snip_dir_row.subtitle = custom_snip_dir.empty()
                ? QueryDefaultScreenshotsDirDisplay()
                : custom_snip_dir;
            snip_dir_row.height_dip = kCardRowTallHeightDip;
            snip_dir_row.enabled = auto_save_on;

            if (!custom_snip_dir.empty()) {
                InlineActionBtn reset_btn{};
                reset_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Default"));
                reset_btn.icon = core::FluentIconGlyph::History;
                reset_btn.enabled = auto_save_on;
                reset_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.snip_save_dir.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                snip_dir_row.buttons.push_back(std::move(reset_btn));
            }

            InlineActionBtn browse_btn{};
            browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
            browse_btn.icon = core::FluentIconGlyph::FolderOpen;
            browse_btn.enabled = auto_save_on;
            browse_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseScreenCaptureSaveDir(false);
            };
            snip_dir_row.buttons.push_back(std::move(browse_btn));
            rows_.push_back(std::move(snip_dir_row));
        }
    }

    // --- 4. Screen Recording (Win+Shift+R) Component ---
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(
            L"屏幕录制 (Win+Shift+R)",
            L"Screen recording (Win+Shift+R)"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = recording_component_expanded_;
        r.on_toggle = [this](bool next_val) {
            recording_component_expanded_ = next_val;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (recording_component_expanded_) {
        {
            const std::wstring& custom_rec_dir = app_cfg.screen_capture_plugin.record_save_dir;
            SettingRow rec_dir_row{};
            rec_dir_row.kind = RowKind::ActionPair;
            rec_dir_row.is_child_row = true;
            rec_dir_row.title = std::wstring(TrZhEn(
                L"保存目录",
                L"Save folder"));
            rec_dir_row.subtitle = custom_rec_dir.empty()
                ? QueryDefaultScreenRecordingsDirDisplay()
                : custom_rec_dir;
            rec_dir_row.height_dip = kCardRowTallHeightDip;

            if (!custom_rec_dir.empty()) {
                InlineActionBtn reset_btn{};
                reset_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Default"));
                reset_btn.icon = core::FluentIconGlyph::History;
                reset_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_save_dir.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rec_dir_row.buttons.push_back(std::move(reset_btn));
            }

            InlineActionBtn browse_btn{};
            browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
            browse_btn.icon = core::FluentIconGlyph::FolderOpen;
            browse_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseScreenCaptureSaveDir(true);
            };
            rec_dir_row.buttons.push_back(std::move(browse_btn));
            rows_.push_back(std::move(rec_dir_row));
        }

        if (owner_ != nullptr && !owner_->recording_gpus_loaded_ && !owner_->recording_gpus_loading_) {
            owner_->RefreshRecordingGpusAsync();
        }
        const bool gpus_loading =
            (owner_ != nullptr && owner_->recording_gpus_loading_ && !owner_->recording_gpus_loaded_);

        const bool is_hw_encoder =
            (app_cfg.screen_capture_plugin.record_encoder_mode != "software");
        const bool has_hw_gpus =
            (owner_ != nullptr && !owner_->recording_gpu_adapters_.empty());
        const bool sw_hevc_supported =
            (owner_ != nullptr && owner_->recording_sw_hevc_supported_);
        const std::string& cur_gpu_id = app_cfg.screen_capture_plugin.record_gpu_id;
        const std::string& cur_codec = app_cfg.screen_capture_plugin.record_codec;

        const os::GpuAdapterOption* selected_gpu = nullptr;
        if (owner_ != nullptr && !cur_gpu_id.empty()) {
            for (const auto& gpu : owner_->recording_gpu_adapters_) {
                if (gpu.id == cur_gpu_id) {
                    selected_gpu = &gpu;
                    break;
                }
            }
        }

        {
            SettingRow fps_row{};
            fps_row.kind = RowKind::Segmented;
            fps_row.is_child_row = true;
            fps_row.title = std::wstring(TrZhEn(L"帧率", L"Frame rate"));
            fps_row.height_dip = kCardRowCompactHeightDip;
            if (is_hw_encoder) {
                fps_row.segments = {L"30 fps", L"60 fps", L"120 fps"};
                const uint32_t cur_fps = app_cfg.screen_capture_plugin.record_fps;
                fps_row.active_segment =
                    (cur_fps <= 45u) ? 0u : ((cur_fps <= 90u) ? 1u : 2u);
                fps_row.on_segment_selected = [this](size_t idx) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_fps =
                        (idx == 0u) ? 30u : ((idx == 2u) ? 120u : 60u);
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
            } else {
                fps_row.segments = {L"30 fps", L"60 fps"};
                fps_row.active_segment =
                    (app_cfg.screen_capture_plugin.record_fps <= 45u) ? 0u : 1u;
                fps_row.on_segment_selected = [this](size_t idx) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_fps = (idx == 0u) ? 30u : 60u;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
            }
            rows_.push_back(std::move(fps_row));
        }

        {
            const std::string& cur_q = app_cfg.screen_capture_plugin.record_quality;
            const bool high_fps = is_hw_encoder && (app_cfg.screen_capture_plugin.record_fps > 60u);
            SettingRow quality_row{};
            quality_row.kind = RowKind::Segmented;
            quality_row.is_child_row = true;
            quality_row.title = std::wstring(TrZhEn(L"画质", L"Video quality"));
            if (cur_q == "standard") {
                quality_row.subtitle = high_fps
                    ? std::wstring(TrZhEn(
                          L"较低码率（最高 24 Mbps），体积小，适合日常分享",
                          L"Lower bitrate (up to 24 Mbps), smaller files for everyday sharing"))
                    : std::wstring(TrZhEn(
                          L"较低码率（最高 16 Mbps），体积小，适合日常分享",
                          L"Lower bitrate (up to 16 Mbps), smaller files for everyday sharing"));
            } else if (cur_q == "high") {
                quality_row.subtitle = high_fps
                    ? std::wstring(TrZhEn(
                          L"均衡码率（最高 40 Mbps），兼顾清晰度与文件体积",
                          L"Balanced bitrate (up to 40 Mbps) for clarity and file size"))
                    : std::wstring(TrZhEn(
                          L"均衡码率（最高 28 Mbps），兼顾清晰度与文件体积",
                          L"Balanced bitrate (up to 28 Mbps) for clarity and file size"));
            } else {
                quality_row.subtitle = high_fps
                    ? std::wstring(TrZhEn(
                          L"高码率（最高 80 Mbps），最大程度保留画面细节，文件较大",
                          L"High bitrate (up to 80 Mbps), preserves fine detail with larger files"))
                    : std::wstring(TrZhEn(
                          L"高码率（最高 60 Mbps），最大程度保留画面细节，文件较大",
                          L"High bitrate (up to 60 Mbps), preserves fine detail with larger files"));
            }
            quality_row.height_dip = kCardRowTallHeightDip;
            quality_row.segments = {
                std::wstring(TrZhEn(L"标准", L"Standard")),
                std::wstring(TrZhEn(L"高", L"High")),
                std::wstring(TrZhEn(L"原画", L"Original")),
            };
            quality_row.active_segment =
                (cur_q == "standard") ? 0u : ((cur_q == "high") ? 1u : 2u);
            quality_row.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.record_quality =
                    (idx == 0u) ? "standard" : ((idx == 1u) ? "high" : "original");
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(quality_row));
        }

        {
            SettingRow enc_row{};
            enc_row.kind = RowKind::Segmented;
            enc_row.is_child_row = true;
            enc_row.title = std::wstring(TrZhEn(L"编码方式", L"Encoder"));
            enc_row.subtitle = is_hw_encoder
                ? std::wstring(TrZhEn(
                      L"使用显卡编码，占用更低",
                      L"Uses GPU encoding for lower CPU usage"))
                : std::wstring(TrZhEn(
                      L"使用处理器编码，兼容性更好",
                      L"Uses CPU encoding for broader compatibility"));
            enc_row.height_dip = kCardRowTallHeightDip;
            enc_row.segments = {
                std::wstring(TrZhEn(L"硬件编码", L"Hardware")),
                std::wstring(TrZhEn(L"软件编码", L"Software")),
            };
            enc_row.active_segment = is_hw_encoder ? 0u : 1u;
            enc_row.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.record_encoder_mode =
                    (idx == 0u) ? "hardware" : "software";
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(enc_row));
        }

        {
            SettingRow gpu_row{};
            gpu_row.kind = RowKind::Dropdown;
            gpu_row.is_child_row = true;
            gpu_row.title = std::wstring(TrZhEn(L"编码显卡", L"Encoding GPU"));
            gpu_row.height_dip = kCardRowTallHeightDip;
            const bool gpu_selectable = is_hw_encoder && has_hw_gpus;
            gpu_row.enabled = gpu_selectable;

            std::wstring gpu_label;
            if (cur_gpu_id.empty()) {
                gpu_label = std::wstring(TrZhEn(L"自动", L"Auto"));
            } else if (selected_gpu != nullptr) {
                gpu_label = os::FormatGpuAdapterDisplayLabel(*selected_gpu);
            } else {
                gpu_label = std::wstring(TrZhEn(L"已断开（自动）", L"Unavailable (Auto)"));
            }

            if (!is_hw_encoder) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"仅在硬件编码时生效",
                    L"Only used with hardware encoding"));
            } else if (gpus_loading) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"正在检测可用显卡...",
                    L"Detecting available GPUs..."));
            } else if (selected_gpu != nullptr) {
                const std::wstring codecs = os::FormatGpuAdapterCodecsSummary(*selected_gpu);
                if (!codecs.empty()) {
                    gpu_row.subtitle =
                        std::wstring(TrZhEn(L"支持 ", L"Supports ")) + codecs;
                } else {
                    gpu_row.subtitle = std::wstring(TrZhEn(
                        L"该显卡不支持硬件编码",
                        L"Hardware encoding unavailable on this GPU"));
                }
            } else if (!cur_gpu_id.empty()) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"原显卡已断开，将自动选择",
                    L"Saved GPU unavailable; using Auto"));
            } else if (has_hw_gpus) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"自动使用录制屏幕所在显卡",
                    L"Uses the GPU driving the recorded display"));
            } else {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"未检测到可用显卡，将改用软件编码",
                    L"No compatible GPU found; will use software"));
            }

            InlineActionBtn combo{};
            combo.label = std::move(gpu_label);
            combo.dropdown_chevron = true;
            combo.enabled = gpu_selectable;
            combo.on_click = [this, cur_gpu_id](const RectI& anchor_px) {
                ShowRecordingGpuDropdownMenu(cur_gpu_id, anchor_px);
            };
            gpu_row.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(gpu_row));
        }

        {
            SettingRow codec_row{};
            codec_row.kind = RowKind::Segmented;
            codec_row.is_child_row = true;
            codec_row.title = std::wstring(TrZhEn(L"编码格式", L"Video codec"));
            codec_row.height_dip = kCardRowTallHeightDip;

            if (!is_hw_encoder) {
                if (sw_hevc_supported) {
                    codec_row.segments = {L"H.264", L"H.265"};
                    const bool is_hevc = (cur_codec == "hevc");
                    codec_row.active_segment = is_hevc ? 1u : 0u;
                    codec_row.subtitle = is_hevc
                        ? std::wstring(TrZhEn(
                              L"压缩率更高，文件更小",
                              L"Smaller files at similar quality"))
                        : std::wstring(TrZhEn(
                              L"兼容性最佳，适合大多数播放器",
                              L"Best compatibility across players"));
                    codec_row.on_segment_selected = [this](size_t idx) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        cfg.screen_capture_plugin.record_codec =
                            (idx == 1u) ? "hevc" : "h264";
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    };
                } else {
                    codec_row.segments = {L"H.264"};
                    codec_row.active_segment = 0u;
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"兼容性最佳，适合大多数播放器",
                        L"Best compatibility across players"));
                }
            } else {
                codec_row.segments = {L"H.264", L"H.265", L"AV1"};
                codec_row.active_segment =
                    (cur_codec == "av1") ? 2u : ((cur_codec == "hevc") ? 1u : 0u);

                auto check_gpu_codec = [&](const os::GpuAdapterOption& g) noexcept {
                    if (cur_codec == "av1") return g.supports_hw_av1;
                    if (cur_codec == "hevc") return g.supports_hw_hevc;
                    return g.supports_hw_h264;
                };
                bool hw_supported = false;
                if (selected_gpu != nullptr) {
                    hw_supported = check_gpu_codec(*selected_gpu);
                } else if (owner_ != nullptr) {
                    bool checked_attached = false;
                    for (const auto& g : owner_->recording_gpu_adapters_) {
                        if (g.attached_outputs > 0u) {
                            checked_attached = true;
                            if (check_gpu_codec(g)) {
                                hw_supported = true;
                                break;
                            }
                        }
                    }
                    if (!checked_attached) {
                        for (const auto& g : owner_->recording_gpu_adapters_) {
                            if (check_gpu_codec(g)) {
                                hw_supported = true;
                                break;
                            }
                        }
                    }
                }

                if (!hw_supported && has_hw_gpus) {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"当前显卡不支持该格式，录制时将改用 H.264",
                        L"Not supported on this GPU; will use H.264"));
                } else if (cur_codec == "av1") {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"压缩率最高，适合高画质与高帧率",
                        L"Highest efficiency for high quality and FPS"));
                } else if (cur_codec == "hevc") {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"画质与体积均衡，文件更小",
                        L"Balanced quality with smaller files"));
                } else {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"兼容性最佳，适合大多数播放器",
                        L"Best compatibility across players"));
                }

                codec_row.on_segment_selected = [this](size_t idx) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_codec =
                        (idx == 2u) ? "av1" : ((idx == 1u) ? "hevc" : "h264");
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
            }
            rows_.push_back(std::move(codec_row));
        }
    }

    // --- 5. Screen Capture / Text Extraction (OCR) Component ---
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(
            L"提取文字 (Win+Shift+T)",
            L"Text extraction (Win+Shift+T)"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = ocr_component_expanded_;
        r.on_toggle = [this](bool next_val) {
            ocr_component_expanded_ = next_val;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (ocr_component_expanded_) {
        auto& ocr_mgr = os::OcrModelManager::Instance();
        const std::optional<bool> cached_runtime_ok = ocr_mgr.GetCachedRuntimeAvailable();
        const bool runtime_checking = !cached_runtime_ok.has_value();
        const bool runtime_ok = cached_runtime_ok.value_or(false);
        if (runtime_checking && owner_ != nullptr && !owner_->recording_gpus_loading_) {
            owner_->RefreshRecordingGpusAsync();
        }
        const bool models_installed = ocr_mgr.AreModelsInstalled();
        const os::OcrDownloadSnapshot ocr_snap = owner_->ocr_download_snapshot_;
        const bool is_downloading =
            (ocr_snap.state == os::OcrDownloadState::Downloading ||
             ocr_snap.state == os::OcrDownloadState::Verifying);

        SettingRow ocr_row{};
        ocr_row.kind = RowKind::Toggle;
        ocr_row.is_child_row = true;
        ocr_row.title = std::wstring(TrZhEn(
            L"高精度离线识别",
            L"Enhanced offline OCR"));
        ocr_row.height_dip = kCardRowTallHeightDip;

        if (runtime_checking) {
            ocr_row.enabled = false;
            ocr_row.toggle_on = app_cfg.screen_capture_plugin.use_enhanced_ocr && models_installed;
            ocr_row.subtitle = std::wstring(TrZhEn(
                L"正在检测运行组件…",
                L"Checking OCR runtime…"));
        } else if (!runtime_ok) {
            ocr_row.enabled = false;
            ocr_row.toggle_on = false;
            ocr_row.subtitle = std::wstring(TrZhEn(
                L"缺少运行组件，无法启用增强识别",
                L"Required OCR runtime not found"));
        } else if (is_downloading) {
            ocr_row.enabled = false;
            ocr_row.toggle_on = true;
            ocr_row.progress_ratio = std::clamp(ocr_snap.progress, 0.02f, 1.0f);
            const int pct = static_cast<int>(std::lround(ocr_row.progress_ratio * 100.0f));
            if (ocr_snap.state == os::OcrDownloadState::Verifying) {
                ocr_row.badge_text = std::wstring(TrZhEn(L"校验中", L"Verifying"));
                ocr_row.subtitle = std::wstring(TrZhEn(L"正在校验模型...", L"Verifying models..."));
            } else {
                ocr_row.badge_text = std::format(L"{}%", pct);
                const double done_mb = static_cast<double>(ocr_snap.bytes_downloaded) / (1024.0 * 1024.0);
                const double tot_mb = static_cast<double>((std::max)(ocr_snap.bytes_total, 1ULL)) / (1024.0 * 1024.0);
                ocr_row.subtitle = I18n::IsEnglish()
                    ? std::format(L"Downloading ({}/{}): {:.1f} / {:.1f} MB",
                        ocr_snap.current_file_index, ocr_snap.total_files, done_mb, tot_mb)
                    : ZhUiStr(std::format(L"下载中 ({}/{}): {:.1f} / {:.1f} MB",
                        ocr_snap.current_file_index, ocr_snap.total_files, done_mb, tot_mb));
            }
        } else if (models_installed) {
            ocr_row.enabled = true;
            ocr_row.toggle_on = app_cfg.screen_capture_plugin.use_enhanced_ocr;
            ocr_row.badge_text = ocr_row.toggle_on
                ? L"PP-OCRv5"
                : std::wstring(TrZhEn(L"已下载", L"Downloaded"));
            ocr_row.subtitle = ocr_row.toggle_on
                ? std::wstring(TrZhEn(L"当前使用 PP-OCRv5 离线引擎，准确率更高", L"Using PP-OCRv5 offline engine"))
                : std::wstring(TrZhEn(L"当前使用系统自带识别", L"Using built-in Windows OCR"));
            ocr_row.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.use_enhanced_ocr = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
        } else {
            ocr_row.enabled = true;
            ocr_row.toggle_on = false;
            if (ocr_snap.state == os::OcrDownloadState::Failed && !ocr_snap.error_message.empty()) {
                ocr_row.badge_text = std::wstring(TrZhEn(L"失败", L"Failed"));
                ocr_row.subtitle = std::wstring(TrZhEn(
                    L"下载失败，重新开启可重试",
                    L"Download failed, toggle to retry"));
            } else {
                ocr_row.subtitle = std::wstring(TrZhEn(
                    L"相比系统默认识别准确率更高，开启后需下载离线模型（约 20.5 MB）",
                    L"Higher accuracy than built-in OCR; downloads offline models (~20.5 MB)"));
            }
            ocr_row.on_toggle = [this](bool on) {
                if (on && owner_) {
                    owner_->StartEnhancedOcrDownload();
                }
            };
        }
        if (is_downloading) {
            InlineActionBtn cancel_btn{};
            cancel_btn.label = std::wstring(TrZhEn(L"取消下载", L"Cancel"));
            cancel_btn.icon = core::FluentIconGlyph::Cancel;
            cancel_btn.on_click = [this](const RectI&) {
                os::OcrModelManager::Instance().CancelDownload();
            };
            ocr_row.buttons.push_back(std::move(cancel_btn));
        } else if (models_installed) {
            const double size_mb =
                static_cast<double>(ocr_mgr.QueryInstalledBytes()) / (1024.0 * 1024.0);
            InlineActionBtn remove_btn{};
            remove_btn.icon = core::FluentIconGlyph::Delete;
            remove_btn.danger = true;
            remove_btn.tooltip = I18n::IsEnglish()
                ? std::format(L"Remove offline models ({:.1f} MB)", size_mb)
                : ZhUiStr(std::format(L"删除离线模型 ({:.1f} MB)", size_mb));
            remove_btn.on_click = [this](const RectI&) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                if (cfg.screen_capture_plugin.use_enhanced_ocr) {
                    cfg.screen_capture_plugin.use_enhanced_ocr = false;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                }
                if (os::OcrModelManager::Instance().DeleteModels()) {
                    owner_->ocr_download_snapshot_ = os::OcrModelManager::Instance().GetSnapshot();
                    owner_->ShowToastInfo(std::wstring(TrZhEn(
                        L"已删除离线模型，已切回系统 OCR",
                        L"Removed offline models; switched back to system OCR")));
                    RebuildRows();
                }
            };
            ocr_row.buttons.push_back(std::move(remove_btn));
        }
        rows_.push_back(std::move(ocr_row));
    }
}

void SettingsDialogWindow::SettingsRootWidget::BuildLiteShellTab(const core::AppConfig& app_cfg) {
    // Group 1: General (LiteShell UI Language)
    {
        AddSectionHeader(std::wstring(TrZhEn(L"常规", L"General")));

        SettingRow r{};
        r.kind = RowKind::Segmented;
        r.title = std::wstring(TrZhEn(L"界面语言", L"Interface language"));
        r.subtitle = std::wstring(TrZhEn(
            L"仅影响 LiteShell 界面",
            L"LiteShell UI only"));
        r.height_dip = kCardRowTallHeightDip;
        r.segments = {L"简体中文", L"繁體中文", L"English"};
        const Language cur_lang = ParseLanguageCode(app_cfg.general.language);
        r.active_segment = (cur_lang == Language::ZhTW) ? 1 : ((cur_lang == Language::EnUS) ? 2 : 0);
        r.on_segment_selected = [this](size_t idx) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.general.language = (idx == 1) ? "zh-TW" : ((idx == 2) ? "en-US" : "zh-CN");
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // Built-in tools (Launcher, Clipboard, Screenshots, Screen recording, OCR) right after General
    BuildLauncherTab(app_cfg);

    // Group 2: Updates
    updates_section_row_index_ = rows_.size();
    AddSectionHeader(std::wstring(TrZhEn(L"更新", L"Updates")));

    // 1. Version & Check / Download / Install
    {
        const UpdateSnapshot& upd = owner_->update_snapshot_;
        const std::string cur_ver_utf8 = !upd.current_version.empty()
            ? upd.current_version
            : UpdateService::GetCurrentVersionString();
        const std::wstring cur_ver_w = os::FileSystemUtils::Utf8ToWide(cur_ver_utf8);
        const std::wstring latest_ver_w = os::FileSystemUtils::Utf8ToWide(upd.latest_version);
        const bool has_active_ignored_ver =
            !app_cfg.general.ignored_update_version.empty() &&
            UpdateService::IsNewerVersion(app_cfg.general.ignored_update_version, cur_ver_utf8);
        const std::wstring ignored_ver_w = has_active_ignored_ver
            ? os::FileSystemUtils::Utf8ToWide(app_cfg.general.ignored_update_version)
            : std::wstring{};
        const bool is_latest_ignored =
            has_active_ignored_ver &&
            !upd.latest_version.empty() &&
            app_cfg.general.ignored_update_version == upd.latest_version;

        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::format(L"LiteShell v{}", cur_ver_w);
        r.height_dip = kCardRowTallHeightDip;
        r.exclude_from_unified_width = true;

        switch (upd.state) {
            case UpdateState::Checking: {
                r.subtitle = std::wstring(TrZhEn(L"正在检查更新...", L"Checking for updates..."));
                InlineActionBtn btn{};
                btn.label = std::wstring(TrZhEn(L"检查中...", L"Checking..."));
                btn.icon = core::FluentIconGlyph::Refresh;
                btn.enabled = false;
                r.buttons.push_back(std::move(btn));
                break;
            }

            case UpdateState::UpToDate: {
                r.subtitle = std::wstring(TrZhEn(L"当前已是最新版本", L"You're up to date"));
                InlineActionBtn btn{};
                btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                btn.icon = core::FluentIconGlyph::Refresh;
                btn.on_click = [this](const RectI&) {
                    if (owner_ && owner_->update_service_) {
                        owner_->update_service_->CheckForUpdatesAsync(false);
                    }
                };
                r.buttons.push_back(std::move(btn));
                break;
            }

            case UpdateState::Available: {
                if (is_latest_ignored) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Skipped notifications for v{}", latest_ver_w)
                        : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", latest_ver_w));

                    InlineActionBtn unignore_btn{};
                    unignore_btn.label = std::wstring(TrZhEn(L"恢复提醒", L"Unignore"));
                    unignore_btn.on_click = [this](const RectI&) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        cfg.general.ignored_update_version.clear();
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    };
                    r.buttons.push_back(std::move(unignore_btn));

                    InlineActionBtn check_btn{};
                    check_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                    check_btn.icon = core::FluentIconGlyph::Refresh;
                    check_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(check_btn));
                } else {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"New version v{} is available", latest_ver_w)
                        : ZhUiStr(std::format(L"发现新版本 v{}，点击下载更新", latest_ver_w));

                    InlineActionBtn refresh_btn{};
                    refresh_btn.icon = core::FluentIconGlyph::Refresh;
                    refresh_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(refresh_btn));

                    InlineActionBtn skip_btn{};
                    skip_btn.label = std::wstring(TrZhEn(L"忽略此版本", L"Skip"));
                    const std::string ver_to_ignore = upd.latest_version;
                    skip_btn.on_click = [this, ver_to_ignore](const RectI&) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        cfg.general.ignored_update_version = ver_to_ignore;
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    };
                    r.buttons.push_back(std::move(skip_btn));

                    InlineActionBtn upd_btn{};
                    upd_btn.label = I18n::IsEnglish()
                        ? std::format(L"Update {}", latest_ver_w)
                        : ZhUiStr(std::format(L"更新 {}", latest_ver_w));
                    upd_btn.icon = core::FluentIconGlyph::Download;
                    upd_btn.accent = true;
                    upd_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->StartDownloadAsync();
                        }
                    };
                    r.buttons.push_back(std::move(upd_btn));
                }
                break;
            }

            case UpdateState::Downloading: {
                r.height_dip = kCardRowTallHeightDip + 6.0f;
                const double dl_mb = static_cast<double>(upd.downloaded_bytes) / (1024.0 * 1024.0);
                if (upd.total_bytes > 0) {
                    const float ratio = std::clamp(
                        static_cast<float>(upd.downloaded_bytes) / static_cast<float>(upd.total_bytes),
                        0.0f,
                        1.0f);
                    const int pct = static_cast<int>(std::lround(ratio * 100.0f));
                    const double tot_mb = static_cast<double>(upd.total_bytes) / (1024.0 * 1024.0);
                    r.progress_ratio = ratio;
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Downloading v{} · {}% ({:.1f} / {:.1f} MB)", latest_ver_w, pct, dl_mb, tot_mb)
                        : ZhUiStr(std::format(L"正在下载 v{} · {}% ({:.1f} / {:.1f} MB)", latest_ver_w, pct, dl_mb, tot_mb));
                } else {
                    r.progress_ratio = 0.0f;
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Downloading v{} · {:.1f} MB", latest_ver_w, dl_mb)
                        : ZhUiStr(std::format(L"正在下载 v{} · {:.1f} MB", latest_ver_w, dl_mb));
                }

                InlineActionBtn cancel_btn{};
                cancel_btn.label = std::wstring(Tr(StringId::RunDialogCancel));
                cancel_btn.icon = core::FluentIconGlyph::Cancel;
                cancel_btn.on_click = [this](const RectI&) {
                    if (owner_ && owner_->update_service_) {
                        owner_->update_service_->CancelDownload();
                    }
                };
                r.buttons.push_back(std::move(cancel_btn));
                break;
            }

            case UpdateState::Extracting: {
                r.height_dip = kCardRowTallHeightDip + 6.0f;
                r.progress_ratio = 1.0f;
                r.subtitle = std::wstring(TrZhEn(
                    L"正在校验更新包签名...",
                    L"Verifying update package signature..."));

                InlineActionBtn cancel_btn{};
                cancel_btn.label = std::wstring(Tr(StringId::RunDialogCancel));
                cancel_btn.icon = core::FluentIconGlyph::Cancel;
                cancel_btn.on_click = [this](const RectI&) {
                    if (owner_ && owner_->update_service_) {
                        owner_->update_service_->CancelDownload();
                    }
                };
                r.buttons.push_back(std::move(cancel_btn));
                break;
            }

            case UpdateState::ReadyToDeploy: {
                if (is_latest_ignored) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Skipped notifications for v{}", latest_ver_w)
                        : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", latest_ver_w));

                    InlineActionBtn unignore_btn{};
                    unignore_btn.label = std::wstring(TrZhEn(L"恢复提醒", L"Unignore"));
                    unignore_btn.on_click = [this](const RectI&) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        cfg.general.ignored_update_version.clear();
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    };
                    r.buttons.push_back(std::move(unignore_btn));

                    InlineActionBtn check_btn{};
                    check_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                    check_btn.icon = core::FluentIconGlyph::Refresh;
                    check_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(check_btn));
                } else {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"v{} is ready to install", latest_ver_w)
                        : ZhUiStr(std::format(L"v{} 已准备就绪，点击立即更新", latest_ver_w));

                    InlineActionBtn refresh_btn{};
                    refresh_btn.icon = core::FluentIconGlyph::Refresh;
                    refresh_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(refresh_btn));

                    InlineActionBtn del_btn{};
                    del_btn.icon = core::FluentIconGlyph::Delete;
                    del_btn.danger = true;
                    del_btn.on_click = [this, latest_ver_w](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->DeleteDownloadedUpdateAsync();
                            owner_->ShowToastInfo(I18n::IsEnglish()
                                ? std::format(L"Removed downloaded v{} package", latest_ver_w)
                                : ZhUiStr(std::format(L"已删除 v{} 更新包", latest_ver_w)));
                        }
                    };
                    r.buttons.push_back(std::move(del_btn));

                    InlineActionBtn deploy_btn{};
                    deploy_btn.label = std::wstring(TrZhEn(L"立即更新", L"Install now"));
                    deploy_btn.icon = core::FluentIconGlyph::CheckMark;
                    deploy_btn.accent = true;
                    deploy_btn.on_click = [this](const RectI&) {
                        if (owner_) {
                            SetColorPickerInputsVisible(false);
                            owner_->SetActiveModal(OverlayModalKind::UpdateDeployConfirm);
                            Invalidate();
                        }
                    };
                    r.buttons.push_back(std::move(deploy_btn));
                }
                break;
            }

            case UpdateState::Error: {
                switch (upd.error) {
                    case UpdateErrorKind::RateLimited:
                        r.subtitle = std::wstring(TrZhEn(
                            L"请求过于频繁，请稍后重试",
                            L"Too many requests, please try again later"));
                        break;
                    case UpdateErrorKind::NoMatchingAsset:
                        r.subtitle = std::wstring(TrZhEn(
                            L"未找到适用于当前系统的更新包",
                            L"No matching package for this architecture"));
                        break;
                    case UpdateErrorKind::DownloadFailed:
                        r.subtitle = std::wstring(TrZhEn(
                            L"更新包下载失败，请重试",
                            L"Failed to download update package"));
                        break;
                    case UpdateErrorKind::ChecksumMismatch:
                        r.subtitle = std::wstring(TrZhEn(
                            L"安装包校验失败，请重试",
                            L"Package verification failed, please retry"));
                        break;
                    case UpdateErrorKind::ExtractFailed:
                        r.subtitle = std::wstring(TrZhEn(
                            L"更新包解压失败，请重试",
                            L"Failed to extract update package"));
                        break;
                    case UpdateErrorKind::DeployScriptMissing:
                        r.subtitle = std::wstring(TrZhEn(
                            L"更新包不完整，请重新下载",
                            L"Update package is incomplete, please download again"));
                        break;
                    case UpdateErrorKind::DeployLaunchFailed:
                        r.subtitle = std::wstring(TrZhEn(
                            L"无法启动更新程序，请重试",
                            L"Failed to start update installer"));
                        break;
                    case UpdateErrorKind::NetworkFailed:
                    default:
                        r.subtitle = std::wstring(TrZhEn(
                            L"检查更新失败，请检查网络连接",
                            L"Failed to check for updates"));
                        break;
                }

                if (!upd.download_url.empty()) {
                    InlineActionBtn retry_dl_btn{};
                    retry_dl_btn.label = std::wstring(TrZhEn(L"重试下载", L"Retry download"));
                    retry_dl_btn.icon = core::FluentIconGlyph::Download;
                    retry_dl_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->StartDownloadAsync();
                        }
                    };
                    r.buttons.push_back(std::move(retry_dl_btn));
                } else {
                    InlineActionBtn retry_btn{};
                    retry_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                    retry_btn.icon = core::FluentIconGlyph::Refresh;
                    retry_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(retry_btn));
                }
                break;
            }

            case UpdateState::Idle:
            default: {
                if (!ignored_ver_w.empty()) {
                    r.subtitle = I18n::IsEnglish()
                        ? std::format(L"Skipped notifications for v{}", ignored_ver_w)
                        : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", ignored_ver_w));
                } else {
                    r.height_dip = kCardRowCompactHeightDip;
                }

                if (!ignored_ver_w.empty()) {
                    InlineActionBtn unignore_btn{};
                    unignore_btn.label = std::wstring(TrZhEn(L"恢复提醒", L"Unignore"));
                    unignore_btn.on_click = [this](const RectI&) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        cfg.general.ignored_update_version.clear();
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    };
                    r.buttons.push_back(std::move(unignore_btn));
                }

                InlineActionBtn btn{};
                btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                btn.icon = core::FluentIconGlyph::Refresh;
                btn.on_click = [this](const RectI&) {
                    if (owner_ && owner_->update_service_) {
                        owner_->update_service_->CheckForUpdatesAsync(false);
                    }
                };
                r.buttons.push_back(std::move(btn));
                break;
            }
        }

        const std::string& localized_notes = I18n::IsEnglish()
            ? (!upd.release_notes_en.empty() ? upd.release_notes_en : upd.release_notes_zh)
            : (!upd.release_notes_zh.empty() ? upd.release_notes_zh : upd.release_notes_en);
        const bool show_update_details =
            !is_latest_ignored &&
            !(upd.state == UpdateState::Idle && has_active_ignored_ver) &&
            (upd.state == UpdateState::Idle ||
             upd.state == UpdateState::Checking ||
             upd.state == UpdateState::UpToDate ||
             upd.state == UpdateState::Available ||
             upd.state == UpdateState::Downloading ||
             upd.state == UpdateState::Extracting ||
             upd.state == UpdateState::ReadyToDeploy) &&
            (!localized_notes.empty() || !upd.release_url.empty());
        if (show_update_details) {
            r.header_button_count = r.buttons.size();
            r.detail_text = !localized_notes.empty()
                ? ZhUiStr(os::FileSystemUtils::Utf8ToWide(localized_notes))
                : std::wstring(TrZhEn(
                      L"此版本未附带简要说明，可在 GitHub 查看完整变更。",
                      L"No summary provided; view full release notes on GitHub."));
            r.detail_expanded = update_notes_expanded_;
            r.detail_collapsed_lines = 3;

            InlineActionBtn toggle_btn{};
            toggle_btn.label = update_notes_expanded_
                ? std::wstring(TrZhEn(L"收起", L"Show less"))
                : std::wstring(TrZhEn(L"展开全部", L"Show more"));
            toggle_btn.icon = update_notes_expanded_
                ? core::FluentIconGlyph::ChevronUp
                : core::FluentIconGlyph::ChevronDown;
            toggle_btn.text_link = true;
            toggle_btn.hide_when_detail_fits = true;
            toggle_btn.on_click = [this](const RectI&) {
                update_notes_expanded_ = !update_notes_expanded_;
                RebuildRows();
            };
            r.buttons.push_back(std::move(toggle_btn));

            if (!upd.release_url.empty()) {
                const std::wstring url_w = os::FileSystemUtils::Utf8ToWide(upd.release_url);
                InlineActionBtn gh_btn{};
                gh_btn.label = std::wstring(TrZhEn(L"在 GitHub 查看", L"View on GitHub"));
                gh_btn.icon = core::FluentIconGlyph::OpenInNewWindow;
                gh_btn.text_link = true;
                gh_btn.on_click = [url_w](const RectI&) {
                    os::ProcessLauncher::OpenUriAsync(url_w);
                };
                r.buttons.push_back(std::move(gh_btn));
            }
        }

        rows_.push_back(std::move(r));
    }

    // 2. Auto-check updates at startup
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"启动时自动检查更新", L"Check for updates at startup"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = app_cfg.general.auto_check_updates;
        r.on_toggle = [this](bool on) {
            if (!owner_ || !owner_->ctx_.configCenter) return;
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.general.auto_check_updates = on;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        rows_.push_back(std::move(r));
    }

    // Group 3: Maintenance
    AddSectionHeader(std::wstring(TrZhEn(L"维护", L"Maintenance")));

    // 1. Restart LiteShell
    {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"重启 LiteShell", L"Restart LiteShell"));
        r.subtitle = std::wstring(TrZhEn(
            L"不影响已打开的应用 · Ctrl+Alt+Shift+R",
            L"Open apps remain unaffected · Ctrl+Alt+Shift+R"));
        r.height_dip = kCardRowTallHeightDip;

        InlineActionBtn restart_btn{};
        restart_btn.label = std::wstring(TrZhEn(L"立即重启", L"Restart"));
        restart_btn.icon = core::FluentIconGlyph::Restart;
        restart_btn.on_click = [this](const RectI&) {
            if (owner_) owner_->RequestHostRestart();
        };
        r.buttons.push_back(std::move(restart_btn));
        rows_.push_back(std::move(r));
    }

    // 2. Exit LiteShell (fallback to Windows Explorer without uninstalling)
    {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"退出 LiteShell", L"Exit LiteShell"));
        r.subtitle = std::wstring(TrZhEn(
            L"切回 Windows 默认桌面，不卸载 · Ctrl+Alt+Shift+E",
            L"Switch back to Windows Explorer without uninstalling · Ctrl+Alt+Shift+E"));
        r.height_dip = kCardRowTallHeightDip;

        InlineActionBtn exit_btn{};
        exit_btn.label = std::wstring(TrZhEn(L"退出", L"Exit"));
        exit_btn.icon = core::FluentIconGlyph::SignOut;
        exit_btn.on_click = [this](const RectI&) {
            if (owner_) {
                SetColorPickerInputsVisible(false);
                owner_->SetActiveModal(OverlayModalKind::ExitLiteShellConfirm);
                Invalidate();
            }
        };
        r.buttons.push_back(std::move(exit_btn));
        rows_.push_back(std::move(r));
    }

    // 2. Restore Default Settings (promoted from Diagnostics for discoverability)
    {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"恢复默认设置", L"Restore default settings"));
        r.subtitle = std::wstring(TrZhEn(
            L"保留壁纸与固定项",
            L"Keeps wallpaper and pinned items"));
        r.height_dip = kCardRowTallHeightDip;

        InlineActionBtn reset_btn{};
        reset_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Reset"));
        reset_btn.icon = core::FluentIconGlyph::History;
        reset_btn.on_click = [this](const RectI&) {
            if (owner_) {
                SetColorPickerInputsVisible(false);
                owner_->SetActiveModal(OverlayModalKind::RestoreDefaultsConfirm);
                Invalidate();
            }
        };
        r.buttons.push_back(std::move(reset_btn));
        rows_.push_back(std::move(r));
    }

    // 3. Uninstall LiteShell
    {
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.title = std::wstring(TrZhEn(L"卸载 LiteShell", L"Uninstall LiteShell"));
        r.height_dip = kCardRowCompactHeightDip;

        InlineActionBtn uninst_btn{};
        uninst_btn.label = std::wstring(TrZhEn(L"卸载", L"Uninstall"));
        uninst_btn.icon = core::FluentIconGlyph::Delete;
        uninst_btn.danger = true;
        uninst_btn.on_click = [this](const RectI&) {
            if (owner_) {
                SetColorPickerInputsVisible(false);
                owner_->keep_user_config_ = false;
                owner_->SetActiveModal(OverlayModalKind::UninstallConfirm);
                Invalidate();
            }
        };
        r.buttons.push_back(std::move(uninst_btn));
        rows_.push_back(std::move(r));
    }

    // Group 4: Diagnostics & advanced (collapsed by default)
    {
        SettingRow r{};
        r.kind = RowKind::Disclosure;
        r.title = std::wstring(TrZhEn(L"诊断与高级", L"Diagnostics & advanced"));
        r.height_dip = kCardRowCompactHeightDip;
        r.toggle_on = owner_->system_advanced_expanded_;
        r.on_toggle = [this](bool expanded) {
            if (!owner_) return;
            owner_->system_advanced_expanded_ = expanded;
            RebuildRows();
        };
        rows_.push_back(std::move(r));
    }

    if (owner_->system_advanced_expanded_) {
        const std::wstring cfg_dir_str =
            (owner_->ctx_.configCenter != nullptr)
                ? owner_->ctx_.configCenter->GetConfigDir().wstring()
                : std::wstring{};

        // Config Folder
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.is_child_row = true;
            r.title = std::wstring(TrZhEn(L"配置文件目录", L"Configuration folder"));
            r.subtitle = cfg_dir_str;
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn open_dir_btn{};
            open_dir_btn.label = std::wstring(TrZhEn(L"打开目录", L"Open folder"));
            open_dir_btn.icon = core::FluentIconGlyph::FolderOpen;
            open_dir_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenConfigFolderInFileManager();
            };
            r.buttons.push_back(std::move(open_dir_btn));
            rows_.push_back(std::move(r));
        }

        // Log Level
        {
            const LogLevel cur_level = ParseLogLevel(app_cfg.general.log_level);
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.is_child_row = true;
            r.title = std::wstring(TrZhEn(L"诊断日志级别", L"Diagnostic log level"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = std::wstring(FormatLogLevelLabel(cur_level));
            combo.dropdown_chevron = true;
            combo.on_click = [this, cur_level](const RectI& anchor_px) {
                ShowLogLevelDropdownMenu(cur_level, anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // Logs & Crash Dumps Folder + Clear
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.is_child_row = true;
            r.title = std::wstring(TrZhEn(L"日志与崩溃报告", L"Logs & crash reports"));
            r.subtitle = Logger::ResolveLogsDirectory();
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn clear_btn{};
            clear_btn.label = std::wstring(TrZhEn(L"清空日志", L"Clear"));
            clear_btn.icon = core::FluentIconGlyph::Delete;
            clear_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->ClearLogsAndDumpsWithToast();
            };
            r.buttons.push_back(std::move(clear_btn));

            InlineActionBtn open_logs_btn{};
            open_logs_btn.label = std::wstring(TrZhEn(L"打开目录", L"Open folder"));
            open_logs_btn.icon = core::FluentIconGlyph::FolderOpen;
            open_logs_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenLogsFolderInFileManager();
            };
            r.buttons.push_back(std::move(open_logs_btn));
            rows_.push_back(std::move(r));
        }

        // One-Click Export Diagnostic Bundle (ZIP)
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.is_child_row = true;
            r.title = std::wstring(TrZhEn(L"导出诊断包", L"Export diagnostic bundle"));
            r.subtitle = std::wstring(TrZhEn(
                L"一键打包日志、崩溃列表、脱敏配置与系统/GPU 信息为 ZIP",
                L"Pack logs, dump list, sanitized config & system/GPU info into a ZIP"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn export_btn{};
            export_btn.label = std::wstring(TrZhEn(L"导出 ZIP", L"Export ZIP"));
            export_btn.icon = core::FluentIconGlyph::ZipFolder;
            export_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->ExportDiagnosticBundleWithToast();
            };
            r.buttons.push_back(std::move(export_btn));
            rows_.push_back(std::move(r));
        }
    }
}

std::wstring_view SettingsDialogWindow::SettingsRootWidget::FormatLogLevelLabel(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Off:   return TrZhEn(L"关闭", L"Off");
        case LogLevel::Error: return TrZhEn(L"仅错误", L"Error");
        case LogLevel::Warn:  return TrZhEn(L"警告", L"Warn");
        case LogLevel::Debug: return TrZhEn(L"调试", L"Debug");
        case LogLevel::Info:
        default:              return TrZhEn(L"信息 (默认)", L"Info (Default)");
    }
}

void SettingsDialogWindow::SettingsRootWidget::ShowLogLevelDropdownMenu(LogLevel current_level, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    static constexpr std::array<LogLevel, 5> kLevels = {
        LogLevel::Off,
        LogLevel::Error,
        LogLevel::Warn,
        LogLevel::Info,
        LogLevel::Debug,
    };

    std::vector<ui::PopupMenuItem> items;
    items.reserve(kLevels.size());
    auto alive = owner_->alive_token_;
    for (LogLevel lv : kLevels) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(FormatLogLevelLabel(lv));
        item.is_checked = (lv == current_level);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, lv]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.general.log_level = LogLevelToString(lv);
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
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

void SettingsDialogWindow::SettingsRootWidget::ShowDepthDropdownMenu(size_t root_idx, int32_t current_depth, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    std::vector<ui::PopupMenuItem> items;
    items.reserve(6);
    auto alive = owner_->alive_token_;
    for (int32_t d = 1; d <= 6; ++d) {
        ui::PopupMenuItem item{};
        item.label = I18n::IsEnglish()
            ? std::format(L"{} {}", d, d == 1 ? L"level (folder only)" : L"levels")
            : ZhUiStr(std::format(L"{} 层{}", d, d == 1 ? L"（仅当前目录）" : L""));
        item.is_checked = (d == current_depth);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, root_idx, d]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            auto roots = core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin);
            if (root_idx < roots.size()) {
                roots[root_idx].max_depth = d;
                cfg.launcher_plugin.scan_roots_customized = true;
                cfg.launcher_plugin.scan_roots = std::move(roots);
                cfg.launcher_plugin.custom_roots.clear();
                cfg.launcher_plugin.custom_paths.clear();
                cfg.launcher_plugin.disabled_default_sources.clear();
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            }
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

void SettingsDialogWindow::SettingsRootWidget::ShowClipboardLimitDropdownMenu(uint32_t current_limit, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    constexpr uint32_t kPresets[] = {0u, 50u, 100u, 200u, 500u};
    std::vector<ui::PopupMenuItem> items;
    items.reserve(std::size(kPresets));
    auto alive = owner_->alive_token_;
    for (uint32_t limit : kPresets) {
        ui::PopupMenuItem item{};
        item.label = FormatClipboardLimitLabel(limit);
        item.is_checked = (limit == current_limit);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, limit]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.clipboard_plugin.max_history_items = limit;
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

void SettingsDialogWindow::SettingsRootWidget::ShowRecordingGpuDropdownMenu(const std::string& current_gpu_id, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    if (!owner_->recording_gpus_loaded_ && !owner_->recording_gpus_loading_) {
        owner_->RefreshRecordingGpusAsync();
    }

    std::vector<ui::PopupMenuItem> items;
    items.reserve(owner_->recording_gpu_adapters_.size() + 1u);
    auto alive = owner_->alive_token_;

    {
        ui::PopupMenuItem auto_item{};
        auto_item.label = std::wstring(TrZhEn(L"自动", L"Auto"));
        auto_item.shortcut_hint = std::wstring(TrZhEn(L"跟随屏幕", L"Follow display"));
        auto_item.is_checked = current_gpu_id.empty();
        auto_item.is_radio_check = true;
        auto_item.on_invoke = [this, alive]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.screen_capture_plugin.record_gpu_id.clear();
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        items.push_back(std::move(auto_item));
    }

    for (const auto& gpu : owner_->recording_gpu_adapters_) {
        ui::PopupMenuItem item{};
        item.label = os::FormatGpuAdapterDisplayLabel(gpu);
        item.shortcut_hint = os::FormatGpuAdapterCodecsSummary(gpu);
        item.is_checked = (!current_gpu_id.empty() && gpu.id == current_gpu_id);
        item.is_radio_check = true;
        std::string chosen_id = gpu.id;
        item.on_invoke = [this, alive, chosen_id = std::move(chosen_id)]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                !owner_ || !owner_->ctx_.configCenter) {
                return;
            }
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.screen_capture_plugin.record_gpu_id = chosen_id;
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        };
        items.push_back(std::move(item));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.left, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
    placement.max_width_dip = 460.0f;
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::BrowseAndAddCustomScanFolder() {
    if (browse_modal_open_ || ctx_.configCenter == nullptr) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const std::wstring title(
        TrZhEn(L"选择启动器扫描目录 (支持 .lnk 与 .exe)", L"Select Launcher Scan Folder (.lnk & .exe)"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), true, title, {});
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    auto cfg = ctx_.configCenter->GetConfig();
    auto roots = core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin);
    for (const auto& existing : roots) {
        if (::_wcsicmp(existing.path.c_str(), picked->c_str()) == 0) {
            return;
        }
    }
    roots.push_back(core::LauncherCustomRoot{*picked, 2});
    cfg.launcher_plugin.scan_roots_customized = true;
    cfg.launcher_plugin.scan_roots = std::move(roots);
    cfg.launcher_plugin.custom_roots.clear();
    cfg.launcher_plugin.custom_paths.clear();
    cfg.launcher_plugin.disabled_default_sources.clear();
    (void)ctx_.configCenter->SaveConfig(cfg, true);
}

void SettingsDialogWindow::BrowseScreenCaptureSaveDir(bool is_record) {
    if (browse_modal_open_ || ctx_.configCenter == nullptr) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const auto cur_cfg = ctx_.configCenter->GetConfig().screen_capture_plugin;
    std::wstring initial_dir = is_record ? cur_cfg.record_save_dir : cur_cfg.snip_save_dir;
    if (initial_dir.empty()) {
        initial_dir = is_record
            ? QueryDefaultScreenRecordingsDirDisplay()
            : QueryDefaultScreenshotsDirDisplay();
    }

    const std::wstring title(is_record
        ? TrZhEn(L"选择录屏保存目录", L"Select Recording Save Folder")
        : TrZhEn(L"选择截图保存目录", L"Select Screenshot Save Folder"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), true, title, initial_dir);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    auto cfg = ctx_.configCenter->GetConfig();
    if (is_record) {
        cfg.screen_capture_plugin.record_save_dir = *picked;
    } else {
        cfg.screen_capture_plugin.snip_save_dir = *picked;
    }
    (void)ctx_.configCenter->SaveConfig(cfg, true);
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::OpenConfigFolderInFileManager() {
    if (ctx_.configCenter == nullptr || ctx_.eventBus == nullptr) {
        return;
    }
    events::RequestNavigateAndSelectEvent nav{};
    nav.folderOrVirtualPath = ctx_.configCenter->GetConfigDir().wstring();
    nav.forceNewWindow = false;
    nav.openInNewTab = true;
    ctx_.eventBus->Publish(nav);
}

void SettingsDialogWindow::OpenLogsFolderInFileManager() {
    if (ctx_.eventBus == nullptr) {
        return;
    }
    const std::wstring logs_dir = Logger::EnsureLogsDirectory();
    if (logs_dir.empty()) {
        return;
    }
    events::RequestNavigateAndSelectEvent nav{};
    nav.folderOrVirtualPath = logs_dir;
    nav.forceNewWindow = false;
    nav.openInNewTab = true;
    ctx_.eventBus->Publish(nav);
}

void SettingsDialogWindow::ClearLogsAndDumpsWithToast() {
    const ClearLogsResult res = Logger::Instance().ClearLogsAndDumps();
    if (res.removed_files == 0 && res.truncated_files == 0) {
        ShowToastInfo(std::wstring(TrZhEn(
            L"当前没有可清理的日志或转储文件",
            L"No logs or crash dumps to clear")));
        return;
    }

    std::wstring size_str;
    if (res.freed_bytes >= 1024ULL * 1024ULL) {
        size_str = std::format(L"{:.1f} MB", static_cast<double>(res.freed_bytes) / (1024.0 * 1024.0));
    } else if (res.freed_bytes >= 1024ULL) {
        size_str = std::format(L"{:.1f} KB", static_cast<double>(res.freed_bytes) / 1024.0);
    } else {
        size_str = std::format(L"{} B", res.freed_bytes);
    }

    ShowToastInfo(
        I18n::IsEnglish()
            ? std::format(L"Cleared logs and dumps (freed {})", size_str)
            : ZhUiStr(std::format(L"已清理日志与转储文件（释放 {}）", size_str)));
}

void SettingsDialogWindow::ExportDiagnosticBundleWithToast() {
    const flyouts::DiagnosticExportResult res =
        flyouts::ExportDiagnosticBundleZip(ctx_.configCenter, ctx_.renderEngine);
    if (!res.ok) {
        LS_LOG_WARN(
            "Diagnostics",
            "Diagnostic bundle export failed: {}",
            Logger::WideToUtf8(res.error_message));
        ShowToastInfo(std::wstring(TrZhEn(
            L"导出诊断包失败，请检查桌面写入权限",
            L"Failed to export diagnostic bundle")));
        return;
    }

    std::wstring size_str;
    if (res.total_bytes >= 1024ULL * 1024ULL) {
        size_str = std::format(L"{:.1f} MB", static_cast<double>(res.total_bytes) / (1024.0 * 1024.0));
    } else if (res.total_bytes >= 1024ULL) {
        size_str = std::format(L"{:.1f} KB", static_cast<double>(res.total_bytes) / 1024.0);
    } else {
        size_str = std::format(L"{} B", res.total_bytes);
    }

    ShowToastInfo(
        I18n::IsEnglish()
            ? std::format(L"Exported {} ({})", res.file_name, size_str)
            : ZhUiStr(std::format(L"已导出诊断包：{}（{}）", res.file_name, size_str)));

    if (ctx_.eventBus != nullptr && !res.folder_path.empty() && !res.zip_path.empty()) {
        events::RequestNavigateAndSelectEvent nav{};
        nav.folderOrVirtualPath = res.folder_path;
        nav.selectItemPaths.push_back(res.zip_path);
        nav.forceNewWindow = false;
        nav.openInNewTab = true;
        ctx_.eventBus->Publish(nav);
    }
}

void SettingsDialogWindow::ExecuteConfirmedRestoreDefaults() {
    SetActiveModal(OverlayModalKind::None);
    if (root_widget_) {
        root_widget_->SetColorPickerInputsVisible(false);
    }
    if (ctx_.configCenter == nullptr) {
        return;
    }

    const bool ok = ctx_.configCenter->RestoreDefaultConfigs(true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(true);
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }

    if (ok) {
        ShowToastInfo(std::wstring(TrZhEn(
            L"已恢复默认配置",
            L"Default configuration restored")));
    } else {
        ShowToastWarning(std::wstring(TrZhEn(
            L"恢复默认配置时部分文件写入失败",
            L"Failed to write some default configuration files")));
    }
}

void SettingsDialogWindow::RequestHostRestart() {
    HideDialog(true);
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestHostExitEvent{HostExitCode::RestartRequested});
    }
}

void SettingsDialogWindow::ExecuteConfirmedExitLiteShell() {
    SetActiveModal(OverlayModalKind::None);
    HideDialog(true);
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestHostExitEvent{HostExitCode::FallbackToExplorer});
    }
}

void SettingsDialogWindow::ExecuteConfirmedUninstall() {
    if (uninstall_launched_) {
        return;
    }

    const std::filesystem::path script_path = ResolveDeployedUninstallScriptPath();
    if (script_path.empty()) {
        if (mode_ == DialogMode::StandaloneUninstall) {
            HideDialog(true);
        } else {
            SetActiveModal(OverlayModalKind::None);
            if (root_widget_) {
                root_widget_->Invalidate();
            }
        }
        ShowToastWarning(std::wstring(TrZhEn(
            L"未在部署目录找到 Uninstall.ps1 卸载脚本",
            L"Uninstall.ps1 was not found in the deployment directory")));
        return;
    }

    uninstall_launched_ = true;
    const bool keep_cfg = keep_user_config_;
    HideDialog(true);

    wchar_t sys_dir_buf[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir_buf, MAX_PATH);
    const std::filesystem::path sys_dir =
        (sys_len > 0 && sys_len < MAX_PATH)
            ? std::filesystem::path(std::wstring_view(sys_dir_buf, sys_len))
            : std::filesystem::path(L"C:\\Windows\\System32");

    std::filesystem::path ps_exe = sys_dir / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    std::error_code ec;
    if (!std::filesystem::exists(ps_exe, ec)) {
        ps_exe = L"powershell.exe";
    }

    std::wstring args = L"-NoProfile -ExecutionPolicy Bypass -File \"";
    args += script_path.wstring();
    args += L"\"";
    if (keep_cfg) {
        args += L" -KeepUserConfig";
    }

    os::LaunchRequest req{};
    req.target = ps_exe.wstring();
    req.arguments = std::move(args);
    req.working_dir = sys_dir.wstring();
    req.kind = os::LaunchTargetKind::Win32App;
    req.show_cmd = SW_SHOWNORMAL;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

void SettingsDialogWindow::SetUpdateService(UpdateService* update_service) noexcept {
    update_service_ = update_service;
    if (update_service_ != nullptr) {
        update_snapshot_ = update_service_->GetSnapshot();
    }
}

void SettingsDialogWindow::OnUpdateStateChanged(const UpdateSnapshot& snapshot) {
    update_snapshot_ = snapshot;
    if (active_modal_ == OverlayModalKind::UpdateDeployConfirm &&
        snapshot.state != UpdateState::ReadyToDeploy) {
        SetActiveModal(OverlayModalKind::None);
    }
    if (is_visible_ && mode_ == DialogMode::FullSettings && active_tab_ == NavTab::LiteShell && root_widget_) {
        root_widget_->RebuildRows();
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
    }
}

void SettingsDialogWindow::StartEnhancedOcrDownload() {
    auto& mgr = os::OcrModelManager::Instance();
    if (!mgr.IsRuntimeAvailable()) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"缺少运行组件，无法启用增强识别",
            L"Required runtime is missing; cannot enable enhanced OCR")));
        return;
    }

    if (mgr.AreModelsInstalled()) {
        if (ctx_.configCenter) {
            auto cfg = ctx_.configCenter->GetConfig();
            cfg.screen_capture_plugin.use_enhanced_ocr = true;
            (void)ctx_.configCenter->SaveConfig(cfg, true);
        }
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        return;
    }

    auto alive = alive_token_;
    core::EventBus* bus = ctx_.eventBus;
    auto cb = [this, alive, bus](const os::OcrDownloadSnapshot& snap) {
        if (!bus || !alive || !alive->alive.load(std::memory_order_acquire)) {
            return;
        }
        bus->PostCallbackToMainThread([this, alive, snap]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }
            OnOcrDownloadProgressMainThread(snap);
        });
    };

    mgr.StartDownload(std::move(cb));
    ocr_download_snapshot_ = mgr.GetSnapshot();
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::OnOcrDownloadProgressMainThread(const os::OcrDownloadSnapshot& snap) {
    const auto prev_state = ocr_download_snapshot_.state;
    ocr_download_snapshot_ = snap;

    if (snap.state == os::OcrDownloadState::Ready && prev_state != os::OcrDownloadState::Ready) {
        if (ctx_.configCenter) {
            auto cfg = ctx_.configCenter->GetConfig();
            cfg.screen_capture_plugin.use_enhanced_ocr = true;
            (void)ctx_.configCenter->SaveConfig(cfg, true);
        }
        ShowToastInfo(std::wstring(TrZhEn(
            L"PP-OCRv5 离线引擎已下载并启用",
            L"PP-OCRv5 offline OCR engine downloaded and enabled")));
    } else if (snap.state == os::OcrDownloadState::Failed && prev_state != os::OcrDownloadState::Failed) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"PP-OCRv5 模型下载失败，当前继续使用系统 OCR",
            L"PP-OCRv5 download failed; continuing with system OCR")));
    } else if (snap.state == os::OcrDownloadState::Cancelled && prev_state != os::OcrDownloadState::Cancelled) {
        ShowToastInfo(std::wstring(TrZhEn(
            L"已取消模型下载",
            L"Model download cancelled")));
    }

    if (is_visible_ && mode_ == DialogMode::FullSettings && active_tab_ == NavTab::LiteShell && root_widget_) {
        root_widget_->RebuildRows();
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
    }
}

void SettingsDialogWindow::ExecuteConfirmedUpdateDeploy() {
    SetActiveModal(OverlayModalKind::None);
    if (update_service_ == nullptr) {
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        return;
    }

    if (update_service_->LaunchHotDeploy()) {
        HideDialog(true);
    } else {
        update_snapshot_ = update_service_->GetSnapshot();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        ShowToastWarning(std::wstring(TrZhEn(
            L"启动更新部署失败，请重新下载更新包",
            L"Failed to launch update deployment, please download again")));
    }
}

void SettingsDialogWindow::RefreshRecordingGpusAsync() {
    recording_gpus_loading_ = true;
    const uint64_t req_seq = ++recording_gpus_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            if (!os::OcrModelManager::Instance().GetCachedRuntimeAvailable().has_value()) {
                (void)os::OcrModelManager::Instance().IsRuntimeAvailable();
                bus->PostCallbackToMainThread([this, weak_alive, req_seq]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != recording_gpus_seq_) {
                        return;
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::LiteShell && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
            }
            std::vector<os::GpuAdapterOption> adapters = os::EnumerateEncodingGpuAdapters(true);
            const bool sw_hevc = os::HasSoftwareHevcEncoder();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, adapters = std::move(adapters), sw_hevc]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != recording_gpus_seq_) {
                        return;
                    }
                    recording_gpu_adapters_ = std::move(adapters);
                    recording_sw_hevc_supported_ = sw_hevc;
                    recording_gpus_loaded_ = true;
                    recording_gpus_loading_ = false;
                    recording_gpus_refreshed_at_ = std::chrono::steady_clock::now();
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::LiteShell && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        recording_gpu_adapters_ = os::EnumerateEncodingGpuAdapters(true);
        recording_sw_hevc_supported_ = os::HasSoftwareHevcEncoder();
        recording_gpus_loaded_ = true;
        recording_gpus_loading_ = false;
        recording_gpus_refreshed_at_ = std::chrono::steady_clock::now();
    }
}

} // namespace liteshell::modules
