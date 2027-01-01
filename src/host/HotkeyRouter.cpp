#include "os/pch.h"
#include "common/I18n.h"
#include "common/Logger.h"
#include "host/HotkeyRouter.h"
#include "os/services/AccessibilityAndInputService.h"
#include "os/system/UiAccessClient.h"
#include "shell_view/DesktopNamespaceModel.h"

namespace liteshell::host {

namespace {

HotkeyRouter* g_active_hotkey_router = nullptr;

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] uint16_t PackHotkeyChordKey(os::HotkeyChord chord) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(chord.modifiers) << 8u) | chord.vk_code);
}

} // namespace

HotkeyRouter::HotkeyRouter() = default;

HotkeyRouter::~HotkeyRouter() noexcept {
    Shutdown();
}

bool HotkeyRouter::Initialize(
    HWND host_message_hwnd,
    os::InputHookThread* input_hook,
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    os::WorkAreaManager* work_area_mgr,
    WindowSnapManager* snap_manager,
    HostExitCallback host_exit_cb) {
    if (initialized_) {
        return true;
    }

    host_message_hwnd_ = host_message_hwnd;
    input_hook_ = input_hook;
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    work_area_mgr_ = work_area_mgr;
    snap_manager_ = snap_manager;
    host_exit_cb_ = std::move(host_exit_cb);
    g_active_hotkey_router = this;

    if (event_bus_ != nullptr) {
        config_reload_sub_ = event_bus_->SubscribeScoped<events::ConfigReloadedEvent>(
            [this](const events::ConfigReloadedEvent& ev) {
                if (HasReloadDomain(
                        ev.domainMask,
                        ConfigReloadDomain::Config | ConfigReloadDomain::Hotkeys)) {
                    ReloadBindings(true);
                }
            });

        occlusion_sub_ = event_bus_->SubscribeScoped<events::MonitorOcclusionChangedEvent>(
            [this](const events::MonitorOcclusionChangedEvent& ev) {
                OnMonitorOcclusionChanged(ev);
            });
    }

    foreground_hook_ = ::SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND,
        EVENT_SYSTEM_FOREGROUND,
        nullptr,
        &HotkeyRouter::ForegroundWinEventProc,
        0,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    ReloadBindings(true);
    initialized_ = true;
    return true;
}

void HotkeyRouter::Shutdown() noexcept {
    if (!initialized_) {
        return;
    }

    if (foreground_hook_ != nullptr) {
        ::UnhookWinEvent(foreground_hook_);
        foreground_hook_ = nullptr;
    }

    if (g_active_hotkey_router == this) {
        g_active_hotkey_router = nullptr;
    }

    config_reload_sub_.Reset();
    occlusion_sub_.Reset();

    if (input_hook_ != nullptr) {
        input_hook_->ClearAllShortcuts();
        input_hook_->SetSingleWinKeyEnabled(false);
    }

    monitor_occlusions_.clear();
    host_exit_cb_ = nullptr;
    snap_manager_ = nullptr;
    work_area_mgr_ = nullptr;
    thread_pool_ = nullptr;
    event_bus_ = nullptr;
    config_center_ = nullptr;
    input_hook_ = nullptr;
    host_message_hwnd_ = nullptr;
    initialized_ = false;
}

