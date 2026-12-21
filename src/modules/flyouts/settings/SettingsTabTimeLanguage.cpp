#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildLanguageAndInputSection() {
    if (!owner_->input_snapshot_loaded_) {
        owner_->RefreshTimeAndInputAsync(false);
    }
    // Windows Input Methods & Keyboards
    {
        std::vector<InlineActionBtn> lang_hdr_btns;
        InlineActionBtn add_kbd_btn{};
        add_kbd_btn.label = std::wstring(TrZhEn(L"添加输入法", L"Add input method"));
        add_kbd_btn.icon = core::FluentIconGlyph::Add;
        add_kbd_btn.on_click = [this](const RectI& anchor_px) {
            ShowAddInputProfileMenu(anchor_px);
        };
        lang_hdr_btns.push_back(std::move(add_kbd_btn));

        AddSectionHeader(
            std::wstring(TrZhEn(L"输入法与键盘", L"Input & keyboards")),
            std::move(lang_hdr_btns));
    }

    // 1. Collapsible Windows Input Methods & Keyboards list
    {
        const auto& inp = owner_->input_snapshot_;
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"已启用的输入法", L"Enabled input methods"));
            r.subtitle = FormatInputProfilesSummary(inp);
            r.toggle_on = input_profiles_expanded_;
            r.height_dip = kCardRowTallHeightDip;
            r.on_toggle = [this](bool next_val) {
                input_profiles_expanded_ = next_val;
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (input_profiles_expanded_) {
            if (inp.enabled_profiles.empty()) {
                SettingRow empty{};
                empty.kind = RowKind::EmptyHint;
                empty.is_child_row = true;
                empty.title = std::wstring(TrZhEn(
                    L"未检测到已启用的输入法或键盘",
                    L"No active input methods or keyboards found"));
                empty.height_dip = kCardRowCompactHeightDip;
                rows_.push_back(std::move(empty));
            } else {
                const bool can_remove = inp.enabled_profiles.size() > 1u;
                for (const auto& prof : inp.enabled_profiles) {
                    SettingRow pr{};
                    pr.kind = RowKind::ActionPair;
                    pr.is_child_row = true;
                    pr.exclude_from_unified_width = true;
                    pr.title = prof.display_name;
                    pr.subtitle = prof.language_name;
                    if (prof.is_default) {
                        pr.badge_text = std::wstring(TrZhEn(L"默认", L"Default"));
                    }
                    pr.height_dip = kCardRowTallHeightDip;

                    const std::wstring tip_id = prof.id;
                    const std::wstring tip_name = prof.display_name;

                    if (!prof.is_default) {
                        InlineActionBtn def_btn{};
                        def_btn.label = std::wstring(TrZhEn(L"设为默认", L"Set default"));
                        def_btn.on_click = [this, tip_id, tip_name](const RectI&) {
                            if (!owner_) return;
                            if (os::SetDefaultInputProfile(tip_id)) {
                                owner_->RefreshInputSnapshot();
                                owner_->ShowToastInfo(I18n::IsEnglish()
                                    ? std::format(L"Default input set to {}", tip_name)
                                    : ZhUiStr(std::format(L"已将 {} 设为默认输入法", tip_name)));
                            } else {
                                owner_->ShowToastWarning(std::wstring(TrZhEn(
                                    L"设置默认输入法失败", L"Failed to set default input")));
                            }
                        };
                        pr.buttons.push_back(std::move(def_btn));
                    }

                    if (can_remove) {
                        InlineActionBtn rm_btn{};
                        rm_btn.label = std::wstring(TrZhEn(L"移除", L"Remove"));
                        rm_btn.danger = true;
                        rm_btn.on_click = [this, tip_id, tip_name](const RectI&) {
                            if (!owner_) return;
                            if (os::RemoveInputProfile(tip_id)) {
                                owner_->RefreshInputSnapshot();
                                owner_->ShowToastInfo(I18n::IsEnglish()
                                    ? std::format(L"Removed {}", tip_name)
                                    : ZhUiStr(std::format(L"已移除 {}", tip_name)));
                            } else {
                                owner_->ShowToastWarning(std::wstring(TrZhEn(
                                    L"移除失败，至少需要保留一个输入法",
                                    L"Cannot remove the last remaining input method")));
                            }
                        };
                        pr.buttons.push_back(std::move(rm_btn));
                    }

                    rows_.push_back(std::move(pr));
                }
            }
        }

        // 3. Collapsible Advanced Input Options
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"高级输入选项", L"Advanced input options"));
            r.toggle_on = input_advanced_expanded_;
            r.height_dip = kCardRowCompactHeightDip;
            r.on_toggle = [this](bool next_val) {
                input_advanced_expanded_ = next_val;
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (input_advanced_expanded_) {
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"新建窗口默认输入法", L"Default input for new windows"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatInputOverrideLabel(inp);
                combo.dropdown_chevron = true;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowInputOverrideDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(
                    L"各应用窗口独立记忆输入法",
                    L"Separate input method per app window"));
                r.toggle_on = inp.per_app_input_method;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this](bool next_val) {
                    if (!owner_) return;
                    if (os::SetPerAppInputMethod(next_val)) {
                        owner_->RefreshInputSnapshot();
                    } else {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"更新窗口独立输入法设置失败",
                            L"Failed to update per-app input method setting")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.is_child_row = true;
                r.exclude_from_unified_width = true;
                r.title = std::wstring(TrZhEn(L"更多区域与输入设置", L"More language & region settings"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn adv_keys_btn{};
                adv_keys_btn.label = std::wstring(TrZhEn(L"切换快捷键", L"Input hotkeys"));
                adv_keys_btn.on_click = [](const RectI&) {
                    os::LaunchAdvancedKeySettings();
                };
                r.buttons.push_back(std::move(adv_keys_btn));

                InlineActionBtn region_btn{};
                region_btn.label = std::wstring(TrZhEn(L"区域与格式", L"Region & format"));
                region_btn.on_click = [](const RectI&) {
                    os::LaunchRegionSettings();
                };
                r.buttons.push_back(std::move(region_btn));

                rows_.push_back(std::move(r));
            }
        }

        // 4. Collapsible Microsoft Pinyin Settings (only when Pinyin is enabled)
        const auto& chs = inp.chs_ime;
        if (chs.pinyin_enabled) {
            auto add_chs_toggle = [this](
                std::wstring title,
                bool current_val,
                const wchar_t* reg_name) {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::move(title);
                r.toggle_on = current_val;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this, reg_name](bool next_val) {
                    if (!owner_) return;
                    if (os::SetChsImeDwordSetting(reg_name, next_val ? 1u : 0u)) {
                        owner_->RefreshInputSnapshot();
                    } else {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"保存微软拼音设置失败", L"Failed to save Microsoft Pinyin setting")));
                    }
                };
                rows_.push_back(std::move(r));
            };

            {
                SettingRow r{};
                r.kind = RowKind::Disclosure;
                r.title = std::wstring(TrZhEn(L"微软拼音", L"Microsoft Pinyin"));
                r.toggle_on = input_pinyin_expanded_;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this](bool next_val) {
                    input_pinyin_expanded_ = next_val;
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            if (input_pinyin_expanded_) {
                // Default mode (Chinese / English)
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"默认输入模式", L"Default input mode"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        std::wstring(TrZhEn(L"中文", L"Chinese")),
                        std::wstring(TrZhEn(L"英文", L"English")),
                    };
                    r.active_segment = chs.default_english_mode ? 1u : 0u;
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(L"Default Mode", idx == 1u ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                // Chinese/English switch key (Shift / Ctrl / None)
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"中/英文切换键", L"Chinese/English toggle key"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        L"Shift",
                        L"Ctrl",
                        std::wstring(TrZhEn(L"无", L"None")),
                    };
                    r.active_segment = static_cast<size_t>(chs.english_switch_key);
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(
                                L"English Switch Key", static_cast<uint32_t>(idx))) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                // Default character width (Half-width / Full-width)
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"默认字符宽度", L"Default character width"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        std::wstring(TrZhEn(L"半角", L"Half-width")),
                        std::wstring(TrZhEn(L"全角", L"Full-width")),
                    };
                    r.active_segment = chs.half_width_by_default ? 0u : 1u;
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        // HalfWidthInputModeByDefault: 1=Half-width, 0=Full-width
                        if (os::SetChsImeDwordSetting(
                                L"HalfWidthInputModeByDefault", idx == 0u ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                // Full/Half-width hotkey (Shift+Space)
                add_chs_toggle(
                    std::wstring(TrZhEn(
                        L"Shift + 空格 切换全/半角",
                        L"Shift + Space toggles full/half-width")),
                    chs.full_half_width_switch_key,
                    L"EnableFullHalfWidthSwitchKey");

                // Default punctuation in Chinese mode
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"中文模式默认标点", L"Default punctuation (Chinese)"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        std::wstring(TrZhEn(L"中文", L"Chinese")),
                        std::wstring(TrZhEn(L"英文", L"English")),
                    };
                    r.active_segment = chs.english_punctuation_in_chinese ? 1u : 0u;
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(
                                L"UseEnglishPunctuationsInChineseInputMode", idx == 1u ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                // Chinese/English punctuation toggle hotkey (Ctrl+.)
                add_chs_toggle(
                    std::wstring(TrZhEn(
                        L"Ctrl + . 切换中/英文标点",
                        L"Ctrl + . toggles punctuation")),
                    chs.punctuation_switch_key,
                    L"EnableChineseEnglishPunctuationSwitch");

                // Simplified / Traditional output
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"简繁体输出", L"Simplified / Traditional"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        std::wstring(TrZhEn(L"简体", L"Simplified")),
                        std::wstring(TrZhEn(L"繁体", L"Traditional")),
                    };
                    r.active_segment = chs.traditional_output ? 1u : 0u;
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(L"Output CharSet", idx == 1u ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                // Simplified/Traditional hotkey (Ctrl+Shift+F)
                add_chs_toggle(
                    std::wstring(TrZhEn(
                        L"Ctrl + Shift + F 切换简/繁体",
                        L"Ctrl + Shift + F toggles Simp/Trad")),
                    chs.simp_trad_switch_key,
                    L"EnableSimplifiedTraditionalOutputSwitch");

                // Full Pinyin vs Double Pinyin
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"拼音模式", L"Pinyin mode"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        std::wstring(TrZhEn(L"全拼", L"Full Pinyin")),
                        std::wstring(TrZhEn(L"双拼", L"Double Pinyin")),
                    };
                    r.active_segment = chs.double_pinyin_enabled ? 1u : 0u;
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(L"Enable Double Pinyin", idx == 1u ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                if (chs.double_pinyin_enabled) {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"双拼方案", L"Double Pinyin scheme"));
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = std::wstring(FormatDoublePinyinSchemeLabel(chs.double_pinyin_scheme));
                    combo.dropdown_chevron = true;
                    combo.on_click = [this](const RectI& anchor_px) {
                        ShowDoublePinyinSchemeDropdownMenu(anchor_px);
                    };
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }

                // Candidate count (3..9)
                {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"候选词数量", L"Candidate count"));
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = I18n::IsEnglish()
                        ? std::format(L"{}", chs.pinyin_max_candidates)
                        : ZhUiStr(std::format(L"{} 个", chs.pinyin_max_candidates));
                    combo.dropdown_chevron = true;
                    combo.on_click = [this](const RectI& anchor_px) {
                        ShowChsMaxCandidatesDropdownMenu(false, anchor_px);
                    };
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }

                add_chs_toggle(
                    std::wstring(TrZhEn(L"模糊拼音", L"Fuzzy Pinyin")),
                    chs.fuzzy_pinyin_enabled,
                    L"Enable Fuzzy Input");

                add_chs_toggle(
                    std::wstring(TrZhEn(L"云候选词", L"Cloud suggestions")),
                    chs.cloud_candidate_enabled,
                    L"Enable Cloud Candidate");

                add_chs_toggle(
                    std::wstring(TrZhEn(L"动态词频调整", L"Dynamic candidate ranking")),
                    chs.dynamic_ranking_enabled,
                    L"Enable Dynamic Candidate Ranking");

                add_chs_toggle(
                    std::wstring(TrZhEn(L"自动学习新词", L"Learn typed words")),
                    chs.self_learning_enabled,
                    L"Enable Self-learning");

                add_chs_toggle(
                    std::wstring(TrZhEn(L"拼音自动纠错", L"Auto-correct Pinyin")),
                    chs.auto_correction_enabled,
                    L"Enable Auto Correction");
            }
        }

        // 5. Collapsible Microsoft Wubi Settings (only when Wubi is enabled)
        if (chs.wubi_enabled) {
            {
                SettingRow r{};
                r.kind = RowKind::Disclosure;
                r.title = std::wstring(TrZhEn(L"微软五笔", L"Microsoft Wubi"));
                r.toggle_on = input_wubi_expanded_;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this](bool next_val) {
                    input_wubi_expanded_ = next_val;
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            if (input_wubi_expanded_) {
                {
                    SettingRow r{};
                    r.kind = RowKind::Segmented;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"中/英文切换键", L"Chinese/English toggle key"));
                    r.height_dip = kCardRowCompactHeightDip;
                    r.segments = {
                        L"Shift",
                        L"Ctrl",
                        std::wstring(TrZhEn(L"无", L"None")),
                    };
                    r.active_segment = static_cast<size_t>(chs.wubi_english_switch_key);
                    r.on_segment_selected = [this](size_t idx) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(
                                L"Wubi English Switch Key", static_cast<uint32_t>(idx))) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                auto add_wubi_toggle = [this](
                    std::wstring title,
                    bool current_val,
                    const wchar_t* reg_name) {
                    SettingRow r{};
                    r.kind = RowKind::Toggle;
                    r.is_child_row = true;
                    r.title = std::move(title);
                    r.toggle_on = current_val;
                    r.height_dip = kCardRowCompactHeightDip;
                    r.on_toggle = [this, reg_name](bool next_val) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(reg_name, next_val ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        }
                    };
                    rows_.push_back(std::move(r));
                };

                add_wubi_toggle(
                    std::wstring(TrZhEn(L"五笔拼音混输", L"Wubi + Pinyin mixed input")),
                    chs.wubi_pinyin_mix,
                    L"PinyinMixEnable");
                add_wubi_toggle(
                    std::wstring(TrZhEn(L"仅单字候选", L"Single-character candidates only")),
                    chs.wubi_single_char_only,
                    L"Wubi Single Char Candidate");
                add_wubi_toggle(
                    std::wstring(TrZhEn(L"错码提示音", L"Beep on invalid code")),
                    chs.wubi_beep_enabled,
                    L"Wubi Beep Enable");

                {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"候选词数量", L"Candidate count"));
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = I18n::IsEnglish()
                        ? std::format(L"{}", chs.wubi_max_candidates)
                        : ZhUiStr(std::format(L"{} 个", chs.wubi_max_candidates));
                    combo.dropdown_chevron = true;
                    combo.on_click = [this](const RectI& anchor_px) {
                        ShowChsMaxCandidatesDropdownMenu(true, anchor_px);
                    };
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }
            }
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::BuildTimeAndLanguageTab(const core::AppConfig& app_cfg) {
    // Group 1: Date & Time
    {
        if (!owner_->datetime_loaded_) {
            owner_->RefreshTimeAndInputAsync(false);
        }
        const auto& dt = owner_->datetime_snapshot_;

        std::vector<InlineActionBtn> dt_hdr_btns;
        {
            InlineActionBtn dlg_btn{};
            dlg_btn.label = std::wstring(TrZhEn(L"手动设置", L"Manual settings"));
            dlg_btn.icon = core::FluentIconGlyph::Clock;
            dlg_btn.on_click = [](const RectI&) {
                os::LaunchLegacyDateTimeDialog();
            };
            dt_hdr_btns.push_back(std::move(dlg_btn));
        }
        AddSectionHeader(std::wstring(TrZhEn(L"日期与时间", L"Date & time")), std::move(dt_hdr_btns));

        // 1. Time zone
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"时区", L"Time zone"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = dt.current_tz_display;
            combo.dropdown_chevron = true;
            combo.min_width_dip = 220.0f;
            combo.enabled = !dt.time_zones.empty();
            combo.on_click = [this](const RectI& anchor_px) {
                ShowTimeZoneDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 2. Auto DST (only when current timezone supports DST)
        if (dt.current_tz_supports_dst) {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"自动调整夏令时", L"Adjust for daylight saving time"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = dt.auto_dst_enabled;
            r.on_toggle = [this](bool on) {
                if (!owner_) return;
                std::wstring err;
                if (!os::SetTimeZoneByKey(owner_->datetime_snapshot_.current_tz_key, on, err)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"夏令时设置更新失败", L"Failed to update daylight saving time")));
                }
                owner_->datetime_snapshot_ = os::QueryDateTimeSnapshot();
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // 3. Sync clock now
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"同步网络时间", L"Sync clock now"));
            r.subtitle = I18n::IsEnglish()
                ? std::format(L"Time server: {}", dt.ntp_server)
                : ZhUiStr(std::format(L"时间服务器：{}", dt.ntp_server));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn sync_btn{};
            sync_btn.label = owner_->datetime_syncing_
                ? std::wstring(TrZhEn(L"同步中...", L"Syncing..."))
                : std::wstring(TrZhEn(L"立即同步", L"Sync now"));
            sync_btn.icon = core::FluentIconGlyph::Refresh;
            sync_btn.enabled = !owner_->datetime_syncing_;
            sync_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->SyncSystemTimeAsync();
            };
            r.buttons.push_back(std::move(sync_btn));
            rows_.push_back(std::move(r));
        }

        // 4. Show seconds in taskbar clock
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"在任务栏时钟中显示秒数", L"Show seconds in taskbar clock"));
            r.subtitle = std::wstring(TrZhEn(
                L"会略微增加电量消耗",
                L"Uses slightly more power"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = app_cfg.taskbar.show_clock_seconds;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.taskbar.show_clock_seconds = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // 5. Taskbar clock date format (inline zero-padding toggle + real-time date dropdown)
        {
            const std::string cur_fmt = app_cfg.taskbar.clock_date_format;
            const bool pad_zero = app_cfg.taskbar.clock_date_pad_zero;
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"任务栏日期格式", L"Taskbar date format"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn pad_btn{};
            pad_btn.label = std::wstring(TrZhEn(L"补零", L"Pad 0"));
            pad_btn.accent = pad_zero;
            pad_btn.tooltip = std::wstring(pad_zero
                ? TrZhEn(
                      L"日期补零：已开启（月和日为个位数时补零，如 03/05）",
                      L"Zero-padding: On (pads single-digit month and day, e.g. 03/05)")
                : TrZhEn(
                      L"日期补零：已关闭（月和日为个位数时不补零，如 3/5）",
                      L"Zero-padding: Off (omits leading zeros, e.g. 3/5)"));
            pad_btn.on_click = [this, pad_zero](const RectI&) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.taskbar.clock_date_pad_zero = !pad_zero;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            r.buttons.push_back(std::move(pad_btn));

            InlineActionBtn combo{};
            combo.label = FormatClockDateFormatLabel(cur_fmt, pad_zero);
            combo.dropdown_chevron = true;
            combo.on_click = [this, cur_fmt, pad_zero](const RectI& anchor_px) {
                ShowClockDateFormatDropdownMenu(cur_fmt, pad_zero, anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }
    }

    // Group 2: Windows Input & Keyboards
    BuildLanguageAndInputSection();
}

void SettingsDialogWindow::SettingsRootWidget::ShowTimeZoneDropdownMenu(const RectI& anchor_px) {
    if (!owner_ || owner_->datetime_snapshot_.time_zones.empty()) return;
    EnsureSharedPopupReady();

    const auto& dt = owner_->datetime_snapshot_;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(dt.time_zones.size());
    auto alive = owner_->alive_token_;
    for (const auto& tz : dt.time_zones) {
        ui::PopupMenuItem it{};
        it.label = tz.display_name;
        it.is_checked = (::_wcsicmp(tz.key_name.c_str(), dt.current_tz_key.c_str()) == 0);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, key = tz.key_name, auto_dst = dt.auto_dst_enabled]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            std::wstring err;
            if (!os::SetTimeZoneByKey(key, auto_dst, err)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"切换时区失败", L"Failed to change time zone")));
            } else {
                owner_->ShowToastInfo(std::wstring(TrZhEn(
                    L"时区已更新", L"Time zone updated")));
            }
            owner_->datetime_snapshot_ = os::QueryDateTimeSnapshot();
            RebuildRows();
        };
        items.push_back(std::move(it));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = (std::max)(300.0f, ComputeDropdownMenuMinWidthDip(anchor_px));
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(items));
}

