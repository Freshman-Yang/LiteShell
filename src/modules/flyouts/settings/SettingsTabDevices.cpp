#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

void SettingsDialogWindow::SettingsRootWidget::BuildDevicesTab() {
    if (!owner_->hardware_loaded_) {
        owner_->RefreshHardwareAsync(false);
    }

    // Group 1: Bluetooth (only when Bluetooth hardware is present)
    BuildBluetoothSection();

    // Group 2: Precision Touchpad (only when touchpad hardware is present)
    if (owner_->touchpad_snapshot_.present) {
        const auto& tp = owner_->touchpad_snapshot_;
        AddSectionHeader(std::wstring(TrZhEn(L"触控板", L"Touchpad")));

        auto add_tp_toggle = [&](std::wstring title, bool value, auto setter) {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::move(title);
            r.toggle_on = value;
            r.height_dip = kCardRowCompactHeightDip;
            r.on_toggle = [this, setter](bool next_val) {
                ApplyTouchpadMutation([setter, next_val](os::TouchpadSettingsSnapshot& s) {
                    setter(s, next_val);
                });
            };
            rows_.push_back(std::move(r));
        };

        add_tp_toggle(
            std::wstring(TrZhEn(
                L"连接鼠标时保持触控板开启",
                L"Leave touchpad on when a mouse is connected")),
            tp.allow_active_when_mouse_present,
            [](os::TouchpadSettingsSnapshot& s, bool v) { s.allow_active_when_mouse_present = v; });

        // Touchpad sensitivity
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"触控板灵敏度", L"Touchpad sensitivity"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = std::wstring(FormatTouchpadSensitivityLabel(tp.sensitivity_level));
            combo.dropdown_chevron = true;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowTouchpadSensitivityDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // Cursor speed
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"光标速度", L"Cursor speed"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = FormatTouchpadCursorSpeedLabel(tp.cursor_speed);
            combo.dropdown_chevron = true;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowTouchpadCursorSpeedDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        if (tp.feedback_supported) {
            add_tp_toggle(
                std::wstring(TrZhEn(L"触觉反馈", L"Touchpad feedback")),
                tp.feedback_enabled,
                [](os::TouchpadSettingsSnapshot& s, bool v) { s.feedback_enabled = v; });
        }

        // Collapsible Touchpad Gestures row (collapsed by default, click full row to expand)
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"触控手势", L"Touchpad gestures"));
            r.toggle_on = touchpad_gestures_expanded_;
            r.height_dip = kCardRowCompactHeightDip;
            r.on_toggle = [this](bool next_val) {
                touchpad_gestures_expanded_ = next_val;
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (touchpad_gestures_expanded_) {
            add_tp_toggle(
                std::wstring(TrZhEn(L"单指轻击点击", L"Tap with a single finger to single-click")),
                tp.tap_enabled,
                [](os::TouchpadSettingsSnapshot& s, bool v) { s.tap_enabled = v; });

            add_tp_toggle(
                std::wstring(TrZhEn(L"双指轻击右键", L"Tap with two fingers to right-click")),
                tp.two_finger_tap_enabled,
                [](os::TouchpadSettingsSnapshot& s, bool v) { s.two_finger_tap_enabled = v; });

            add_tp_toggle(
                std::wstring(TrZhEn(L"双击并拖动以多选", L"Tap twice and drag to multi-select")),
                tp.tap_and_drag_enabled,
                [](os::TouchpadSettingsSnapshot& s, bool v) { s.tap_and_drag_enabled = v; });

            // Two-finger scrolling direction
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"双指滚动方向", L"Scrolling direction"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = std::wstring(
                    FormatTouchpadScrollDirectionLabel(tp.scroll_direction_reversed));
                combo.dropdown_chevron = true;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowTouchpadScrollDirectionDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            add_tp_toggle(
                std::wstring(TrZhEn(L"双指捏合缩放", L"Pinch to zoom")),
                tp.zoom_enabled,
                [](os::TouchpadSettingsSnapshot& s, bool v) { s.zoom_enabled = v; });
        }
    }

    // Group 7: Mouse essentials (placed right next to Touchpad)
    {
        if (!owner_->mouse_snapshot_loaded_) {
            owner_->RefreshMouseSettingsSnapshot();
        }
        const auto& ms = owner_->mouse_snapshot_;

        std::vector<InlineActionBtn> mouse_hdr_btns;
        {
            InlineActionBtn more_btn{};
            more_btn.label = std::wstring(TrZhEn(L"高级鼠标设置", L"More mouse settings"));
            more_btn.icon = core::FluentIconGlyph::Mouse;
            more_btn.on_click = [](const RectI&) {
                LaunchHardwareTool(L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,,0");
            };
            mouse_hdr_btns.push_back(std::move(more_btn));
        }
        AddSectionHeader(std::wstring(TrZhEn(L"鼠标", L"Mouse")), std::move(mouse_hdr_btns));

        // 1. Primary mouse button
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"主鼠标按钮", L"Primary mouse button"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"左键", L"Left")),
                std::wstring(TrZhEn(L"右键", L"Right")),
            };
            r.active_segment = ms.swap_buttons ? 1 : 0;
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_) return;
                if (!os::SetMouseSwapButtons(idx == 1)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"主鼠标按钮设置失败", L"Failed to update primary mouse button")));
                }
                owner_->RefreshMouseSettingsSnapshot();
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // 2. Pointer speed (1..20)
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"鼠标指针速度", L"Mouse pointer speed"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            combo.label = (ms.pointer_speed == 10u)
                ? std::wstring(TrZhEn(L"10 (默认)", L"10 (Default)"))
                : std::format(L"{}", ms.pointer_speed);
            combo.dropdown_chevron = true;
            combo.min_width_dip = 112.0f;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowMouseSpeedDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 3. Enhance pointer precision
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"提高指针精确度", L"Enhance pointer precision"));
            r.subtitle = std::wstring(TrZhEn(
                L"移动越快指针加速越明显",
                L"Accelerate pointer based on movement speed"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = ms.enhance_pointer_precision;
            r.on_toggle = [this](bool on) {
                if (!owner_) return;
                if (!os::SetMouseEnhancePrecision(on)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"指针精确度设置失败", L"Failed to update pointer precision")));
                }
                owner_->RefreshMouseSettingsSnapshot();
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // 4. Wheel scroll lines
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"滚轮每次滚动行数", L"Lines to scroll at a time"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            if (ms.wheel_scroll_lines == WHEEL_PAGESCROLL) {
                combo.label = std::wstring(TrZhEn(L"每次一屏", L"One screen"));
            } else if (ms.wheel_scroll_lines == 3u) {
                combo.label = std::wstring(TrZhEn(L"3 行 (默认)", L"3 lines (Default)"));
            } else {
                combo.label = I18n::IsEnglish()
                    ? std::format(L"{} lines", ms.wheel_scroll_lines)
                    : ZhUiStr(std::format(L"{} 行", ms.wheel_scroll_lines));
            }
            combo.dropdown_chevron = true;
            combo.min_width_dip = 112.0f;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowMouseWheelLinesDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 5. Mouse double-click speed (Dropdown with concrete ms + default, SPI_SETDOUBLECLICKTIME)
        {
            if (!owner_->accessibility_loaded_) {
                owner_->RefreshAccessibilityAndInputExtras();
            }
            const uint32_t dbl_ms = owner_->kbd_mouse_extras_.double_click_time_ms;
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"鼠标双击速度", L"Double-click speed"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn combo{};
            switch (dbl_ms) {
                case 900u:
                    combo.label = std::wstring(TrZhEn(L"900 ms · 最慢", L"900 ms · Slowest"));
                    break;
                case 500u:
                    combo.label = std::wstring(TrZhEn(L"500 ms (默认)", L"500 ms (Default)"));
                    break;
                case 200u:
                    combo.label = std::wstring(TrZhEn(L"200 ms · 最快", L"200 ms · Fastest"));
                    break;
                default:
                    combo.label = std::format(L"{} ms", dbl_ms);
                    break;
            }
            combo.dropdown_chevron = true;
            combo.min_width_dip = 128.0f;
            combo.on_click = [this](const RectI& anchor_px) {
                ShowMouseDoubleClickDropdownMenu(anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }
    }

    // Group 8: Printers & scanners
    {
        std::vector<InlineActionBtn> prt_hdr_btns;
        {
            InlineActionBtn add_btn{};
            add_btn.label = std::wstring(TrZhEn(L"添加打印机", L"Add printer"));
            add_btn.icon = core::FluentIconGlyph::Add;
            add_btn.on_click = [](const RectI&) {
                os::LaunchPrinterAddWizard();
            };
            prt_hdr_btns.push_back(std::move(add_btn));

            InlineActionBtn scan_btn{};
            scan_btn.label = std::wstring(TrZhEn(L"扫描", L"Scan"));
            scan_btn.on_click = [](const RectI&) {
                os::LaunchScannerWizard();
            };
            prt_hdr_btns.push_back(std::move(scan_btn));

            InlineActionBtn ref_btn{};
            ref_btn.label = std::wstring(TrZhEn(L"刷新", L"Refresh"));
            ref_btn.icon = core::FluentIconGlyph::Refresh;
            ref_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    owner_->RefreshPrintersAsync();
                    RebuildRows();
                }
            };
            prt_hdr_btns.push_back(std::move(ref_btn));
        }
        AddSectionHeader(
            std::wstring(TrZhEn(L"打印机与扫描仪", L"Printers & scanners")),
            std::move(prt_hdr_btns));

        const auto& prt = owner_->printers_snapshot_;
        if (owner_->printers_loading_ && !owner_->printers_loaded_) {
            SettingRow hint{};
            hint.kind = RowKind::EmptyHint;
            hint.title = std::wstring(TrZhEn(
                L"正在加载打印机列表...",
                L"Loading printers..."));
            hint.height_dip = 48.0f;
            rows_.push_back(std::move(hint));
        } else if (prt.spooler_state == os::SpoolerServiceState::Disabled) {
            SettingRow hint{};
            hint.kind = RowKind::EmptyHint;
            hint.title = std::wstring(TrZhEn(
                L"打印服务已禁用",
                L"Print Spooler is disabled"));
            hint.height_dip = 48.0f;
            rows_.push_back(std::move(hint));
        } else if (prt.spooler_state != os::SpoolerServiceState::Running) {
            SettingRow hint{};
            hint.kind = RowKind::EmptyHint;
            hint.title = std::wstring(TrZhEn(
                L"打印服务未运行",
                L"Print Spooler is not running"));
            hint.height_dip = 48.0f;
            rows_.push_back(std::move(hint));
        } else if (prt.printers.empty()) {
            SettingRow hint{};
            hint.kind = RowKind::EmptyHint;
            hint.title = std::wstring(TrZhEn(
                L"未检测到已安装的打印机",
                L"No printers installed"));
            hint.height_dip = 48.0f;
            rows_.push_back(std::move(hint));
        } else {
            for (const auto& entry : prt.printers) {
                const std::wstring printer_name = entry.name;
                const bool is_default = entry.is_default;

                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.title = entry.name;
                if (is_default) {
                    r.badge_text = std::wstring(TrZhEn(L"默认", L"Default"));
                }
                r.subtitle = FormatPrinterSubtitle(entry);
                r.height_dip = kCardRowTallHeightDip;

                InlineActionBtn queue_btn{};
                queue_btn.label = std::wstring(TrZhEn(L"队列", L"Queue"));
                queue_btn.icon = core::FluentIconGlyph::Print;
                queue_btn.on_click = [printer_name](const RectI&) {
                    os::LaunchPrinterQueue(printer_name);
                };
                r.buttons.push_back(std::move(queue_btn));

                InlineActionBtn manage_btn{};
                manage_btn.label = std::wstring(TrZhEn(L"操作", L"Manage"));
                manage_btn.dropdown_chevron = true;
                manage_btn.on_click = [this, printer_name, is_default](const RectI& anchor_px) {
                    ShowPrinterManageMenu(printer_name, is_default, anchor_px);
                };
                r.buttons.push_back(std::move(manage_btn));

                rows_.push_back(std::move(r));
            }
        }
    }

    // Group 9: Other device dialogs
    {
        std::vector<InlineActionBtn> input_hdr_btns;
        {
            InlineActionBtn kb_btn{};
            kb_btn.label = std::wstring(TrZhEn(L"键盘属性", L"Keyboard properties"));
            kb_btn.icon = core::FluentIconGlyph::Keyboard;
            kb_btn.on_click = [](const RectI&) {
                LaunchHardwareTool(L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,@1");
            };
            input_hdr_btns.push_back(std::move(kb_btn));

            InlineActionBtn sound_btn{};
            sound_btn.label = std::wstring(TrZhEn(L"声音设备", L"Sound devices"));
            sound_btn.icon = core::FluentIconGlyph::AudioOutput;
            sound_btn.on_click = [](const RectI&) {
                LaunchHardwareTool(L"rundll32.exe", L"shell32.dll,Control_RunDLL mmsys.cpl");
            };
            input_hdr_btns.push_back(std::move(sound_btn));
        }
        AddSectionHeader(
            std::wstring(TrZhEn(L"键盘与防误触", L"Keyboard & accessibility")),
            std::move(input_hdr_btns));

        if (!owner_->accessibility_loaded_) {
            owner_->RefreshAccessibilityAndInputExtras();
        }
        const auto& acc = owner_->accessibility_snapshot_;
        const auto& km = owner_->kbd_mouse_extras_;

        // Disclosure 1: Accessibility & anti-misclick (Win+U target)
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.anchor_key = "accessibility";
            r.title = std::wstring(TrZhEn(L"辅助功能与防误触", L"Accessibility & anti-misclick"));
            r.subtitle = std::wstring(TrZhEn(
                L"粘滞键、筛选键、切换键与防误触热键",
                L"Sticky, Filter, Toggle keys & hotkey guards"));
            if (acc.color_filter_active) {
                r.badge_text = std::wstring(TrZhEn(L"滤镜已开", L"Filter on"));
                r.badge_tone = 2;
            }
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = accessibility_expanded_;
            r.on_toggle = [this](bool next) {
                accessibility_expanded_ = next;
                if (owner_ && next) {
                    owner_->RefreshAccessibilityAndInputExtras();
                }
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (accessibility_expanded_) {
            // 1. Sticky Keys
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"粘滞键", L"Sticky Keys"));
                r.subtitle = std::wstring(TrZhEn(
                    L"允许逐个按下组合键",
                    L"Press modifier keys one at a time"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = acc.sticky_keys_on;
                r.on_toggle = [this](bool on) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetStickyKeysOptions(on, a.sticky_keys_hotkey, a.sticky_keys_audible)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"粘滞键设置失败", L"Failed to update Sticky Keys")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"连按 5 次 Shift 启动粘滞键", L"5x Shift shortcut for Sticky Keys"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = acc.sticky_keys_hotkey;
                r.on_toggle = [this](bool hotkey_on) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetStickyKeysOptions(a.sticky_keys_on, hotkey_on, a.sticky_keys_audible)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"粘滞键热键设置失败", L"Failed to update Sticky Keys shortcut")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"粘滞键提示音", L"Sticky Keys sound"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = acc.sticky_keys_audible;
                r.on_toggle = [this](bool aud) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetStickyKeysOptions(a.sticky_keys_on, a.sticky_keys_hotkey, aud)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"粘滞键提示音设置失败", L"Failed to update Sticky Keys sound")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            // 2. Filter Keys
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"筛选键", L"Filter Keys"));
                r.subtitle = std::wstring(TrZhEn(
                    L"忽略短暂或重复按键",
                    L"Ignore brief or repeated keystrokes"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = acc.filter_keys_on;
                r.on_toggle = [this](bool on) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetFilterKeysOptions(on, a.filter_keys_hotkey)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"筛选键设置失败", L"Failed to update Filter Keys")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"长按右 Shift 8 秒启动筛选键", L"Hold Right Shift (8s) for Filter Keys"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = acc.filter_keys_hotkey;
                r.on_toggle = [this](bool hotkey_on) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetFilterKeysOptions(a.filter_keys_on, hotkey_on)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"筛选键热键设置失败", L"Failed to update Filter Keys shortcut")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            // 3. Toggle Keys
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"切换键", L"Toggle Keys"));
                r.subtitle = std::wstring(TrZhEn(
                    L"按下锁定键时播放提示音",
                    L"Play a tone when pressing locking keys"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = acc.toggle_keys_on;
                r.on_toggle = [this](bool on) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetToggleKeysOptions(on, a.toggle_keys_hotkey)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"切换键设置失败", L"Failed to update Toggle Keys")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"长按 Num Lock 5 秒启动切换键", L"Hold Num Lock (5s) for Toggle Keys"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = acc.toggle_keys_hotkey;
                r.on_toggle = [this](bool hotkey_on) {
                    if (!owner_) return;
                    const auto& a = owner_->accessibility_snapshot_;
                    if (!os::SetToggleKeysOptions(a.toggle_keys_on, hotkey_on)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"切换键热键设置失败", L"Failed to update Toggle Keys shortcut")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            // 4. High Contrast hotkey guard
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"高对比度快捷键", L"High contrast shortcut"));
                r.subtitle = std::wstring(TrZhEn(
                    L"左 Alt + 左 Shift + PrtSc",
                    L"Left Alt + Left Shift + PrtSc"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = acc.high_contrast_hotkey;
                r.on_toggle = [this](bool hotkey_on) {
                    if (!owner_) return;
                    if (!os::SetHighContrastHotkeyActive(hotkey_on)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"高对比度快捷键设置失败", L"Failed to update high contrast shortcut")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            // 5. Color Filter hotkey & emergency disable
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"颜色滤镜快捷键", L"Color filter shortcut"));
                r.subtitle = L"Win + Ctrl + C";
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = acc.color_filter_hotkey;
                r.on_toggle = [this](bool hotkey_on) {
                    if (!owner_) return;
                    if (!os::SetColorFilterHotkeyEnabled(hotkey_on)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"颜色滤镜快捷键设置失败", L"Failed to update color filter shortcut")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }
            if (acc.color_filter_active) {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"颜色滤镜已开启", L"Color filter is on"));
                r.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn off_btn{};
                off_btn.label = std::wstring(TrZhEn(L"关闭", L"Turn off"));
                off_btn.accent = true;
                off_btn.on_click = [this](const RectI&) {
                    if (!owner_) return;
                    if (!os::DisableColorFilterNow()) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"关闭颜色滤镜失败", L"Failed to disable color filter")));
                    } else {
                        owner_->ShowToastInfo(std::wstring(TrZhEn(
                            L"已关闭颜色滤镜", L"Color filter turned off")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                r.buttons.push_back(std::move(off_btn));
                rows_.push_back(std::move(r));
            }
        }

        // Disclosure 2: Keyboard & cursor (compact Dropdowns + Toggle, zero sliders)
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"键盘与光标", L"Keyboard & cursor"));
            r.subtitle = std::wstring(TrZhEn(
                L"重复延迟、重复速率与光标闪烁",
                L"Repeat delay, repeat rate & cursor blink"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = keyboard_expanded_;
            r.on_toggle = [this](bool next) {
                keyboard_expanded_ = next;
                if (owner_ && next) {
                    owner_->RefreshAccessibilityAndInputExtras();
                }
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (keyboard_expanded_) {
            // Repeat delay (0..3 -> 0.25s, 0.5s, 0.75s, 1.0s)
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"重复延迟", L"Repeat delay"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                switch (km.keyboard_delay) {
                    case 0u:
                        combo.label = std::wstring(TrZhEn(L"0.25 秒 · 最短", L"0.25 s · Shortest"));
                        break;
                    case 1u:
                        combo.label = std::wstring(TrZhEn(L"0.5 秒 (默认)", L"0.5 s (Default)"));
                        break;
                    case 2u:
                        combo.label = std::wstring(TrZhEn(L"0.75 秒", L"0.75 s"));
                        break;
                    case 3u:
                    default:
                        combo.label = std::wstring(TrZhEn(L"1.0 秒 · 最长", L"1.0 s · Longest"));
                        break;
                }
                combo.dropdown_chevron = true;
                combo.min_width_dip = 136.0f;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowKeyboardDelayDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // Repeat rate (0..31 -> ~2.5..30 chars/sec)
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"重复速率", L"Repeat rate"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                switch (km.keyboard_speed) {
                    case 0u:
                        combo.label = std::wstring(TrZhEn(L"约 3 字/秒 · 最慢", L"~3 chars/s · Slowest"));
                        break;
                    case 31u:
                        combo.label = std::wstring(TrZhEn(L"约 30 字/秒 (默认)", L"~30 chars/s (Default)"));
                        break;
                    default: {
                        const int cps = static_cast<int>(
                            std::lround(2.5 + static_cast<double>(km.keyboard_speed) * (27.5 / 31.0)));
                        combo.label = I18n::IsEnglish()
                            ? std::format(L"~{} chars/s", cps)
                            : ZhUiStr(std::format(L"约 {} 字/秒", cps));
                        break;
                    }
                }
                combo.dropdown_chevron = true;
                combo.min_width_dip = 148.0f;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowKeyboardSpeedDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // Cursor blink toggle
            const bool blink_on = (km.caret_blink_rate_ms >= 0);
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"光标闪烁", L"Cursor blink"));
                r.height_dip = kCardRowCompactHeightDip;
                r.toggle_on = blink_on;
                r.on_toggle = [this](bool on) {
                    if (!owner_) return;
                    if (!os::SetCaretBlinkRateMs(on ? 530 : -1)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"光标闪烁设置失败", L"Failed to update cursor blink")));
                    }
                    owner_->RefreshAccessibilityAndInputExtras();
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            // Cursor blink speed (only when blink is enabled)
            if (blink_on) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.is_child_row = true;
                r.title = std::wstring(TrZhEn(L"光标闪烁速度", L"Cursor blink speed"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                switch (km.caret_blink_rate_ms) {
                    case 1000:
                        combo.label = std::wstring(TrZhEn(L"1000 ms · 最慢", L"1000 ms · Slowest"));
                        break;
                    case 530:
                        combo.label = std::wstring(TrZhEn(L"530 ms (默认)", L"530 ms (Default)"));
                        break;
                    case 200:
                        combo.label = std::wstring(TrZhEn(L"200 ms · 最快", L"200 ms · Fastest"));
                        break;
                    default:
                        combo.label = std::format(L"{} ms", km.caret_blink_rate_ms);
                        break;
                }
                combo.dropdown_chevron = true;
                combo.min_width_dip = 128.0f;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowCaretBlinkDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::BuildBluetoothSection() {
    if (!owner_->bluetooth_snapshot_loaded_) {
        owner_->EnsureBluetoothLoaded();
    }
    const auto& bt = owner_->bluetooth_snapshot_;
    if (!bt.supported) {
        return;
    }

    std::vector<InlineActionBtn> bt_hdr_btns;
    {
        InlineActionBtn add_btn{};
        add_btn.label = std::wstring(TrZhEn(L"添加设备", L"Add device"));
        add_btn.icon = core::FluentIconGlyph::Add;
        add_btn.enabled = bt.enabled && !bt.radio_busy;
        add_btn.on_click = [this](const RectI&) {
            if (owner_) {
                owner_->OpenQuickSettingsPage(events::QuickSettingsTargetPage::Bluetooth);
            }
        };
        bt_hdr_btns.push_back(std::move(add_btn));

        InlineActionBtn send_btn{};
        send_btn.label = std::wstring(TrZhEn(L"传文件", L"Send files"));
        send_btn.icon = core::FluentIconGlyph::Send;
        send_btn.enabled = bt.enabled && !bt.radio_busy;
        send_btn.on_click = [this](const RectI&) {
            if (owner_) {
                owner_->LaunchBluetoothFileTransfer();
            }
        };
        bt_hdr_btns.push_back(std::move(send_btn));
    }
    AddSectionHeader(std::wstring(TrZhEn(L"蓝牙", L"Bluetooth")), std::move(bt_hdr_btns));

    // 1. Bluetooth master power toggle
    {
        SettingRow r{};
        r.kind = RowKind::Toggle;
        r.title = std::wstring(TrZhEn(L"蓝牙", L"Bluetooth"));
        if (!bt.status_message.empty()) {
            r.subtitle = bt.status_message;
        } else if (bt.enabled) {
            std::wstring sub;
            if (bt.connected_count > 0) {
                sub = I18n::IsEnglish()
                    ? std::format(L"{} connected", bt.connected_count)
                    : ZhUiStr(std::format(L"已连接 {} 台设备", bt.connected_count));
            } else {
                sub = std::wstring(TrZhEn(L"已开启", L"On"));
            }
            if (!bt.local_adapter_name.empty()) {
                sub += L" · " + bt.local_adapter_name;
            }
            r.subtitle = std::move(sub);
        } else {
            r.subtitle = std::wstring(TrZhEn(L"已关闭", L"Off"));
        }
        r.height_dip = kCardRowTallHeightDip;
        r.enabled = !bt.radio_busy;
        r.toggle_on = bt.enabled;
        r.on_toggle = [this](bool on) {
            if (!owner_ || owner_->ctx_.bluetoothService == nullptr) return;
            owner_->bt_confirm_unpair_id_.clear();
            owner_->ctx_.bluetoothService->SetEnabledAsync(on);
        };
        rows_.push_back(std::move(r));
    }

    // 2. Paired devices (connected first)
    // Keep paired devices visible even when Bluetooth radio is turned off,
    // matching Windows 11 Settings so users can still inspect or remove them.
    std::vector<const os::BluetoothDeviceEntry*> paired_devices;
    paired_devices.reserve(bt.devices.size());
    for (const auto& dev : bt.devices) {
        if (dev.is_paired) {
            paired_devices.push_back(&dev);
        }
    }
    std::stable_sort(
        paired_devices.begin(),
        paired_devices.end(),
        [](const os::BluetoothDeviceEntry* a, const os::BluetoothDeviceEntry* b) noexcept {
            return a->is_connected && !b->is_connected;
        });

    if (paired_devices.empty()) {
        SettingRow hint{};
        hint.kind = RowKind::EmptyHint;
        hint.title = std::wstring(TrZhEn(L"暂无已配对的蓝牙设备", L"No paired Bluetooth devices"));
        hint.height_dip = 44.0f;
        rows_.push_back(std::move(hint));
        return;
    }

    auto format_bt_category = [](os::BluetoothDeviceCategory cat) -> std::wstring_view {
        switch (cat) {
            case os::BluetoothDeviceCategory::Audio:    return TrZhEn(L"音频", L"Audio");
            case os::BluetoothDeviceCategory::Keyboard: return TrZhEn(L"键盘", L"Keyboard");
            case os::BluetoothDeviceCategory::Mouse:    return TrZhEn(L"鼠标", L"Mouse");
            case os::BluetoothDeviceCategory::Input:    return TrZhEn(L"输入设备", L"Input");
            case os::BluetoothDeviceCategory::Phone:    return TrZhEn(L"手机", L"Phone");
            case os::BluetoothDeviceCategory::Computer: return TrZhEn(L"电脑", L"Computer");
            default:                                    return TrZhEn(L"蓝牙设备", L"Bluetooth device");
        }
    };

    auto format_bt_battery = [](const os::BluetoothDeviceEntry& dev) -> std::wstring {
        if (!dev.batteries.empty() && dev.HasMultiBattery()) {
            std::wstring out;
            for (const auto& b : dev.batteries) {
                std::wstring_view role_lbl;
                switch (b.role) {
                    case os::BluetoothBatteryRole::Left:          role_lbl = TrZhEn(L"左", L"L"); break;
                    case os::BluetoothBatteryRole::Right:         role_lbl = TrZhEn(L"右", L"R"); break;
                    case os::BluetoothBatteryRole::Case:          role_lbl = TrZhEn(L"充电盒", L"Case"); break;
                    case os::BluetoothBatteryRole::Supplementary: role_lbl = TrZhEn(L"副电池", L"Aux"); break;
                    case os::BluetoothBatteryRole::Internal:      role_lbl = TrZhEn(L"机身", L"Main"); break;
                    case os::BluetoothBatteryRole::Custom:
                        role_lbl = b.custom_label.empty() ? TrZhEn(L"电量", L"Bat") : std::wstring_view(b.custom_label);
                        break;
                    case os::BluetoothBatteryRole::Primary:
                    default:
                        role_lbl = TrZhEn(L"电量", L"Bat");
                        break;
                }
                if (!out.empty()) out += L" · ";
                out += std::format(L"{} {}%", role_lbl, static_cast<unsigned>(b.percent));
                if (b.charging == os::BluetoothChargingState::Charging) {
                    out += TrZhEn(L" (充电中)", L" (Charging)");
                }
            }
            return out;
        }
        if (const auto pct = dev.ResolveSummaryBatteryPercent(); pct.has_value()) {
            std::wstring s = I18n::IsEnglish()
                ? std::format(L"Battery {}%", static_cast<unsigned>(*pct))
                : ZhUiStr(std::format(L"电量 {}%", static_cast<unsigned>(*pct)));
            if (dev.IsAnyBatteryCharging()) {
                s += TrZhEn(L" (充电中)", L" (Charging)");
            }
            return s;
        }
        return {};
    };

    for (const auto* dev_ptr : paired_devices) {
        const auto& dev = *dev_ptr;
        const bool is_busy =
            (!bt.busy_device_id.empty() && bt.busy_device_id == dev.id) || bt.radio_busy;

        const bool is_expanded = (owner_->bt_expanded_device_id_ == dev.id);
        SettingRow r{};
        r.kind = RowKind::ActionPair;
        r.exclude_from_unified_width = true;
        r.row_clickable = true;
        r.row_expanded = is_expanded;
        {
            const std::wstring dev_id = dev.id;
            r.on_row_click = [this, dev_id]() {
                if (!owner_) return;
                owner_->bt_expanded_device_id_ =
                    (owner_->bt_expanded_device_id_ == dev_id) ? std::wstring{} : dev_id;
                RebuildRows();
            };
        }
        r.title = dev.name.empty()
            ? std::wstring(TrZhEn(L"蓝牙设备", L"Bluetooth device"))
            : dev.name;

        if (dev.is_connected) {
            r.badge_text = std::wstring(TrZhEn(L"已连接", L"Connected"));
            r.badge_tone = 1;
        } else {
            r.badge_text = std::wstring(TrZhEn(L"已配对", L"Paired"));
            r.badge_tone = 4;
        }

        if (!bt.busy_device_id.empty() && bt.busy_device_id == dev.id && !bt.busy_action_text.empty()) {
            r.subtitle = bt.busy_action_text;
        } else {
            std::vector<std::wstring> parts;
            if (dev.is_connected && dev.audio_profiles != os::BluetoothAudioProfileFlags::None) {
                const bool music = os::HasBluetoothAudioProfile(
                    dev.audio_profiles, os::BluetoothAudioProfileFlags::Music);
                const bool voice = os::HasBluetoothAudioProfile(
                    dev.audio_profiles, os::BluetoothAudioProfileFlags::Voice);
                const bool le = os::HasBluetoothAudioProfile(
                    dev.audio_profiles, os::BluetoothAudioProfileFlags::LeAudio);
                std::wstring prof_txt;
                if (voice && music) {
                    prof_txt = std::wstring(TrZhEn(L"语音与音乐", L"Voice & music"));
                } else if (music) {
                    prof_txt = std::wstring(TrZhEn(L"音乐", L"Music"));
                } else if (voice) {
                    prof_txt = std::wstring(TrZhEn(L"语音", L"Voice"));
                }
                if (le) {
                    if (!prof_txt.empty()) prof_txt += L" · ";
                    prof_txt += L"LE Audio";
                }
                if (!prof_txt.empty()) {
                    parts.push_back(std::move(prof_txt));
                }
            }
            if (dev.is_connected) {
                if (std::wstring bat_txt = format_bt_battery(dev); !bat_txt.empty()) {
                    parts.push_back(std::move(bat_txt));
                }
            }
            if (!dev.com_ports.empty()) {
                std::wstring coms;
                for (const auto& cp : dev.com_ports) {
                    if (!coms.empty()) coms += L", ";
                    coms += cp;
                }
                parts.push_back(std::move(coms));
            }
            if (parts.empty()) {
                parts.emplace_back(format_bt_category(dev.category));
            }
            for (size_t i = 0; i < parts.size(); ++i) {
                if (i > 0) r.subtitle += L" · ";
                r.subtitle += parts[i];
            }
        }
        r.height_dip = kCardRowTallHeightDip;

        if (dev.CanManualConnect()) {
            InlineActionBtn conn_btn{};
            conn_btn.label = dev.is_connected
                ? std::wstring(TrZhEn(L"断开", L"Disconnect"))
                : std::wstring(TrZhEn(L"连接", L"Connect"));
            conn_btn.enabled = bt.enabled && !is_busy;
            const std::wstring dev_id = dev.id;
            const bool currently_connected = dev.is_connected;
            conn_btn.on_click = [this, dev_id, currently_connected](const RectI&) {
                if (!owner_ || owner_->ctx_.bluetoothService == nullptr) return;
                owner_->bt_confirm_unpair_id_.clear();
                if (currently_connected) {
                    owner_->ctx_.bluetoothService->DisconnectDeviceAsync(dev_id);
                } else {
                    owner_->ctx_.bluetoothService->ConnectDeviceAsync(dev_id);
                }
            };
            r.buttons.push_back(std::move(conn_btn));
        }

        {
            const bool confirming = (owner_->bt_confirm_unpair_id_ == dev.id);
            InlineActionBtn rem_btn{};
            rem_btn.label = confirming
                ? std::wstring(TrZhEn(L"确认移除", L"Confirm"))
                : std::wstring(TrZhEn(L"移除", L"Remove"));
            rem_btn.icon = confirming ? core::FluentIconGlyph::Delete : core::FluentIconGlyph::None;
            rem_btn.danger = confirming;
            rem_btn.enabled = !is_busy;
            const std::wstring dev_id = dev.id;
            rem_btn.on_click = [this, dev_id, confirming](const RectI&) {
                if (!owner_ || owner_->ctx_.bluetoothService == nullptr) return;
                if (!confirming) {
                    owner_->bt_confirm_unpair_id_ = dev_id;
                    RebuildRows();
                } else {
                    owner_->bt_confirm_unpair_id_.clear();
                    owner_->ctx_.bluetoothService->UnpairDeviceAsync(dev_id);
                }
            };
            r.buttons.push_back(std::move(rem_btn));
        }

        rows_.push_back(std::move(r));

        if (is_expanded) {
            SettingRow grid{};
            grid.kind = RowKind::SpecGrid;
            grid.is_child_row = true;
            grid.spec_single_column = true;

            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"设备类别", L"Category")),
                std::wstring(format_bt_category(dev.category)),
                false});
            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"连接状态", L"Status")),
                std::wstring(dev.is_connected ? TrZhEn(L"已连接", L"Connected")
                                              : TrZhEn(L"已配对", L"Paired")),
                false});

            std::wstring_view mode_lbl;
            if (dev.has_classic && dev.has_ble) {
                mode_lbl = TrZhEn(L"双模 (经典 + BLE)", L"Dual mode (Classic + BLE)");
            } else if (dev.is_ble_only || (dev.has_ble && !dev.has_classic)) {
                mode_lbl = TrZhEn(L"低功耗蓝牙 (BLE)", L"Bluetooth LE");
            } else {
                mode_lbl = TrZhEn(L"经典蓝牙", L"Classic Bluetooth");
            }
            grid.spec_fields.push_back(SpecField{
                std::wstring(TrZhEn(L"连接模式", L"Mode")),
                std::wstring(mode_lbl),
                false});

            if (dev.address != 0) {
                grid.spec_fields.push_back(SpecField{
                    std::wstring(TrZhEn(L"蓝牙地址", L"Bluetooth address")),
                    std::format(
                        L"{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
                        static_cast<unsigned>((dev.address >> 40) & 0xFFULL),
                        static_cast<unsigned>((dev.address >> 32) & 0xFFULL),
                        static_cast<unsigned>((dev.address >> 24) & 0xFFULL),
                        static_cast<unsigned>((dev.address >> 16) & 0xFFULL),
                        static_cast<unsigned>((dev.address >> 8) & 0xFFULL),
                        static_cast<unsigned>(dev.address & 0xFFULL)),
                    false});
            }

            if (dev.is_connected && dev.audio_profiles != os::BluetoothAudioProfileFlags::None) {
                const bool music = os::HasBluetoothAudioProfile(
                    dev.audio_profiles, os::BluetoothAudioProfileFlags::Music);
                const bool voice = os::HasBluetoothAudioProfile(
                    dev.audio_profiles, os::BluetoothAudioProfileFlags::Voice);
                const bool le = os::HasBluetoothAudioProfile(
                    dev.audio_profiles, os::BluetoothAudioProfileFlags::LeAudio);
                std::wstring ap;
                if (voice && music) ap = std::wstring(TrZhEn(L"语音与音乐", L"Voice & music"));
                else if (music) ap = std::wstring(TrZhEn(L"音乐", L"Music"));
                else if (voice) ap = std::wstring(TrZhEn(L"语音", L"Voice"));
                if (le) {
                    if (!ap.empty()) ap += L" · ";
                    ap += L"LE Audio";
                }
                if (!ap.empty()) {
                    grid.spec_fields.push_back(SpecField{
                        std::wstring(TrZhEn(L"音频通道", L"Audio profiles")),
                        std::move(ap),
                        false});
                }
            }

            if (dev.batteries.size() > 1) {
                for (const auto& b : dev.batteries) {
                    std::wstring_view role_lbl;
                    switch (b.role) {
                        case os::BluetoothBatteryRole::Left:          role_lbl = TrZhEn(L"左耳电量", L"Left battery"); break;
                        case os::BluetoothBatteryRole::Right:         role_lbl = TrZhEn(L"右耳电量", L"Right battery"); break;
                        case os::BluetoothBatteryRole::Case:          role_lbl = TrZhEn(L"充电盒电量", L"Case battery"); break;
                        case os::BluetoothBatteryRole::Supplementary: role_lbl = TrZhEn(L"副电池", L"Aux battery"); break;
                        case os::BluetoothBatteryRole::Internal:      role_lbl = TrZhEn(L"机身电量", L"Main battery"); break;
                        case os::BluetoothBatteryRole::Custom:
                            role_lbl = b.custom_label.empty() ? TrZhEn(L"电量", L"Battery") : std::wstring_view(b.custom_label);
                            break;
                        default:                                      role_lbl = TrZhEn(L"电量", L"Battery"); break;
                    }
                    std::wstring val = std::format(L"{}%", static_cast<unsigned>(b.percent));
                    if (b.charging == os::BluetoothChargingState::Charging) {
                        val += TrZhEn(L" (充电中)", L" (Charging)");
                    }
                    grid.spec_fields.push_back(SpecField{std::wstring(role_lbl), std::move(val), false});
                }
            } else if (const auto pct = dev.ResolveSummaryBatteryPercent(); pct.has_value()) {
                std::wstring val = std::format(L"{}%", static_cast<unsigned>(*pct));
                if (dev.IsAnyBatteryCharging()) {
                    val += TrZhEn(L" (充电中)", L" (Charging)");
                }
                grid.spec_fields.push_back(SpecField{
                    std::wstring(TrZhEn(L"电量", L"Battery")),
                    std::move(val),
                    false});
            }

            if (!dev.com_ports.empty()) {
                std::wstring coms;
                for (const auto& cp : dev.com_ports) {
                    if (!coms.empty()) coms += L", ";
                    coms += cp;
                }
                grid.spec_fields.push_back(SpecField{
                    std::wstring(TrZhEn(L"虚拟串口", L"Serial port")),
                    std::move(coms),
                    false});
            }

            std::wstring all_text;
            all_text += std::format(L"{}: {}\r\n", TrZhEn(L"设备名称", L"Device name"),
                dev.name.empty() ? std::wstring(TrZhEn(L"蓝牙设备", L"Bluetooth device")) : dev.name);
            for (const auto& f : grid.spec_fields) {
                all_text += std::format(L"{}: {}\r\n", f.label, f.value);
            }
            InlineActionBtn copy_all{};
            copy_all.label = std::wstring(TrZhEn(L"复制全部", L"Copy all"));
            copy_all.icon = core::FluentIconGlyph::Copy;
            copy_all.on_click = [this, all_text](const RectI&) {
                if (owner_) {
                    owner_->CopyTextToClipboardWithToast(
                        all_text, std::wstring(TrZhEn(L"设备属性", L"Device properties")));
                }
            };
            grid.buttons.push_back(std::move(copy_all));

            rows_.push_back(std::move(grid));
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::ShowMouseSpeedDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const uint32_t current = owner_->mouse_snapshot_.pointer_speed;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(20);
    auto alive = owner_->alive_token_;
    for (uint32_t spd = 1u; spd <= 20u; ++spd) {
        ui::PopupMenuItem it{};
        it.label = (spd == 10u)
            ? std::wstring(TrZhEn(L"10 (默认)", L"10 (Default)"))
            : std::format(L"{}", spd);
        it.is_checked = (spd == current);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, spd]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetMousePointerSpeed(spd)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"鼠标指针速度设置失败", L"Failed to update pointer speed")));
            }
            owner_->RefreshMouseSettingsSnapshot();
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