void HotkeyRouter::ReloadBindings(bool report_conflicts_osd) {
    if (input_hook_ == nullptr) {
        return;
    }

    core::HotkeysConfig hk_cfg{};
    bool enable_launcher_plugin = true;
    bool enable_clipboard_plugin = true;
    if (config_center_ != nullptr) {
        hk_cfg = config_center_->GetHotkeysConfig();
        const auto& app_cfg = config_center_->GetConfig();
        enable_launcher_plugin = app_cfg.launcher_plugin.enabled;
        enable_clipboard_plugin = app_cfg.clipboard_plugin.enabled;
    }

    options_ = hk_cfg.options;
    const auto& b = hk_cfg.bindings;

    passthrough_whitelist_lower_.clear();
    for (const std::string& raw_name : hk_cfg.fullscreen_whitelist) {
        std::wstring wide = os::FileSystemUtils::Utf8ToWide(raw_name);
        std::wstring base = std::filesystem::path(wide).filename().wstring();
        std::transform(base.begin(), base.end(), base.begin(), ::towlower);
        if (!base.empty()) {
            passthrough_whitelist_lower_.push_back(std::move(base));
        }
    }

    input_hook_->SetWinComboPassthroughEnabled(options_.passthrough_in_fullscreen_remote_vm);
    input_hook_->SetPassthroughProcessWhitelist(hk_cfg.fullscreen_whitelist);
    input_hook_->ClearAllShortcuts();

    std::unordered_map<uint16_t, std::string> registered_chords;
    std::wstring conflict_or_error_msg;

    // 1. Single Win key or custom Start Menu hotkey
    const std::string_view start_str = TrimAsciiWhitespace(b.toggle_start_menu);
    if (start_str.empty()) {
        single_win_configured_ = false;
    } else if (EqualsIgnoreCaseAscii(start_str, "Win") ||
               EqualsIgnoreCaseAscii(start_str, "LWin") ||
               EqualsIgnoreCaseAscii(start_str, "RWin")) {
        single_win_configured_ = true;
    } else {
        single_win_configured_ = false;
        if (auto chord = os::ParseHotkeyString(start_str)) {
            registered_chords[PackHotkeyChordKey(*chord)] = "toggle_start_menu";
            input_hook_->RegisterShortcut(
                static_cast<uint32_t>(HotkeyActionId::ToggleStartMenu),
                *chord,
                false);
        } else {
            LS_LOG_WARN("Hotkey", "Invalid toggle_start_menu chord: \"{}\"", start_str);
            if (conflict_or_error_msg.empty()) {
                const std::wstring start_wide = os::FileSystemUtils::Utf8ToWide(start_str);
                conflict_or_error_msg = I18n::IsEnglish()
                    ? std::format(L"Invalid hotkey in hotkeys.toml: toggle_start_menu = \"{}\"", start_wide)
                    : ZhUiStr(std::format(L"hotkeys.toml 无效热键: toggle_start_menu = \"{}\"", start_wide));
            }
        }
    }

    UpdateEffectiveSingleWinState();

    // Helper lambda to bind a named action
    auto bind_action = [&](std::string_view key_name,
                           std::string_view chord_str_raw,
                           HotkeyActionId action_id,
                           bool allow_os_hotkey = true) {
        const std::string_view trimmed = TrimAsciiWhitespace(chord_str_raw);
        if (trimmed.empty()) {
            return; // Empty string "" disables this shortcut
        }

        const auto parsed = os::ParseHotkeyString(trimmed);
        if (!parsed.has_value()) {
            LS_LOG_WARN("Hotkey", "Syntax error in hotkeys.toml: {} = \"{}\"", key_name, trimmed);
            if (conflict_or_error_msg.empty()) {
                const std::wstring key_wide = os::FileSystemUtils::Utf8ToWide(key_name);
                const std::wstring chord_wide = os::FileSystemUtils::Utf8ToWide(trimmed);
                conflict_or_error_msg = I18n::IsEnglish()
                    ? std::format(L"Syntax error in hotkeys.toml: {} = \"{}\"", key_wide, chord_wide)
                    : ZhUiStr(std::format(L"hotkeys.toml 语法错误: {} = \"{}\"", key_wide, chord_wide));
            }
            return;
        }

        const uint16_t packed = PackHotkeyChordKey(*parsed);
        auto [it, inserted] = registered_chords.emplace(packed, std::string(key_name));
        if (!inserted) {
            LS_LOG_WARN(
                "Hotkey",
                "Conflict: {} and {} both bind \"{}\"",
                key_name,
                it->second,
                trimmed);
            if (conflict_or_error_msg.empty()) {
                const std::wstring key_wide = os::FileSystemUtils::Utf8ToWide(key_name);
                const std::wstring other_wide = os::FileSystemUtils::Utf8ToWide(it->second);
                const std::wstring chord_wide = os::FileSystemUtils::Utf8ToWide(trimmed);
                conflict_or_error_msg = I18n::IsEnglish()
                    ? std::format(L"Hotkey conflict: {} and {} both bind \"{}\"", key_wide, other_wide, chord_wide)
                    : ZhUiStr(std::format(L"热键冲突: {} 与 {} 均绑定了 \"{}\"", key_wide, other_wide, chord_wide));
            }
            return;
        }

        // First-track RegisterHotKey can be used for non-Win custom chords,
        // except emergency hotkeys which stay on WH_KEYBOARD_LL so Watchdog can also hold RegisterHotKey.
        const bool prefer_os_hotkey =
            allow_os_hotkey && ((parsed->modifiers & os::kModWin) == 0);
        input_hook_->RegisterShortcut(
            static_cast<uint32_t>(action_id),
            *parsed,
            prefer_os_hotkey);
    };

    // Core panels & cohesive plugins
    if (enable_launcher_plugin) {
        bind_action("toggle_launcher", b.toggle_launcher, HotkeyActionId::ToggleLauncher);
    }
    if (enable_clipboard_plugin) {
        bind_action("toggle_clipboard", b.toggle_clipboard, HotkeyActionId::ToggleClipboard);
    }
    bind_action("open_file_manager", b.open_file_manager, HotkeyActionId::OpenFileManager);
    bind_action("toggle_quick_settings", b.toggle_quick_settings, HotkeyActionId::ToggleQuickSettings);
    bind_action("toggle_calendar", b.toggle_calendar, HotkeyActionId::ToggleCalendar);
    bind_action("open_winx_menu", b.open_winx_menu, HotkeyActionId::OpenWinXMenu);

    // System tools bridge
    bind_action("open_run_dialog", b.open_run_dialog, HotkeyActionId::OpenRunDialog);
    bind_action("open_system_settings", b.open_system_settings, HotkeyActionId::OpenSystemSettings);
    bind_action("screen_snip", b.screen_snip, HotkeyActionId::ScreenSnip);
    bind_action("screen_snip_alt", b.screen_snip_alt, HotkeyActionId::ScreenSnipAlt);

    // Desktop & taskbar window batch arrangement
    bind_action("show_desktop", b.show_desktop, HotkeyActionId::ShowDesktop);
    bind_action("minimize_all", b.minimize_all, HotkeyActionId::MinimizeAll);
    bind_action("restore_all", b.restore_all, HotkeyActionId::RestoreAll);
    bind_action("minimize_others", b.minimize_others, HotkeyActionId::MinimizeOthers);

    // Virtual workspaces
    bind_action("toggle_task_view", b.toggle_task_view, HotkeyActionId::ToggleTaskView);
    bind_action("workspace_prev", b.workspace_prev, HotkeyActionId::WorkspaceSwitchPrev);
    bind_action("workspace_next", b.workspace_next, HotkeyActionId::WorkspaceSwitchNext);
    bind_action("workspace_create", b.workspace_create, HotkeyActionId::WorkspaceCreate);
    bind_action("workspace_close", b.workspace_close, HotkeyActionId::WorkspaceClose);

    // Keyboard window snap & cross-monitor migration
    bind_action("snap_left", b.snap_left, HotkeyActionId::SnapLeft);
    bind_action("snap_right", b.snap_right, HotkeyActionId::SnapRight);
    bind_action("snap_up_or_maximize", b.snap_up_or_maximize, HotkeyActionId::SnapUpOrMaximize);
    bind_action("snap_down_or_minimize", b.snap_down_or_minimize, HotkeyActionId::SnapDownOrMinimize);
    bind_action("move_monitor_left", b.move_monitor_left, HotkeyActionId::MoveMonitorLeft);
    bind_action("move_monitor_right", b.move_monitor_right, HotkeyActionId::MoveMonitorRight);

    // Emergency rescue & shell fallback hotkeys via WH_KEYBOARD_LL (works both with and without Watchdog,
    // never collides with Watchdog's RegisterHotKey, and bypasses UIPI / third-party hotkey conflicts).
    bind_action(
        "watchdog_restart_host",
        b.watchdog_restart_host,
        HotkeyActionId::EmergencyRestartHost,
        false);
    bind_action(
        "watchdog_fallback_explorer",
        b.watchdog_fallback_explorer,
        HotkeyActionId::EmergencyFallbackExplorer,
        false);

    // Register fallback alias Win+Q for Launcher and native Windows 11 system hotkeys when unoccupied
    auto register_if_unoccupied = [&](os::HotkeyChord chord,
                                      std::string_view key_name,
                                      HotkeyActionId action_id) {
        const uint16_t packed = PackHotkeyChordKey(chord);
        if (registered_chords.emplace(packed, std::string(key_name)).second) {
            input_hook_->RegisterShortcut(
                static_cast<uint32_t>(action_id),
                chord,
                false);
        }
    };

    if (enable_launcher_plugin) {
        register_if_unoccupied(
            os::HotkeyChord{os::kModWin, 'Q'},
            "toggle_launcher_alt",
            HotkeyActionId::ToggleLauncher);
    }

    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModShift), 'R'},
        "screen_record",
        HotkeyActionId::ScreenRecord);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModShift), 'T'},
        "text_extractor",
        HotkeyActionId::TextExtractor);
    register_if_unoccupied(
        os::HotkeyChord{os::kModWin, static_cast<uint8_t>(VK_PAUSE)},
        "open_about_settings",
        HotkeyActionId::OpenAboutSettings);
    register_if_unoccupied(
        os::HotkeyChord{os::kModWin, 'U'},
        "open_accessibility",
        HotkeyActionId::OpenAccessibility);
    register_if_unoccupied(
        os::HotkeyChord{os::kModWin, 'P'},
        "open_project_display",
        HotkeyActionId::OpenProjectDisplay);
    register_if_unoccupied(
        os::HotkeyChord{os::kModWin, 'K'},
        "open_cast_settings",
        HotkeyActionId::OpenCastSettings);
    register_if_unoccupied(
        os::HotkeyChord{os::kModWin, 'G'},
        "open_game_bar",
        HotkeyActionId::OpenGameBar);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModCtrl), 'V'},
        "open_audio_output",
        HotkeyActionId::OpenAudioOutput);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModAlt), 'K'},
        "toggle_mic_mute",
        HotkeyActionId::ToggleMicMute);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModCtrl), 'C'},
        "toggle_color_filter",
        HotkeyActionId::ToggleColorFilter);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModCtrl), 'O'},
        "open_on_screen_keyboard",
        HotkeyActionId::OpenOnScreenKeyboard);
    register_if_unoccupied(
        os::HotkeyChord{os::kModWin, static_cast<uint8_t>(VK_SNAPSHOT)},
        "full_screen_screenshot",
        HotkeyActionId::FullScreenScreenshot);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModAlt), static_cast<uint8_t>(VK_UP)},
        "snap_top_half",
        HotkeyActionId::SnapTopHalf);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModAlt), static_cast<uint8_t>(VK_DOWN)},
        "snap_bottom_half",
        HotkeyActionId::SnapBottomHalf);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModShift), static_cast<uint8_t>(VK_UP)},
        "stretch_vertical",
        HotkeyActionId::StretchVertical);
    register_if_unoccupied(
        os::HotkeyChord{static_cast<uint8_t>(os::kModWin | os::kModShift), static_cast<uint8_t>(VK_DOWN)},
        "restore_or_minimize_vertical",
        HotkeyActionId::RestoreOrMinimizeVertical);

    // Win + 1~9/0 (+Shift/Ctrl/Alt) Taskbar first 10 slot hotkeys
    if (options_.enable_taskbar_num_hotkeys) {
        constexpr std::array<uint8_t, 10> kSlotVks = {
            '1', '2', '3', '4', '5', '6', '7', '8', '9', '0'};
        constexpr std::array<std::pair<events::SlotModifier, uint8_t>, 4> kSlotMods = {{
            {events::SlotModifier::None, os::kModWin},
            {events::SlotModifier::Shift, static_cast<uint8_t>(os::kModWin | os::kModShift)},
            {events::SlotModifier::Ctrl, static_cast<uint8_t>(os::kModWin | os::kModCtrl)},
            {events::SlotModifier::Alt, static_cast<uint8_t>(os::kModWin | os::kModAlt)},
        }};

        for (const auto& [slot_mod, mod_mask] : kSlotMods) {
            for (uint8_t slot_idx = 0; slot_idx < 10; ++slot_idx) {
                const os::HotkeyChord chord{mod_mask, kSlotVks[slot_idx]};
                const uint16_t packed = PackHotkeyChordKey(chord);
                if (registered_chords.find(packed) != registered_chords.end()) {
                    continue;
                }
                const uint32_t action_id =
                    static_cast<uint32_t>(HotkeyActionId::TaskbarSlotBase) +
                    static_cast<uint32_t>(slot_mod) * 10u +
                    slot_idx;
                input_hook_->RegisterShortcut(action_id, chord, false);
            }
        }
    }

    if (report_conflicts_osd && !conflict_or_error_msg.empty() && event_bus_ != nullptr) {
        uint32_t toast_ms = 3000;
        if (config_center_ != nullptr) {
            const int32_t cfg_ms = config_center_->GetConfig().flyouts.osd_toast_timeout_ms;
            if (cfg_ms >= 500) {
                toast_ms = static_cast<uint32_t>(cfg_ms);
            }
        }
        events::ShowMiniOsdEvent osd{};
        osd.kind = events::MiniOsdKind::ToastWarning;
        osd.messageText = std::move(conflict_or_error_msg);
        osd.durationMs = toast_ms;
        // Post asynchronously so initial boot conflicts are delivered once FlyoutsModule is started
        event_bus_->PostToMainThread(std::move(osd));
    }
}