void SettingsDialogWindow::SettingsRootWidget::ShowAddInputProfileMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const auto& catalog = owner_->EnsureInputCatalogLoaded();
    const auto& enabled = owner_->input_snapshot_.enabled_profiles;
    auto is_enabled = [&](std::wstring_view tip_id) noexcept {
        for (const auto& p : enabled) {
            if (::_wcsicmp(p.id.c_str(), std::wstring(tip_id).c_str()) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<ui::PopupMenuItem> root_items;
    root_items.reserve(catalog.size());
    auto alive = owner_->alive_token_;

    for (const auto& grp : catalog) {
        ui::PopupMenuItem lang_item{};
        lang_item.label = grp.language_name;
        lang_item.icon = core::FluentIconGlyph::NetworkGlobe;
        lang_item.submenu_items.reserve(grp.profiles.size());

        for (const auto& prof : grp.profiles) {
            ui::PopupMenuItem sub{};
            sub.label = prof.display_name;
            const bool already = is_enabled(prof.id);
            sub.is_checked = already;
            sub.is_enabled = !already;
            if (!already) {
                const std::wstring tip_id = prof.id;
                const std::wstring lang_tag = grp.language_tag;
                const std::wstring tip_name = prof.display_name;
                sub.on_invoke = [this, alive, tip_id, lang_tag, tip_name]() {
                    if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                    if (os::AddInputProfile(tip_id, lang_tag)) {
                        input_profiles_expanded_ = true;
                        owner_->RefreshInputSnapshot();
                        owner_->ShowToastInfo(I18n::IsEnglish()
                            ? std::format(L"Added {}", tip_name)
                            : ZhUiStr(std::format(L"已添加 {}", tip_name)));
                    } else {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"添加键盘/输入法失败", L"Failed to add keyboard or IME")));
                    }
                };
            }
            lang_item.submenu_items.push_back(std::move(sub));
        }

        if (!lang_item.submenu_items.empty()) {
            root_items.push_back(std::move(lang_item));
        }
    }

    if (root_items.empty()) {
        owner_->ShowToastWarning(std::wstring(TrZhEn(
            L"未枚举到可添加的系统键盘或输入法",
            L"No installable keyboards or IMEs found")));
        return;
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
    placement.exclude_rect = anchor_px;
    placement.monitor = owner_->active_monitor_;
    placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
    placement.min_width_dip = 220.0f;
    placement.dismiss_other_flyouts = false;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        owner_->GetHwnd(), placement, std::move(root_items));
}