void SettingsDialogWindow::SettingsRootWidget::ShowMouseWheelLinesDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    constexpr std::array<uint32_t, 10> kPresets = {1, 2, 3, 5, 6, 8, 10, 15, 20, WHEEL_PAGESCROLL};
    const uint32_t current = owner_->mouse_snapshot_.wheel_scroll_lines;
    std::vector<ui::PopupMenuItem> items;
    auto alive = owner_->alive_token_;
    for (const uint32_t val : kPresets) {
        ui::PopupMenuItem it{};
        if (val == WHEEL_PAGESCROLL) {
            it.label = std::wstring(TrZhEn(L"每次一屏", L"One screen"));
        } else if (val == 3u) {
            it.label = std::wstring(TrZhEn(L"3 行 (默认)", L"3 lines (Default)"));
        } else {
            it.label = I18n::IsEnglish()
                ? std::format(L"{} lines", val)
                : ZhUiStr(std::format(L"{} 行", val));
        }
        it.is_checked = (val == current);
        it.is_radio_check = true;
        it.on_invoke = [this, alive, val]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetMouseWheelScrollLines(val)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"滚轮行数设置失败", L"Failed to update wheel scroll lines")));
            }
            owner_->RefreshMouseSettingsSnapshot();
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

void SettingsDialogWindow::SettingsRootWidget::ApplyTouchpadMutation(std::function<void(os::TouchpadSettingsSnapshot&)> mutator) {
    if (!owner_ || !mutator) {
        return;
    }
    os::TouchpadSettingsSnapshot next = owner_->touchpad_snapshot_;
    mutator(next);
    if (!os::ApplyTouchpadSettings(next)) {
        owner_->ShowToastWarning(std::wstring(TrZhEn(
            L"触控板设置应用失败",
            L"Failed to apply touchpad settings")));
    }
    owner_->touchpad_snapshot_ = os::QueryTouchpadSettings();
    RebuildRows();
}