void CALLBACK HotkeyRouter::ForegroundWinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND /*hwnd*/,
    LONG id_object,
    LONG id_child,
    DWORD /*id_event_thread*/,
    DWORD /*time_ms*/) noexcept {
    if (event == EVENT_SYSTEM_FOREGROUND && id_object == OBJID_WINDOW &&
        id_child == CHILDID_SELF && g_active_hotkey_router != nullptr) {
        g_active_hotkey_router->UpdateEffectiveSingleWinState();
    }
}

void HotkeyRouter::OnMonitorOcclusionChanged(const events::MonitorOcclusionChangedEvent& ev) {
    if (ev.monitor != nullptr) {
        monitor_occlusions_[ev.monitor] = ev.state;
    }
    UpdateEffectiveSingleWinState();
}

void HotkeyRouter::UpdateEffectiveSingleWinState() noexcept {
    if (input_hook_ == nullptr) {
        return;
    }

    bool enable_single_win = single_win_configured_;
    if (enable_single_win) {
        const events::OcclusionState occ = GetActiveMonitorOcclusion();
        if (options_.suppress_lone_win_in_fullscreen_game &&
            occ == events::OcclusionState::FullscreenExclusiveGame) {
            enable_single_win = false;
        }
        if (options_.passthrough_in_fullscreen_remote_vm &&
            occ == events::OcclusionState::FullscreenRemoteOrVm) {
            enable_single_win = false;
        }
    }

    input_hook_->SetSingleWinKeyEnabled(enable_single_win);
}