void SettingsDialogWindow::SettingsRootWidget::ShowInputOverrideDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const auto& snap = owner_->input_snapshot_;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(snap.enabled_profiles.size() + 1u);
    auto alive = owner_->alive_token_;

    {
        ui::PopupMenuItem auto_item{};
        auto_item.label = std::wstring(TrZhEn(
            L"跟随默认项", L"Follow default"));
        auto_item.is_checked = snap.default_override_id.empty();
        auto_item.is_radio_check = true;
        auto_item.on_invoke = [this, alive]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (os::SetInputMethodOverride(L"")) {
                owner_->RefreshInputSnapshot();
            }
        };
        items.push_back(std::move(auto_item));
    }

    for (const auto& prof : snap.enabled_profiles) {
        ui::PopupMenuItem item{};
        item.label = std::format(L"{} - {}", prof.language_name, prof.display_name);
        item.is_checked = !snap.default_override_id.empty() &&
            (::_wcsicmp(prof.id.c_str(), snap.default_override_id.c_str()) == 0);
        item.is_radio_check = true;
        const std::wstring tip_id = prof.id;
        item.on_invoke = [this, alive, tip_id]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (os::SetInputMethodOverride(tip_id)) {
                owner_->RefreshInputSnapshot();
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

void SettingsDialogWindow::SettingsRootWidget::ShowDoublePinyinSchemeDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const uint32_t current = owner_->input_snapshot_.chs_ime.double_pinyin_scheme;
    static constexpr std::array<uint32_t, 4> kBuiltinSchemes = {0u, 1u, 2u, 3u};
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kBuiltinSchemes.size());
    auto alive = owner_->alive_token_;

    for (uint32_t sch : kBuiltinSchemes) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(FormatDoublePinyinSchemeLabel(sch));
        item.is_checked = (sch == current);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, sch]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (os::SetChsImeDwordSetting(L"DoublePinyinScheme", sch)) {
                owner_->RefreshInputSnapshot();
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

void SettingsDialogWindow::SettingsRootWidget::ShowChsMaxCandidatesDropdownMenu(bool is_wubi, const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const uint32_t current = is_wubi
        ? owner_->input_snapshot_.chs_ime.wubi_max_candidates
        : owner_->input_snapshot_.chs_ime.pinyin_max_candidates;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(7);
    auto alive = owner_->alive_token_;

    for (uint32_t n = 3u; n <= 9u; ++n) {
        ui::PopupMenuItem item{};
        item.label = I18n::IsEnglish()
            ? (n == 5u ? L"5 (Default)" : std::format(L"{}", n))
            : ZhUiStr(n == 5u ? L"5 个（默认）" : std::format(L"{} 个", n));
        item.is_checked = (n == current);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, is_wubi, n]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (os::SetChsCandidateWindowMaxCandidates(is_wubi, n)) {
                owner_->RefreshInputSnapshot();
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

void SettingsDialogWindow::RefreshTimeAndInputAsync(bool force) {
    constexpr auto kTtl = std::chrono::seconds(30);
    const bool dt_fresh = datetime_loaded_ && IsSnapshotFresh(datetime_refreshed_at_, kTtl);
    const bool inp_fresh = input_snapshot_loaded_ && IsSnapshotFresh(input_refreshed_at_, kTtl);
    if (!force && dt_fresh && inp_fresh) {
        return;
    }
    if (time_input_loading_ && !force) {
        return;
    }
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        RefreshDateTimeSnapshot();
        RefreshInputSnapshot();
        return;
    }
    time_input_loading_ = true;
    const uint64_t req_seq = ++time_input_query_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
        auto dt = os::QueryDateTimeSnapshot();
        auto inp = os::QueryInputSettingsSnapshot();
        bus->PostCallbackToMainThread(
            [this, weak_alive, req_seq, dt = std::move(dt), inp = std::move(inp)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                    req_seq != time_input_query_seq_) {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                datetime_snapshot_ = std::move(dt);
                datetime_loaded_ = true;
                datetime_refreshed_at_ = now;
                input_snapshot_ = std::move(inp);
                input_snapshot_loaded_ = true;
                input_refreshed_at_ = now;
                time_input_loading_ = false;
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::TimeAndLanguage && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    });
}

void SettingsDialogWindow::RefreshInputSnapshot() {
    input_snapshot_ = os::QueryInputSettingsSnapshot();
    input_snapshot_loaded_ = true;
    input_refreshed_at_ = std::chrono::steady_clock::now();
    if (is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::TimeAndLanguage && root_widget_) {
        root_widget_->RebuildRows();
    }
}

const std::vector<os::InputLanguageCatalogGroup>& SettingsDialogWindow::EnsureInputCatalogLoaded() {
    if (!input_catalog_loaded_) {
        input_catalog_ = os::QueryAvailableInputCatalog();
        input_catalog_loaded_ = true;
    }
    return input_catalog_;
}

void SettingsDialogWindow::RefreshDateTimeSnapshot() {
    datetime_snapshot_ = os::QueryDateTimeSnapshot();
    datetime_loaded_ = true;
    datetime_refreshed_at_ = std::chrono::steady_clock::now();
}

void SettingsDialogWindow::SyncSystemTimeAsync() {
    if (datetime_syncing_) {
        return;
    }
    datetime_syncing_ = true;
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            std::wstring err;
            const bool ok = os::SyncSystemTimeNow(err);
            bus->PostCallbackToMainThread([this, weak_alive, ok]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                datetime_syncing_ = false;
                if (ok) {
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"系统时间已同步", L"System clock synchronized")));
                } else {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"时间同步失败，请检查网络连接",
                        L"Time synchronization failed")));
                }
                if (is_visible_ && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    } else {
        std::wstring err;
        const bool ok = os::SyncSystemTimeNow(err);
        datetime_syncing_ = false;
        if (ok) {
            ShowToastInfo(std::wstring(TrZhEn(L"系统时间已同步", L"System clock synchronized")));
        } else {
            ShowToastWarning(std::wstring(TrZhEn(L"时间同步失败", L"Time synchronization failed")));
        }
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    }
}

} // namespace liteshell::modules