void SettingsDialogWindow::SettingsRootWidget::ShowTouchpadSensitivityDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const uint32_t current = owner_->touchpad_snapshot_.sensitivity_level;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(5);
    auto alive = owner_->alive_token_;
    for (uint32_t level = 0u; level <= 4u; ++level) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(FormatTouchpadSensitivityLabel(level));
        item.is_checked = (level == current);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, level]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            ApplyTouchpadMutation([level](os::TouchpadSettingsSnapshot& s) {
                s.sensitivity_level = level;
            });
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

void SettingsDialogWindow::SettingsRootWidget::ShowTouchpadCursorSpeedDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const uint32_t current = owner_->touchpad_snapshot_.cursor_speed;
    static constexpr std::array<uint32_t, 5> kPresets = {4u, 7u, 10u, 14u, 18u};
    std::vector<uint32_t> speeds(kPresets.begin(), kPresets.end());
    if (std::find(speeds.begin(), speeds.end(), current) == speeds.end() &&
        current >= 1u && current <= 20u) {
        speeds.push_back(current);
        std::sort(speeds.begin(), speeds.end());
    }

    std::vector<ui::PopupMenuItem> items;
    items.reserve(speeds.size());
    auto alive = owner_->alive_token_;
    for (uint32_t speed : speeds) {
        ui::PopupMenuItem item{};
        item.label = FormatTouchpadCursorSpeedLabel(speed);
        item.is_checked = (speed == current);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, speed]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            ApplyTouchpadMutation([speed](os::TouchpadSettingsSnapshot& s) {
                s.cursor_speed = speed;
            });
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