HMONITOR HotkeyRouter::ResolveActiveMonitor() const noexcept {
    const HWND fg = ::GetForegroundWindow();
    if (fg != nullptr && ::IsWindow(fg) &&
        ::IsWindowVisible(fg) && !::IsIconic(fg)) {
        const HMONITOR mon = ::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        if (mon != nullptr) {
            return mon;
        }
    }

    POINT pt{};
    if (::GetCursorPos(&pt) != FALSE) {
        return ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }

    const POINT origin{0, 0};
    return ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

events::OcclusionState HotkeyRouter::GetActiveMonitorOcclusion() const noexcept {
    const HMONITOR active_mon = ResolveActiveMonitor();
    auto it = monitor_occlusions_.find(active_mon);
    if (it != monitor_occlusions_.end()) {
        return it->second;
    }

    if (IsForegroundFullscreenRemoteOrVm()) {
        return events::OcclusionState::FullscreenRemoteOrVm;
    }
    if (IsForegroundFullscreenExclusiveGame(active_mon)) {
        return events::OcclusionState::FullscreenExclusiveGame;
    }
    return events::OcclusionState::Normal;
}

bool HotkeyRouter::IsForegroundFullscreenRemoteOrVm() const noexcept {
    const HWND fg = ::GetForegroundWindow();
    if (fg == nullptr || !::IsWindowVisible(fg) || ::IsIconic(fg)) {
        return false;
    }

    const HMONITOR mon = ::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (!os::WorkAreaManager::DoesWindowCoverMonitor(fg, mon)) {
        return false;
    }

    wchar_t class_buf[256]{};
    ::GetClassNameW(fg, class_buf, static_cast<int>(std::size(class_buf)));
    const std::wstring_view cls(class_buf);

    // Fast-path well-known RDP container window classes
    if (cls == L"TscShellContainerClass" || cls == L"IHWindowClass") {
        return true;
    }

    // Query fullscreen foreground executable name to cover mstsc, modern Remote Desktop (msrdc),
    // Hyper-V (vmconnect.exe uses WinForms classes), VMware, VirtualBox, QEMU, and user whitelist.
    DWORD pid = 0;
    ::GetWindowThreadProcessId(fg, &pid);
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return false;
    }

    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hproc == nullptr) {
        return cls == L"VMPlayerFrame" || cls == L"VMUIFrame";
    }

    wchar_t exe_path[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(exe_path));
    const BOOL ok = ::QueryFullProcessImageNameW(hproc, 0, exe_path, &len);
    ::CloseHandle(hproc);
    if (ok == FALSE || len == 0) {
        return cls == L"VMPlayerFrame" || cls == L"VMUIFrame";
    }

    std::wstring exe_name = std::filesystem::path(std::wstring_view(exe_path, len)).filename().wstring();
    std::transform(exe_name.begin(), exe_name.end(), exe_name.begin(), ::towlower);

    if (exe_name == L"mstsc.exe" ||
        exe_name == L"msrdc.exe" ||
        exe_name == L"msrdcw.exe" ||
        exe_name == L"vmconnect.exe" ||
        exe_name == L"vmware-vmx.exe" ||
        exe_name == L"vmware-remotemks.exe" ||
        exe_name == L"vmware.exe" ||
        exe_name == L"vmplayer.exe" ||
        exe_name == L"virtualboxvm.exe" ||
        exe_name == L"virtualbox.exe" ||
        exe_name.starts_with(L"qemu-system-")) {
        return true;
    }

    for (const auto& custom : passthrough_whitelist_lower_) {
        if (exe_name == custom) {
            return true;
        }
    }
    return false;
}