void SettingsDialogWindow::SettingsRootWidget::ShowTouchpadScrollDirectionDropdownMenu(const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    const bool current_rev = owner_->touchpad_snapshot_.scroll_direction_reversed;
    static constexpr std::array<bool, 2> kOptions = {false, true};
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kOptions.size());
    auto alive = owner_->alive_token_;
    for (bool rev : kOptions) {
        ui::PopupMenuItem item{};
        item.label = std::wstring(FormatTouchpadScrollDirectionLabel(rev));
        item.is_checked = (rev == current_rev);
        item.is_radio_check = true;
        item.on_invoke = [this, alive, rev]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            ApplyTouchpadMutation([rev](os::TouchpadSettingsSnapshot& s) {
                s.scroll_direction_reversed = rev;
            });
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

void SettingsDialogWindow::SettingsRootWidget::ShowPrinterManageMenu(
    const std::wstring& printer_name,
    bool is_default,
    const RectI& anchor_px) {
    if (!owner_ || printer_name.empty()) return;
    EnsureSharedPopupReady();

    std::vector<ui::PopupMenuItem> items;
    items.reserve(4);
    auto alive = owner_->alive_token_;

    if (!is_default) {
        ui::PopupMenuItem def_item{};
        def_item.label = std::wstring(TrZhEn(L"设为默认打印机", L"Set as default"));
        def_item.icon = core::FluentIconGlyph::CheckMark;
        def_item.on_invoke = [this, alive, printer_name]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            SettingsDialogWindow* dlg = owner_;
            if (dlg->ctx_.threadPool != nullptr && dlg->ctx_.eventBus != nullptr) {
                std::weak_ptr<AsyncLifetime> weak_alive = alive;
                auto* bus = dlg->ctx_.eventBus;
                dlg->ctx_.threadPool->SubmitMta([dlg, weak_alive, bus, printer_name]() {
                    const bool ok = os::SetDefaultPrinterByName(printer_name);
                    bus->PostCallbackToMainThread([dlg, weak_alive, ok]() {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        if (!ok) {
                            dlg->ShowToastWarning(std::wstring(TrZhEn(
                                L"设置默认打印机失败",
                                L"Failed to set default printer")));
                        }
                        dlg->RefreshPrintersAsync();
                    });
                });
            } else {
                if (!os::SetDefaultPrinterByName(printer_name)) {
                    dlg->ShowToastWarning(std::wstring(TrZhEn(
                        L"设置默认打印机失败",
                        L"Failed to set default printer")));
                }
                dlg->RefreshPrintersAsync();
            }
        };
        items.push_back(std::move(def_item));
    }

    {
        ui::PopupMenuItem queue_item{};
        queue_item.label = std::wstring(TrZhEn(L"打开打印队列", L"Open print queue"));
        queue_item.icon = core::FluentIconGlyph::Print;
        queue_item.on_invoke = [printer_name]() {
            os::LaunchPrinterQueue(printer_name);
        };
        items.push_back(std::move(queue_item));
    }

    {
        ui::PopupMenuItem pref_item{};
        pref_item.label = std::wstring(TrZhEn(L"打印首选项", L"Printing preferences"));
        pref_item.icon = core::FluentIconGlyph::Settings;
        pref_item.on_invoke = [printer_name]() {
            os::LaunchPrinterPreferences(printer_name);
        };
        items.push_back(std::move(pref_item));
    }

    {
        ui::PopupMenuItem prop_item{};
        prop_item.label = std::wstring(TrZhEn(L"打印机属性", L"Printer properties"));
        prop_item.icon = core::FluentIconGlyph::Properties;
        prop_item.on_invoke = [printer_name]() {
            os::LaunchPrinterProperties(printer_name);
        };
        items.push_back(std::move(prop_item));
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

void SettingsDialogWindow::RefreshHardwareSnapshots() {
    touchpad_snapshot_ = os::QueryTouchpadSettings();
    mouse_snapshot_ = os::QueryMouseSettings();
    mouse_snapshot_loaded_ = true;
    hardware_loaded_ = true;
    hardware_refreshed_at_ = std::chrono::steady_clock::now();
    RefreshPrintersAsync();
}

void SettingsDialogWindow::RefreshPrintersAsync() {
    printers_loading_ = true;
    const uint64_t req_seq = ++printers_query_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            os::PrintersSnapshot snap = os::QueryPrintersSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != printers_query_seq_) {
                        return;
                    }
                    printers_snapshot_ = std::move(snap);
                    printers_loaded_ = true;
                    printers_loading_ = false;
                    printers_refreshed_at_ = std::chrono::steady_clock::now();
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Devices && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        printers_snapshot_ = os::QueryPrintersSnapshot();
        printers_loaded_ = true;
        printers_loading_ = false;
        printers_refreshed_at_ = std::chrono::steady_clock::now();
    }
}

void SettingsDialogWindow::RefreshHardwareAsync(bool force) {
    constexpr auto kTtl = std::chrono::seconds(30);
    if (!force && hardware_loaded_ && IsSnapshotFresh(hardware_refreshed_at_, kTtl)) {
        return;
    }
    if (hardware_loading_ && !force) {
        return;
    }
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        touchpad_snapshot_ = os::QueryTouchpadSettings();
        mouse_snapshot_ = os::QueryMouseSettings();
        mouse_snapshot_loaded_ = true;
        hardware_loaded_ = true;
        hardware_refreshed_at_ = std::chrono::steady_clock::now();
        return;
    }
    hardware_loading_ = true;
    const uint64_t req_seq = ++hardware_query_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
        auto tp = os::QueryTouchpadSettings();
        auto ms = os::QueryMouseSettings();
        bus->PostCallbackToMainThread(
            [this, weak_alive, req_seq, tp = std::move(tp), ms = std::move(ms)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                    req_seq != hardware_query_seq_) {
                    return;
                }
                touchpad_snapshot_ = std::move(tp);
                mouse_snapshot_ = std::move(ms);
                mouse_snapshot_loaded_ = true;
                hardware_loaded_ = true;
                hardware_loading_ = false;
                hardware_refreshed_at_ = std::chrono::steady_clock::now();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Devices && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
    });
}