bool HotkeyRouter::IsForegroundFullscreenExclusiveGame(HMONITOR active_mon) const noexcept {
    if (active_mon == nullptr) {
        return false;
    }
    return os::WorkAreaManager::IsMonitorRunningFullscreenApp(active_mon) &&
           !IsForegroundFullscreenRemoteOrVm();
}

void HotkeyRouter::DispatchHotkeyAction(uint32_t raw_action_id) {
    // Emergency rescue hotkeys bypass all fullscreen game / RDP passthrough guards
    if (raw_action_id == static_cast<uint32_t>(HotkeyActionId::EmergencyRestartHost)) {
        if (host_exit_cb_) {
            host_exit_cb_(HostExitCode::RestartRequested);
        }
        return;
    }
    if (raw_action_id == static_cast<uint32_t>(HotkeyActionId::EmergencyFallbackExplorer)) {
        if (host_exit_cb_) {
            host_exit_cb_(HostExitCode::FallbackToExplorer);
        }
        return;
    }

    if (event_bus_ == nullptr) {
        return;
    }

    const HMONITOR active_mon = ResolveActiveMonitor();
    const events::OcclusionState occ = GetActiveMonitorOcclusion();

    // 3.7.5 Fullscreen Remote Desktop / VM Passthrough guard
    if (options_.passthrough_in_fullscreen_remote_vm &&
        (occ == events::OcclusionState::FullscreenRemoteOrVm || IsForegroundFullscreenRemoteOrVm())) {
        return;
    }

    // Map InputHookThread::kSingleWinKeyActionId to HotkeyActionId::ToggleStartMenu
    HotkeyActionId action = HotkeyActionId::None;
    if (raw_action_id == os::InputHookThread::kSingleWinKeyActionId) {
        if (!single_win_configured_) {
            return;
        }
        // 3.7.5 Fullscreen Exclusive Game lone-Win suppression guard
        if (options_.suppress_lone_win_in_fullscreen_game &&
            (occ == events::OcclusionState::FullscreenExclusiveGame ||
             IsForegroundFullscreenExclusiveGame(active_mon))) {
            return;
        }
        action = HotkeyActionId::ToggleStartMenu;
    } else {
        action = static_cast<HotkeyActionId>(raw_action_id);
    }

    auto request_flyout_toggle = [&](events::FlyoutKind kind) {
        events::RequestToggleFlyoutEvent ev{};
        ev.target = kind;
        ev.mode = events::FlyoutToggleMode::Toggle;
        ev.anchorMonitor = active_mon;
        ev.fromKeyboard = true;
        event_bus_->Publish(ev);
    };

    auto request_batch_arrange = [&](events::WindowBatchArrangeMode mode) {
        events::RequestDismissAllFlyoutsEvent dismiss{};
        event_bus_->Publish(dismiss);

        events::RequestShowDesktopToggleEvent ev{};
        ev.mode = mode;
        event_bus_->Publish(ev);
    };

    if (raw_action_id >= static_cast<uint32_t>(HotkeyActionId::TaskbarSlotBase) &&
        raw_action_id <= static_cast<uint32_t>(HotkeyActionId::TaskbarSlotMax)) {
        const uint32_t offset =
            raw_action_id - static_cast<uint32_t>(HotkeyActionId::TaskbarSlotBase);
        const auto mod = static_cast<events::SlotModifier>(offset / 10u);
        const auto slot_index = static_cast<uint8_t>(offset % 10u);

        events::RequestTaskbarSlotActionEvent slot_ev{};
        slot_ev.slotIndex = slot_index;
        slot_ev.mod = mod;
        event_bus_->Publish(slot_ev);
        return;
    }

    switch (action) {
        case HotkeyActionId::ToggleStartMenu:
            request_flyout_toggle(events::FlyoutKind::StartMenu);
            break;
        case HotkeyActionId::ToggleLauncher:
            request_flyout_toggle(events::FlyoutKind::Launcher);
            break;
        case HotkeyActionId::ToggleClipboard:
            request_flyout_toggle(events::FlyoutKind::Clipboard);
            break;
        case HotkeyActionId::ToggleQuickSettings:
            request_flyout_toggle(events::FlyoutKind::QuickSettings);
            break;
        case HotkeyActionId::ToggleCalendar:
            request_flyout_toggle(events::FlyoutKind::Calendar);
            break;
        case HotkeyActionId::OpenWinXMenu:
            request_flyout_toggle(events::FlyoutKind::WinXMenu);
            break;
        case HotkeyActionId::OpenFileManager:
            OpenConfiguredFileManagerWindow(active_mon);
            break;

        case HotkeyActionId::OpenRunDialog:
            request_flyout_toggle(events::FlyoutKind::RunDialog);
            break;
        case HotkeyActionId::OpenSystemSettings: {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::ScreenSnip: {
            events::RequestDismissAllFlyoutsEvent dismiss{};
            event_bus_->Publish(dismiss);
            event_bus_->Publish(events::RequestScreenCaptureEvent{events::ScreenCaptureKind::Snip});
            break;
        }
        case HotkeyActionId::ScreenSnipAlt: {
            events::RequestDismissAllFlyoutsEvent dismiss{};
            event_bus_->Publish(dismiss);
            event_bus_->Publish(events::RequestScreenCaptureEvent{events::ScreenCaptureKind::Snip});
            break;
        }
        case HotkeyActionId::ScreenRecord: {
            events::RequestDismissAllFlyoutsEvent dismiss{};
            event_bus_->Publish(dismiss);
            event_bus_->Publish(events::RequestScreenCaptureEvent{events::ScreenCaptureKind::Record});
            break;
        }
        case HotkeyActionId::TextExtractor: {
            events::RequestDismissAllFlyoutsEvent dismiss{};
            event_bus_->Publish(dismiss);
            event_bus_->Publish(events::RequestScreenCaptureEvent{events::ScreenCaptureKind::TextExtract});
            break;
        }
        case HotkeyActionId::FullScreenScreenshot: {
            events::RequestDismissAllFlyoutsEvent dismiss{};
            event_bus_->Publish(dismiss);
            event_bus_->Publish(events::RequestScreenCaptureEvent{events::ScreenCaptureKind::FullScreenSave});
            break;
        }
        case HotkeyActionId::OpenAboutSettings: {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            ev.settingsTab = events::SettingsTargetTab::About;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::OpenAccessibility: {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            ev.settingsTab = events::SettingsTargetTab::Devices;
            ev.settingsAnchorKey = "accessibility";
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::OpenProjectDisplay: {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::QuickSettings;
            ev.mode = events::FlyoutToggleMode::Toggle;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            ev.quickSettingsPage = events::QuickSettingsTargetPage::Projection;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::OpenCastSettings: {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::QuickSettings;
            ev.mode = events::FlyoutToggleMode::Toggle;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            ev.quickSettingsPage = events::QuickSettingsTargetPage::Cast;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::OpenGameBar: {
            events::RequestDismissAllFlyoutsEvent dismiss{};
            event_bus_->Publish(dismiss);
            os::ProcessLauncher::OpenUriAsync(L"ms-gamebar://");
            break;
        }
        case HotkeyActionId::OpenAudioOutput: {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::QuickSettings;
            ev.mode = events::FlyoutToggleMode::Toggle;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            ev.quickSettingsPage = events::QuickSettingsTargetPage::AudioOutput;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::ToggleMicMute: {
            events::RequestMicMuteToggleEvent ev{};
            ev.anchorMonitor = active_mon;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::ToggleColorFilter: {
            core::EventBus* bus = event_bus_;
            auto run_toggle = [bus]() {
                bool now_active = false;
                if (os::ToggleColorFilterIfHotkeyEnabled(&now_active) && bus != nullptr) {
                    events::ShowMiniOsdEvent osd{};
                    osd.kind = events::MiniOsdKind::ToastSuccess;
                    osd.messageText = std::wstring(
                        now_active
                            ? TrZhEn(L"颜色滤镜已开启", L"Color filters enabled")
                            : TrZhEn(L"颜色滤镜已关闭", L"Color filters disabled"));
                    osd.durationMs = 1500;
                    bus->PostToMainThread(std::move(osd));
                }
            };
            if (thread_pool_ != nullptr) {
                thread_pool_->SubmitMta(std::move(run_toggle));
            } else {
                run_toggle();
            }
            break;
        }
        case HotkeyActionId::OpenOnScreenKeyboard: {
            HWND osk_hwnd = ::FindWindowW(L"OSKMainClass", nullptr);
            if (osk_hwnd != nullptr && ::IsWindow(osk_hwnd) != FALSE) {
                (void)os::uiaccess::PostMessageWithFallback(osk_hwnd, WM_CLOSE, 0, 0);
            } else {
                os::LaunchRequest req{};
                req.target = L"osk.exe";
                req.kind = os::LaunchTargetKind::Win32App;
                req.target_monitor = active_mon;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            }
            break;
        }
        case HotkeyActionId::SnapTopHalf:
            if (snap_manager_ != nullptr) {
                snap_manager_->SnapForegroundTopHalf();
            }
            break;
        case HotkeyActionId::SnapBottomHalf:
            if (snap_manager_ != nullptr) {
                snap_manager_->SnapForegroundBottomHalf();
            }
            break;
        case HotkeyActionId::StretchVertical:
            if (snap_manager_ != nullptr) {
                snap_manager_->StretchForegroundVertically();
            }
            break;
        case HotkeyActionId::RestoreOrMinimizeVertical:
            if (snap_manager_ != nullptr) {
                snap_manager_->RestoreOrMinimizeForegroundVertically();
            }
            break;

        case HotkeyActionId::ShowDesktop:
            request_batch_arrange(events::WindowBatchArrangeMode::ToggleShowDesktop);
            break;
        case HotkeyActionId::MinimizeAll:
            request_batch_arrange(events::WindowBatchArrangeMode::MinimizeAll);
            break;
        case HotkeyActionId::RestoreAll:
            request_batch_arrange(events::WindowBatchArrangeMode::RestoreAll);
            break;
        case HotkeyActionId::MinimizeOthers:
            request_batch_arrange(events::WindowBatchArrangeMode::ToggleMinimizeOthers);
            break;

        case HotkeyActionId::ToggleTaskView: {
            events::RequestWorkspaceActionEvent ev{};
            ev.action = events::WorkspaceActionKind::ToggleOverview;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::WorkspaceSwitchPrev: {
            events::RequestWorkspaceActionEvent ev{};
            ev.action = events::WorkspaceActionKind::SwitchPrev;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::WorkspaceSwitchNext: {
            events::RequestWorkspaceActionEvent ev{};
            ev.action = events::WorkspaceActionKind::SwitchNext;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::WorkspaceCreate: {
            events::RequestWorkspaceActionEvent ev{};
            ev.action = events::WorkspaceActionKind::Create;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            event_bus_->Publish(ev);
            break;
        }
        case HotkeyActionId::WorkspaceClose: {
            events::RequestWorkspaceActionEvent ev{};
            ev.action = events::WorkspaceActionKind::CloseCurrent;
            ev.anchorMonitor = active_mon;
            ev.fromKeyboard = true;
            event_bus_->Publish(ev);
            break;
        }

        case HotkeyActionId::SnapLeft:
            if (snap_manager_ != nullptr) {
                snap_manager_->SnapForegroundLeft();
            }
            break;
        case HotkeyActionId::SnapRight:
            if (snap_manager_ != nullptr) {
                snap_manager_->SnapForegroundRight();
            }
            break;
        case HotkeyActionId::SnapUpOrMaximize:
            if (snap_manager_ != nullptr) {
                snap_manager_->SnapForegroundUpOrMaximize();
            }
            break;
        case HotkeyActionId::SnapDownOrMinimize:
            if (snap_manager_ != nullptr) {
                snap_manager_->SnapForegroundDownOrMinimize();
            }
            break;
        case HotkeyActionId::MoveMonitorLeft:
            if (snap_manager_ != nullptr) {
                snap_manager_->MoveForegroundToAdjacentMonitor(-1);
            }
            break;
        case HotkeyActionId::MoveMonitorRight:
            if (snap_manager_ != nullptr) {
                snap_manager_->MoveForegroundToAdjacentMonitor(+1);
            }
            break;

        case HotkeyActionId::None:
        default:
            break;
    }
}

void HotkeyRouter::OpenConfiguredFileManagerWindow(HMONITOR target_monitor) {
    if (event_bus_ == nullptr) {
        return;
    }

    events::RequestDismissAllFlyoutsEvent dismiss{};
    event_bus_->Publish(dismiss);

    std::wstring start_folder = shell_view::kVirtualPathThisPc;
    if (config_center_ != nullptr) {
        const auto fm_cfg = config_center_->GetConfig().file_manager;
        if (fm_cfg.default_start_page == "desktop") {
            start_folder = shell_view::kVirtualPathDesktop;
        } else if (fm_cfg.default_start_page == "custom_path" && !fm_cfg.custom_start_path.empty()) {
            start_folder = os::ProcessLauncher::ExpandEnvStrings(fm_cfg.custom_start_path);
        }
    }

    events::RequestNavigateAndSelectEvent nav{};
    nav.folderOrVirtualPath = std::move(start_folder);
    nav.forceNewWindow = true;
    nav.openInNewTab = false;
    nav.preferredMonitor = (target_monitor != nullptr) ? target_monitor : ResolveActiveMonitor();
    event_bus_->Publish(nav);
}

void HotkeyRouter::InvokeRunFileDialog() {
    if (event_bus_ == nullptr) {
        return;
    }

    events::RequestToggleFlyoutEvent ev{};
    ev.target = events::FlyoutKind::RunDialog;
    ev.mode = events::FlyoutToggleMode::Toggle;
    ev.anchorMonitor = ResolveActiveMonitor();
    ev.fromKeyboard = true;
    event_bus_->Publish(ev);
}

} // namespace liteshell::host