void SettingsDialogWindow::RefreshMouseSettingsSnapshot() {
    mouse_snapshot_ = os::QueryMouseSettings();
    mouse_snapshot_loaded_ = true;
}

void SettingsDialogWindow::RefreshAccessibilityAndInputExtras() {
    accessibility_snapshot_ = os::QueryAccessibilitySettings();
    kbd_mouse_extras_ = os::QueryKeyboardAndMouseExtras();
    accessibility_loaded_ = true;
}

bool SettingsDialogWindow::SyncLiveDeviceInputSnapshots() {
    const os::TouchpadSettingsSnapshot next_tp = os::QueryTouchpadSettings();
    const os::MouseSettingsSnapshot next_ms = os::QueryMouseSettings();
    const os::AccessibilitySettingsSnapshot next_acc = os::QueryAccessibilitySettings();
    const os::KeyboardAndMouseExtraSnapshot next_km = os::QueryKeyboardAndMouseExtras();

    const bool touchpad_changed = !hardware_loaded_ || !(next_tp == touchpad_snapshot_);
    const bool mouse_changed = !mouse_snapshot_loaded_ ||
        next_ms.swap_buttons != mouse_snapshot_.swap_buttons ||
        next_ms.pointer_speed != mouse_snapshot_.pointer_speed ||
        next_ms.enhance_pointer_precision != mouse_snapshot_.enhance_pointer_precision ||
        next_ms.wheel_scroll_lines != mouse_snapshot_.wheel_scroll_lines;
    const bool extras_changed = !accessibility_loaded_ ||
        !(next_acc == accessibility_snapshot_) ||
        !(next_km == kbd_mouse_extras_);

    touchpad_snapshot_ = next_tp;
    hardware_loaded_ = true;
    mouse_snapshot_ = next_ms;
    mouse_snapshot_loaded_ = true;
    accessibility_snapshot_ = next_acc;
    kbd_mouse_extras_ = next_km;
    accessibility_loaded_ = true;
    return touchpad_changed || mouse_changed || extras_changed;
}

void SettingsDialogWindow::SettingsRootWidget::ShowMouseDoubleClickDropdownMenu(
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    struct Opt {
        uint32_t ms;
        const wchar_t* zh;
        const wchar_t* en;
    };
    static constexpr std::array<Opt, 8> kOpts = {{
        {900u, L"900 ms · 最慢",  L"900 ms · Slowest"},
        {800u, L"800 ms",         L"800 ms"},
        {700u, L"700 ms",         L"700 ms"},
        {600u, L"600 ms",         L"600 ms"},
        {500u, L"500 ms (默认)",  L"500 ms (Default)"},
        {400u, L"400 ms",         L"400 ms"},
        {300u, L"300 ms",         L"300 ms"},
        {200u, L"200 ms · 最快",  L"200 ms · Fastest"},
    }};
    const uint32_t current = owner_->kbd_mouse_extras_.double_click_time_ms;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kOpts.size());
    auto alive = owner_->alive_token_;
    for (const auto& opt : kOpts) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(TrZhEn(opt.zh, opt.en));
        it.is_checked = (current == opt.ms);
        it.is_radio_check = true;
        const uint32_t val = opt.ms;
        it.on_invoke = [this, alive, val]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetMouseDoubleClickTimeMs(val)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"鼠标双击速度设置失败", L"Failed to update double-click speed")));
            }
            owner_->RefreshAccessibilityAndInputExtras();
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

void SettingsDialogWindow::SettingsRootWidget::ShowKeyboardDelayDropdownMenu(
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    struct Opt {
        uint32_t delay;
        const wchar_t* zh;
        const wchar_t* en;
    };
    static constexpr std::array<Opt, 4> kOpts = {{
        {0u, L"0.25 秒 · 最短",  L"0.25 s · Shortest"},
        {1u, L"0.5 秒 (默认)",   L"0.5 s (Default)"},
        {2u, L"0.75 秒",         L"0.75 s"},
        {3u, L"1.0 秒 · 最长",   L"1.0 s · Longest"},
    }};
    const uint32_t current = owner_->kbd_mouse_extras_.keyboard_delay;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kOpts.size());
    auto alive = owner_->alive_token_;
    for (const auto& opt : kOpts) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(TrZhEn(opt.zh, opt.en));
        it.is_checked = (current == opt.delay);
        it.is_radio_check = true;
        const uint32_t val = opt.delay;
        it.on_invoke = [this, alive, val]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetKeyboardRepeatDelay(val)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"重复延迟设置失败", L"Failed to update repeat delay")));
            }
            owner_->RefreshAccessibilityAndInputExtras();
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

void SettingsDialogWindow::SettingsRootWidget::ShowKeyboardSpeedDropdownMenu(
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    struct Opt {
        uint32_t speed;
        const wchar_t* zh;
        const wchar_t* en;
    };
    static constexpr std::array<Opt, 5> kOpts = {{
        {0u,  L"约 3 字/秒 · 最慢",   L"~3 chars/s · Slowest"},
        {6u,  L"约 8 字/秒",          L"~8 chars/s"},
        {14u, L"约 15 字/秒",         L"~15 chars/s"},
        {22u, L"约 22 字/秒",         L"~22 chars/s"},
        {31u, L"约 30 字/秒 (默认)",  L"~30 chars/s (Default)"},
    }};
    const uint32_t current = owner_->kbd_mouse_extras_.keyboard_speed;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kOpts.size());
    auto alive = owner_->alive_token_;
    for (const auto& opt : kOpts) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(TrZhEn(opt.zh, opt.en));
        it.is_checked = (current == opt.speed);
        it.is_radio_check = true;
        const uint32_t val = opt.speed;
        it.on_invoke = [this, alive, val]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetKeyboardRepeatSpeed(val)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"重复速率设置失败", L"Failed to update repeat rate")));
            }
            owner_->RefreshAccessibilityAndInputExtras();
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

void SettingsDialogWindow::SettingsRootWidget::ShowCaretBlinkDropdownMenu(
    const RectI& anchor_px) {
    if (!owner_) return;
    EnsureSharedPopupReady();

    struct Opt {
        int32_t ms;
        const wchar_t* zh;
        const wchar_t* en;
    };
    static constexpr std::array<Opt, 5> kOpts = {{
        {1000, L"1000 ms · 最慢", L"1000 ms · Slowest"},
        {800,  L"800 ms",         L"800 ms"},
        {530,  L"530 ms (默认)",  L"530 ms (Default)"},
        {350,  L"350 ms",         L"350 ms"},
        {200,  L"200 ms · 最快",  L"200 ms · Fastest"},
    }};
    const int32_t current = owner_->kbd_mouse_extras_.caret_blink_rate_ms;
    std::vector<ui::PopupMenuItem> items;
    items.reserve(kOpts.size());
    auto alive = owner_->alive_token_;
    for (const auto& opt : kOpts) {
        ui::PopupMenuItem it{};
        it.label = std::wstring(TrZhEn(opt.zh, opt.en));
        it.is_checked = (current == opt.ms);
        it.is_radio_check = true;
        const int32_t val = opt.ms;
        it.on_invoke = [this, alive, val]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
            if (!os::SetCaretBlinkRateMs(val)) {
                owner_->ShowToastWarning(std::wstring(TrZhEn(
                    L"光标闪烁速度设置失败", L"Failed to update cursor blink speed")));
            }
            owner_->RefreshAccessibilityAndInputExtras();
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

void SettingsDialogWindow::EnsureBluetoothLoaded() {
    if (ctx_.bluetoothService == nullptr) {
        bluetooth_snapshot_loaded_ = true;
        return;
    }
    if (!ctx_.bluetoothService->IsRunning()) {
        (void)ctx_.bluetoothService->Start();
    }
    bluetooth_snapshot_ = ctx_.bluetoothService->GetSnapshot();
    bluetooth_snapshot_loaded_ = true;
    ctx_.bluetoothService->RequestRefreshAsync();
}

void SettingsDialogWindow::OnBluetoothStateChanged(const os::BluetoothSnapshot& snapshot) {
    bluetooth_snapshot_ = snapshot;
    bluetooth_snapshot_loaded_ = true;
    if (!bt_confirm_unpair_id_.empty()) {
        bool still_paired = false;
        for (const auto& d : bluetooth_snapshot_.devices) {
            if (d.is_paired && d.id == bt_confirm_unpair_id_) {
                still_paired = true;
                break;
            }
        }
        if (!still_paired) {
            bt_confirm_unpair_id_.clear();
        }
    }
    if (!bt_expanded_device_id_.empty()) {
        bool still_paired = false;
        for (const auto& d : bluetooth_snapshot_.devices) {
            if (d.is_paired && d.id == bt_expanded_device_id_) {
                still_paired = true;
                break;
            }
        }
        if (!still_paired) {
            bt_expanded_device_id_.clear();
        }
    }
    if (is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::Devices && root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::LaunchBluetoothFileTransfer() {
    os::LaunchRequest req{};
    req.target = L"fsquirt.exe";
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

} // namespace liteshell::modules
