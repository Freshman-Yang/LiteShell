#include "os/pch.h"
#include "host/ShellHostApp.h"
#include "common/ImeCompat.h"
#include "common/Logger.h"
#include "common/ShellDropBridgeProtocol.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/ShellContextExtensionManager.h"
#include <dbt.h>
#include "os/system/ProcessLauncher.h"
#include "os/services/SystemExtrasService.h"
#include "os/services/SystemSettingsService.h"
#include "core/render/WallpaperThumbCache.h"
#include <sddl.h>
#include <winrt/base.h>

// L4 Module & Plugin Public Entry Headers
#include "modules/desktop/DesktopModule.h"
#include "modules/taskbar/TaskbarModule.h"
#include "modules/start_menu/StartMenuModule.h"
#include "modules/flyouts/FlyoutsModule.h"
#include "modules/file_manager/FileManagerModule.h"
#include "shell_view/PortableDeviceManager.h"
#include "plugins/launcher/LauncherPlugin.h"
#include "plugins/clipboard/ClipboardPlugin.h"
#include "plugins/screen_capture/ScreenCapturePlugin.h"

namespace liteshell::host {

namespace {

constexpr GUID kGuidDevInterfaceVolume = {
    0x53F5630Du, 0xB6BFu, 0x11D0u, {0x94u, 0xF2u, 0x00u, 0xA0u, 0xC9u, 0x1Eu, 0xFBu, 0x8Bu}};
constexpr GUID kGuidDevInterfaceWpd = {
    0x6AC27878u, 0xA6FAu, 0x4155u, {0xBAu, 0x85u, 0xF9u, 0x8Fu, 0x49u, 0x1Du, 0x4Fu, 0x33u}};

std::atomic<ShellHostApp::ExitDeadManSwitchCallback> g_exit_deadman_cb{nullptr};
std::atomic<bool> g_preserve_ime_on_clean_exit{false};

[[nodiscard]] constexpr int ExitCodePriorityRank(uint32_t code_val) noexcept {
    if (code_val == ToExitCodeValue(HostExitCode::FallbackToExplorer)) {
        return 3;
    }
    if (code_val == ToExitCodeValue(HostExitCode::RestartRequested)) {
        return 2;
    }
    return 1;
}

uint32_t UpgradeStoredExitCode(std::atomic<uint32_t>& target, uint32_t candidate) noexcept {
    uint32_t cur = target.load(std::memory_order_acquire);
    while (ExitCodePriorityRank(candidate) >= ExitCodePriorityRank(cur)) {
        if (cur == candidate) {
            return cur;
        }
        if (target.compare_exchange_weak(
                cur,
                candidate,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return candidate;
        }
    }
    return cur;
}

[[nodiscard]] ShellHostApp::ExitDeadManSwitchCallback GetExitDeadManSwitchCallback() noexcept {
    return g_exit_deadman_cb.load(std::memory_order_acquire);
}

void OptimizeProcessHeapsBestEffort() noexcept {
    HEAP_OPTIMIZE_RESOURCES_INFORMATION opt{};
    opt.Version = HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION;
    opt.Flags = 0;
    (void)::HeapSetInformation(nullptr, HeapOptimizeResources, &opt, sizeof(opt));
}

[[nodiscard]] std::wstring TrimWideQuotesAndSpaces(std::wstring_view sv) {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        sv.remove_prefix(1);
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (::towlower(str[i]) != ::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EqualsIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsAllowedNavigationTargetPath(std::wstring_view path) noexcept {
    if (path.empty() || path.size() > kMaxIpcCommandChars) {
        return false;
    }
    for (wchar_t ch : path) {
        if (ch < 0x20) {
            return false;
        }
    }

    // Standard drive-letter path: "C:" or "C:\..." or "C:/..."
    if (path.size() >= 2 &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
        path[1] == L':') {
        return path.size() == 2 || path[2] == L'\\' || path[2] == L'/';
    }

    // Extended-length path: "\\?\..."
    if (StartsWithIgnoreCaseW(path, L"\\\\?\\")) {
        return path.size() > 4;
    }

    // UNC network share path: "\\server\share..." (explicitly exclude "\\.\" device namespace)
    if (path.size() >= 3 && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'.' &&
        path[2] != L'?') {
        return true;
    }

    // Virtual shell namespace paths: "shell:..." or "::{CLSID}"
    if (StartsWithIgnoreCaseW(path, L"shell:") || StartsWithIgnoreCaseW(path, L"::{")) {
        return true;
    }

    return false;
}

[[nodiscard]] bool IsSupportedVirtualClsid(std::wstring_view clsid) noexcept {
    return EqualsIgnoreCaseW(clsid, L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") || // This PC
           EqualsIgnoreCaseW(clsid, L"::{645FF040-5081-101B-9F08-00AA002F954E}") || // Recycle Bin
           EqualsIgnoreCaseW(clsid, L"::{59031A47-3F72-44A7-89C5-5595FE6B30EE}") || // User's Files
           EqualsIgnoreCaseW(clsid, L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}");   // Network
}

[[nodiscard]] bool IsExternalExplorerOnlyTarget(std::wstring_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    if (StartsWithIgnoreCaseW(path, L"shell:ControlPanelFolder") ||
        StartsWithIgnoreCaseW(path, L"shell:AppsFolder")) {
        return true;
    }
    if (StartsWithIgnoreCaseW(path, L"shell:::")) {
        return !IsSupportedVirtualClsid(path.substr(6));
    }
    if (StartsWithIgnoreCaseW(path, L"::{")) {
        return !IsSupportedVirtualClsid(path);
    }
    return false;
}

[[nodiscard]] bool IsUriSchemeArgument(std::wstring_view arg) noexcept {
    const size_t colon = arg.find(L':');
    if (colon == std::wstring_view::npos || colon < 2 || colon > 32) {
        return false;
    }
    if (EqualsIgnoreCaseW(arg.substr(0, colon), L"shell")) {
        return false;
    }
    const wchar_t first = arg[0];
    if (!((first >= L'A' && first <= L'Z') || (first >= L'a' && first <= L'z'))) {
        return false;
    }
    for (size_t i = 1; i < colon; ++i) {
        const wchar_t ch = arg[i];
        const bool ok = (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                        (ch >= L'0' && ch <= L'9') || ch == L'+' || ch == L'-' || ch == L'.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ExtractRawArgumentsTail(std::wstring_view raw_command_line) {
    size_t pos = 0;
    while (pos < raw_command_line.size() &&
           (raw_command_line[pos] == L' ' || raw_command_line[pos] == L'\t')) {
        ++pos;
    }
    if (pos >= raw_command_line.size()) {
        return {};
    }
    if (raw_command_line[pos] == L'"') {
        ++pos;
        while (pos < raw_command_line.size() && raw_command_line[pos] != L'"') {
            ++pos;
        }
        if (pos < raw_command_line.size()) {
            ++pos;
        }
    } else {
        while (pos < raw_command_line.size() &&
               raw_command_line[pos] != L' ' && raw_command_line[pos] != L'\t') {
            ++pos;
        }
    }
    while (pos < raw_command_line.size() &&
           (raw_command_line[pos] == L' ' || raw_command_line[pos] == L'\t')) {
        ++pos;
    }
    return std::wstring(raw_command_line.substr(pos));
}

void ForwardArgumentsToNativeExplorer(const std::wstring& raw_args_tail) {
    if (raw_args_tail.empty()) {
        return;
    }
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 16) {
        return;
    }
    std::wstring explorer_exe(win_dir, len);
    if (!explorer_exe.empty() && explorer_exe.back() != L'\\') {
        explorer_exe.push_back(L'\\');
    }
    explorer_exe.append(L"explorer.exe");

    os::LaunchRequest req{};
    req.target = std::move(explorer_exe);
    req.arguments = raw_args_tail;
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

} // namespace

uint32_t ShellHostApp::GetCurrentSessionId() noexcept {
    DWORD session_id = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id) == FALSE) {
        return 0;
    }
    return static_cast<uint32_t>(session_id);
}

bool ShellHostApp::BuildSameUserSecurityDescriptor(
    PSECURITY_DESCRIPTOR* out_sd,
    bool include_medium_il_label) noexcept {
    if (out_sd == nullptr) {
        return false;
    }
    *out_sd = nullptr;

    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE ||
        token == nullptr) {
        return false;
    }

    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }

    std::vector<BYTE> user_buf(needed);
    auto* token_user = reinterpret_cast<TOKEN_USER*>(user_buf.data());
    if (::GetTokenInformation(token, TokenUser, token_user, needed, &needed) == FALSE) {
        ::CloseHandle(token);
        return false;
    }

    LPWSTR sid_str = nullptr;
    const BOOL sid_ok = ::ConvertSidToStringSidW(token_user->User.Sid, &sid_str);
    ::CloseHandle(token);
    if (sid_ok == FALSE || sid_str == nullptr) {
        return false;
    }

    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;";
    sddl += sid_str;
    sddl += L")";
    if (include_medium_il_label) {
        sddl += L"S:(ML;;NW;;;ME)";
    }
    ::LocalFree(sid_str);

    return ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
               sddl.c_str(),
               SDDL_REVISION_1,
               out_sd,
               nullptr) != FALSE;
}

ShellHostApp::ShellHostApp() = default;

ShellHostApp::~ShellHostApp() noexcept {
    Shutdown();
}

void DismissStartupFeedbackCursorEarly() noexcept {
    // 1. Initialize this UI thread's Win32k PQ cursor from kernel default SYSCUR(WAIT) to IDC_ARROW
    //    so newly shown shell windows (e.g. DesktopHostWnd) never flash IDC_WAIT before the first WM_SETCURSOR.
    ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));

    // 2. Watchdog spawns UIAccess Host via ShellExecuteExW (AppInfo), which sets STARTF_FORCEONFEEDBACK
    //    (W32PF_APPSTARTING) for ~5s. Because all LiteShell shell windows use WS_EX_NOACTIVATE / SW_SHOWNOACTIVATE,
    //    W32PF_APPSTARTING otherwise stays armed and flashes IDC_APPSTARTING on every StartMenu / PopupMenu show.
    //    Showing a 1x1 invisible WS_DISABLED tool window with SW_SHOW clears W32PF_APPSTARTING immediately
    //    without stealing foreground focus or emitting any visible/taskbar artifact.
    if (HWND tmp = ::CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_LAYERED,
            L"STATIC",
            L"",
            WS_POPUP | WS_DISABLED,
            -32000,
            -32000,
            1,
            1,
            nullptr,
            nullptr,
            ::GetModuleHandleW(nullptr),
            nullptr);
        tmp != nullptr) {
        (void)::SetLayeredWindowAttributes(tmp, 0, 0, LWA_ALPHA);
        (void)::ShowWindow(tmp, SW_SHOW);
        (void)::DestroyWindow(tmp);
    }
}

bool ShellHostApp::Initialize(std::wstring_view initial_command_line) {
    if (initialized_) {
        return true;
    }

    DismissStartupFeedbackCursorEarly();

    exit_code_.store(ToExitCodeValue(HostExitCode::CleanExit), std::memory_order_release);
    lifecycle_active_ = true;

    struct InitRollbackGuard {
        ShellHostApp* app;
        bool committed{false};
        ~InitRollbackGuard() noexcept {
            if (!committed) {
                os::ShellHooks::SignalShellDesktopSwitchEvent();
                if (app != nullptr) {
                    app->Shutdown();
                }
            }
        }
    } rollback_guard{this, false};

    // 1. Open or create the Watchdog auto-reset heartbeat event (with Same-User + Medium-IL ACL)
    const wchar_t* hb_name = kHeartbeatEventName;
    PSECURITY_DESCRIPTOR hb_sd = nullptr;
    if (BuildSameUserSecurityDescriptor(&hb_sd, true)) {
        SECURITY_ATTRIBUTES hb_sa{sizeof(SECURITY_ATTRIBUTES), hb_sd, FALSE};
        heartbeat_event_ = ::CreateEventW(&hb_sa, FALSE, TRUE, hb_name);
        ::LocalFree(hb_sd);
    }
    if (heartbeat_event_ == nullptr && BuildSameUserSecurityDescriptor(&hb_sd, false)) {
        SECURITY_ATTRIBUTES hb_sa{sizeof(SECURITY_ATTRIBUTES), hb_sd, FALSE};
        heartbeat_event_ = ::CreateEventW(&hb_sa, FALSE, TRUE, hb_name);
        ::LocalFree(hb_sd);
    }
    if (heartbeat_event_ == nullptr) {
        heartbeat_event_ = ::CreateEventW(nullptr, FALSE, TRUE, hb_name);
    }
    SignalHeartbeat();

    // Open or create the Watchdog log-level sync auto-reset event (Same-User + Medium-IL ACL)
    PSECURITY_DESCRIPTOR ls_sd = nullptr;
    if (BuildSameUserSecurityDescriptor(&ls_sd, true)) {
        SECURITY_ATTRIBUTES ls_sa{sizeof(SECURITY_ATTRIBUTES), ls_sd, FALSE};
        log_level_sync_event_ = ::CreateEventW(&ls_sa, FALSE, FALSE, kLogLevelSyncEventName);
        ::LocalFree(ls_sd);
    }
    if (log_level_sync_event_ == nullptr && BuildSameUserSecurityDescriptor(&ls_sd, false)) {
        SECURITY_ATTRIBUTES ls_sa{sizeof(SECURITY_ATTRIBUTES), ls_sd, FALSE};
        log_level_sync_event_ = ::CreateEventW(&ls_sa, FALSE, FALSE, kLogLevelSyncEventName);
        ::LocalFree(ls_sd);
    }
    if (log_level_sync_event_ == nullptr) {
        log_level_sync_event_ = ::CreateEventW(nullptr, FALSE, FALSE, kLogLevelSyncEventName);
    }

    // 2. Initialize L2 Core Services
    const uint64_t init_start_ms = Logger::NowTickMs();
    if (!event_bus_.BindMainThread()) {
        LS_LOG_ERROR("Host", "EventBus::BindMainThread failed");
        return false;
    }

    if (!thread_pool_.Start(0)) {
        LS_LOG_ERROR("Host", "ThreadPool::Start failed");
        return false;
    }

    config_center_.Initialize(&event_bus_, {}, true);
    const auto initial_general_cfg = config_center_.GetConfig().general;
    I18n::SetLanguageByCode(initial_general_cfg.language);
    {
        const LogLevel cfg_level = ParseLogLevel(initial_general_cfg.log_level);
        (void)Logger::Instance().ApplyConfigLevel(cfg_level);
    }

    // Load persisted custom power saver state before ThemeManager::Initialize() so
    // cold boot immediately applies opaque power-saving backdrop & WNF policy with zero flash.
    (void)os::PowerAndSession::InitializeCustomPowerSaverState(config_center_.GetStateDir());

    if (!theme_manager_.Initialize(&config_center_, &event_bus_, true, &thread_pool_)) {
        LS_LOG_ERROR("Host", "ThemeManager::Initialize failed");
        return false;
    }

    if (!render_engine_.Initialize(&event_bus_)) {
        LS_LOG_ERROR("Host", "RenderEngine::Initialize failed");
        return false;
    }

    // If booting without a WDDM hardware GPU driver (e.g. Microsoft Basic Render Driver
    // right after uninstalling a GPU driver), cleanly degrade shell surfaces to opaque solid
    // until a real hardware GPU adapter comes online.
    if (render_engine_.IsUsingSoftwareRendering()) {
        theme_manager_.SetBackdropDegraded(true);
        (void)theme_manager_.RefreshTheme(/*force_broadcast=*/false);
    }

    if (!brush_font_cache_.Initialize(&render_engine_, &theme_manager_)) {
        LS_LOG_ERROR("Host", "BrushAndFontCache::Initialize failed");
        return false;
    }

    if (!texture_pool_.Initialize(&render_engine_, &thread_pool_, &event_bus_)) {
        LS_LOG_ERROR("Host", "TextureResourcePool::Initialize failed");
        return false;
    }

    // 3. Initialize L1 OS Services & WorkAreaManager Topology Bridging
    const auto tb_cfg = config_center_.GetConfig().taskbar;
    const auto initial_vis_mode = os::ParseTaskbarVisibilityMode(tb_cfg.visibility_mode);
    BridgeWorkAreaTopologyCallback();
    work_area_mgr_.Initialize(
        initial_vis_mode,
        static_cast<float>((std::max)(36, tb_cfg.height_dip)),
        static_cast<float>((std::max)(20, tb_cfg.half_hidden_height_dip)),
        tb_cfg.show_on_secondary_monitors);

    // Start lightweight essential boot services:
    // - AudioEndpointService (event-driven CoreAudio COM callbacks for volume keys & taskbar pill)
    // - DisplayBrightnessService (fast \\.\LCD IOCTL + async WMI/DDC-CI worker for brightness keys & slider)
    // - RadioNetworkService lightweight IP interface monitor (zero-thread, event-driven; on-demand WinRT SSID lookup only when WLAN is connected)
    // Heavy WinRT services (full RadioNetworkService, BluetoothService) are deferred until QuickSettings opens!
    radio_service_.StartLightweightMonitor();
    audio_service_.Start();
    brightness_service_.Start();
    night_light_service_.Start();
    keep_awake_service_.Start();
    cast_service_.Start();
    notification_service_.Start();
    privacy_service_.SetUsageChangedCallback([this](const os::PrivacyUsageSnapshot&) {
        event_bus_.PostToMainThread(events::PrivacyUsageChangedEvent{});
    });
    privacy_service_.SetConsentChangedCallback([this]() {
        event_bus_.PostToMainThread(events::PrivacyConsentChangedEvent{});
    });
    privacy_service_.Start();

    // 4. Initialize L3.5 Shared ShellView Services
    desktop_model_.Initialize(&config_center_, &event_bus_, &thread_pool_, true);
    icon_pipeline_.Initialize(&texture_pool_, &thread_pool_, &theme_manager_, &event_bus_);
    pinned_mgr_.Initialize(
        &config_center_,
        &event_bus_,
        &thread_pool_,
        &texture_pool_,
        &icon_pipeline_);
    file_op_engine_.Initialize(&thread_pool_, &event_bus_, &desktop_model_);
    context_menu_host_.Initialize(
        &config_center_,
        &event_bus_,
        &thread_pool_,
        &desktop_model_,
        &pinned_mgr_,
        &file_op_engine_,
        ui::PopupMenuServices{
            &render_engine_,
            &brush_font_cache_,
            &texture_pool_,
            &theme_manager_,
            &event_bus_,
        });

    // 5. Create hidden Host Control Window (for 2000ms heartbeat timer, WTS session unlock,
    //    power resume, display/setting broadcast, and InputHookThread hotkey messages)
    if (!CreateHostControlWindow()) {
        LS_LOG_ERROR("Host", "CreateHostControlWindow failed (err={})", static_cast<unsigned long>(::GetLastError()));
        return false;
    }

    // 6. Initialize L5 WindowSnapManager, InputHookThread & HotkeyRouter
    window_snap_mgr_.Initialize(
        &event_bus_,
        &work_area_mgr_,
        &render_engine_,
        &brush_font_cache_,
        &theme_manager_);
    (void)input_hook_.Start(
        host_control_window_.GetHwnd(),
        os::InputHookThread::kDefaultHotkeyWindowMessage);
    input_hook_.SetImmediateActionInterceptor(&ShellHostApp::OnImmediateHookAction, this);
    hotkey_router_.Initialize(
        host_control_window_.GetHwnd(),
        &input_hook_,
        &config_center_,
        &event_bus_,
        &thread_pool_,
        &work_area_mgr_,
        &window_snap_mgr_,
        [this](HostExitCode code) { RequestExit(code); });

    // 7. Assemble ShellHostContext
    host_context_.eventBus = &event_bus_;
    host_context_.configCenter = &config_center_;
    host_context_.themeManager = &theme_manager_;
    host_context_.threadPool = &thread_pool_;
    host_context_.renderEngine = &render_engine_;
    host_context_.brushFontCache = &brush_font_cache_;
    host_context_.texturePool = &texture_pool_;
    host_context_.workAreaMgr = &work_area_mgr_;
    host_context_.shellHooks = &shell_hooks_;
    host_context_.inputHook = &input_hook_;
    host_context_.lunarService = &lunar_service_;
    host_context_.radioService = &radio_service_;
    host_context_.bluetoothService = &bluetooth_service_;
    host_context_.audioService = &audio_service_;
    host_context_.brightnessService = &brightness_service_;
    host_context_.nightLightService = &night_light_service_;
    host_context_.keepAwakeService = &keep_awake_service_;
    host_context_.castService = &cast_service_;
    host_context_.notificationService = &notification_service_;
    host_context_.privacyService = &privacy_service_;
    host_context_.desktopModel = &desktop_model_;
    host_context_.iconPipeline = &icon_pipeline_;
    host_context_.pinnedMgr = &pinned_mgr_;
    host_context_.contextMenuHost = &context_menu_host_;
    host_context_.fileOpEngine = &file_op_engine_;
    host_context_.appCatalog = &app_catalog_;

    // 8. Subscribe to ConfigReloadedEvent & FlyoutVisibilityChangedEvent
    config_reload_sub_ = event_bus_.SubscribeScoped<events::ConfigReloadedEvent>(
        [this](const events::ConfigReloadedEvent& ev) {
            OnConfigReloaded(ev.domainMask);
        });

    flyout_vis_sub_ = event_bus_.SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
        [this](const events::FlyoutVisibilityChangedEvent& ev) {
            OnFlyoutVisibilityChanged(ev);
        });

    host_exit_sub_ = event_bus_.SubscribeScoped<events::RequestHostExitEvent>(
        [this](const events::RequestHostExitEvent& ev) {
            RequestExit(ev.exitCode);
        });

    device_recovered_sub_ = event_bus_.SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
        [this](const events::D2DDeviceLostRecoveredEvent&) {
            OnGpuDeviceLostRecovered();
        });

    idle_trim_sub_ = event_bus_.SubscribeScoped<events::RequestIdleMemoryTrimEvent>(
        [this](const events::RequestIdleMemoryTrimEvent& ev) {
            ScheduleDelayedResourceTrim(ev.delayMs > 0 ? ev.delayMs : kDelayedResourceTrimDebounceMs);
        });

    power_saver_policy_sub_ = event_bus_.SubscribeScoped<events::PowerSaverPolicyChangedEvent>(
        [this](const events::PowerSaverPolicyChangedEvent& ev) {
            EvaluateBatteryAutoPowerSaver(ev.thresholdChanged);
        });

    mic_mute_sub_ = event_bus_.SubscribeScoped<events::RequestMicMuteToggleEvent>(
        [this](const events::RequestMicMuteToggleEvent&) {
            if (!audio_service_.HasCaptureEndpoint()) {
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastWarning;
                osd.messageText = std::wstring(
                    TrZhEn(L"未检测到麦克风设备", L"No microphone detected"));
                osd.durationMs = 1500;
                event_bus_.Publish(osd);
                return;
            }
            if (audio_service_.ToggleMicMute()) {
                const bool muted = audio_service_.IsMicMuted();
                events::ShowMiniOsdEvent osd{};
                osd.kind = muted ? events::MiniOsdKind::Muted : events::MiniOsdKind::ToastSuccess;
                osd.messageText = std::wstring(
                    muted
                        ? TrZhEn(L"麦克风已静音", L"Microphone muted")
                        : TrZhEn(L"麦克风已取消静音", L"Microphone unmuted"));
                osd.durationMs = 1400;
                event_bus_.Publish(osd);
            }
        });

    os::ProcessLauncher::SetUnassociatedFileCallback(
        [this](const std::wstring& file_path) {
            if (file_path.empty()) {
                return;
            }
            POINT pt{};
            ::GetCursorPos(&pt);
            HMONITOR hmon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            event_bus_.PostToMainThread(events::RequestOpenWithDialogEvent{
                file_path,
                hmon,
            });
        });

    os::ProcessLauncher::SetWindowsDefenderUiCallback(
        [this]() {
            POINT pt{};
            ::GetCursorPos(&pt);
            HMONITOR hmon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.settingsTab = events::SettingsTargetTab::Security;
            ev.anchorMonitor = hmon;
            event_bus_.PostToMainThread(ev);
        });

    os::ProcessLauncher::SetDiskImageMountResultCallback(
        [this](const os::DiskImageMountResult& res, const std::wstring& image_path) {
            if (res.user_cancelled) {
                return;
            }
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            if (res.succeeded) {
                if (!res.drive_letters.empty()) {
                    const wchar_t drv = res.drive_letters.front();
                    events::RequestNavigateAndSelectEvent nav_ev{};
                    nav_ev.folderOrVirtualPath = std::wstring{drv, L':', L'\\'};
                    event_bus_.PostToMainThread(std::move(nav_ev));

                    if (res.mounted_read_only && !res.already_mounted &&
                        os::DriveStorageUtils::IsVhdImagePath(image_path)) {
                        events::ShowMiniOsdEvent osd{};
                        osd.kind = events::MiniOsdKind::ToastWarning;
                        osd.durationMs = 2600;
                        osd.messageText = is_en
                            ? (std::wstring(L"Mounted virtual disk as read-only (") + drv + L":)")
                            : (std::wstring(ZhUi(L"已以只读方式装载虚拟硬盘 (")) + drv + L":)");
                        event_bus_.PostToMainThread(std::move(osd));
                    }
                } else if (res.has_no_drive_letter) {
                    events::ShowMiniOsdEvent osd{};
                    osd.kind = events::MiniOsdKind::ToastWarning;
                    osd.durationMs = 3500;
                    osd.messageText = is_en
                        ? L"Disc image mounted, but no drive letter was assigned"
                        : std::wstring(ZhUi(L"镜像已装载，但未分配盘符（可能未分区、未初始化或为非 Windows 文件系统）"));
                    event_bus_.PostToMainThread(std::move(osd));
                }
            } else {
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastError;
                osd.durationMs = 3500;
                osd.messageText = os::DriveStorageUtils::FormatDiskImageMountErrorMessage(
                    res.last_error, is_en);
                event_bus_.PostToMainThread(std::move(osd));
            }
        });

    // 9. Ensure any lingering Explorer shell (Progman / Shell_TrayWnd) is gracefully dismissed
    //    BEFORE DesktopModule calls SetShellWindow and TaskbarModule claims Shell_TrayWnd /
    //    SetTaskmanWindow (enforces Single-Shell Sovereignty).
    (void)os::ShellHooks::DismissForeignExplorerShell(2500);
    (void)ime_compat::ApplyLegacyImeFallbackAtRoot(HKEY_CURRENT_USER, true);
    SignalHeartbeat();

    // 10. Instantiate all L4 Modules & Plugins via Factory Functions
    modules_.clear();
    modules_.reserve(8);
    modules_.push_back(modules::CreateDesktopModule());
    modules_.push_back(modules::CreateTaskbarModule());
    modules_.push_back(modules::CreateStartMenuModule());
    modules_.push_back(modules::CreateFlyoutsModule());
    modules_.push_back(modules::CreateFileManagerModule());
    modules_.push_back(plugins::CreateLauncherPlugin());
    modules_.push_back(plugins::CreateClipboardPlugin());
    modules_.push_back(plugins::CreateScreenCapturePlugin());

    // Step A: Initialize(ctx) on all modules
    for (size_t i = 0; i < modules_.size(); ++i) {
        auto& mod = modules_[i];
        if (mod != nullptr) {
            if (!mod->Initialize(host_context_)) {
                LS_LOG_WARN("Host", "Module[{}] Initialize returned false", i);
            }
        }
    }

    // Step B: Start() on all modules
    for (auto& mod : modules_) {
        if (mod != nullptr) {
            mod->Start();
        }
    }

    // Start tablet posture / physical keyboard hotplug monitoring and apply initial touch keyboard state
    StartTabletPostureWatcher();
    EvaluateTabletPosture(true);

    // Both DesktopHostWindow (SetShellWindow + committed wallpaper DIB) and TaskbarWindow
    // (Shell_TrayWnd + frosted glass backdrop) are now visible and painted.
    // Signal ShellReadyEvent (kept alive for userinit.exe's background session recorder) and
    // ShellDesktopSwitchEvent so Winlogon fades out LogonUI directly onto the ready desktop.
    if (shell_ready_event_ == nullptr) {
        shell_ready_event_ = ::CreateEventW(nullptr, TRUE, TRUE, L"ShellReadyEvent");
        if (shell_ready_event_ == nullptr) {
            shell_ready_event_ = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, L"ShellReadyEvent");
        }
    }
    if (shell_ready_event_ != nullptr) {
        ::SetEvent(shell_ready_event_);
    }
    os::ShellHooks::SignalShellDesktopSwitchEvent();

    SignalHeartbeat();
    LS_LOG_INFO(
        "Host",
        "ShellHostApp ready in {} ms (lang={}, log_level={})",
        Logger::NowTickMs() - init_start_ms,
        initial_general_cfg.language,
        LogLevelToString(Logger::Instance().GetLevel()));

    // Release temporary D3D11/DXGI staging upload heaps after initial Desktop & Taskbar startup
    render_engine_.TrimDxgiDevice();

    // Sync lock screen wallpaper to current display orientation if user configured separate portrait lock screen
    SyncLockScreenForCurrentOrientation(/*force_query_current=*/true);

    // Evaluate battery auto-power-saver policy once on startup (e.g., plugged in overnight after auto-saver)
    EvaluateBatteryAutoPowerSaver(/*is_threshold_change=*/false);

    // 10. Start Named Pipe IPC Server for secondary Host.exe CLI forwarding
    StartIpcPipeServer();
    StartDropBridgePipeServer();

    // 11. Process any initial command-line navigation requests (e.g., /select or folder path)
    if (!initial_command_line.empty()) {
        HandleExternalCommandLine(initial_command_line);
    }

    // 12. Arm one-shot Startup Execution Pipeline timer after all modules
    //     (including Shell_TrayWnd + TaskbarCreated broadcast) and ShellReadyEvent are fully active.
    //     Fires inside RunMessageLoop() so child NIM_ADD WM_COPYDATA calls never block on an unpumped thread.
    const auto startup_cfg = config_center_.GetConfig().startup;
    if (startup_cfg.enabled) {
        const HWND ctrl_hwnd = host_control_window_.GetHwnd();
        if (ctrl_hwnd != nullptr && ::IsWindow(ctrl_hwnd)) {
            const UINT timer_delay_ms =
                (startup_cfg.delay_ms == 0u)
                    ? static_cast<UINT>(USER_TIMER_MINIMUM)
                    : static_cast<UINT>((std::max)(
                          static_cast<uint32_t>(USER_TIMER_MINIMUM),
                          startup_cfg.delay_ms));
            ::SetTimer(
                ctrl_hwnd,
                kStartupPipelineTimerId,
                timer_delay_ms,
                nullptr);
        }
    }

    if (render_engine_.IsUsingSoftwareRendering()) {
        ScheduleGpuHardwareUpgradeCheck(/*reset_retry_budget=*/true);
    }

    initialized_ = true;
    rollback_guard.committed = true;
    return true;
}

uint32_t ShellHostApp::RunMessageLoop() {
    static LogRateLimiter slow_msg_limiter(3, 15000);
    constexpr double kSlowUiDispatchThresholdMs = 100.0;

    auto is_expected_modal_msg = [](UINT m) noexcept -> bool {
        switch (m) {
            case WM_SYSCOMMAND:
            case WM_NCLBUTTONDOWN:
            case WM_NCRBUTTONDOWN:
            case WM_NCLBUTTONDBLCLK:
            case WM_ENTERSIZEMOVE:
            case WM_ENTERMENULOOP:
            case WM_CONTEXTMENU:
                return true;
            default:
                return false;
        }
    };

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // Notify InputHookThread when mouse click or wheel occurs while Win key may be held
        // so single-Win tap state machine transitions to ComboConsumed.
        if (msg.message == WM_LBUTTONDOWN || msg.message == WM_RBUTTONDOWN ||
            msg.message == WM_MBUTTONDOWN || msg.message == WM_XBUTTONDOWN ||
            msg.message == WM_NCLBUTTONDOWN || msg.message == WM_NCRBUTTONDOWN ||
            msg.message == WM_MOUSEWHEEL || msg.message == WM_MOUSEHWHEEL) {
            input_hook_.NotifyMouseOrPointerActivity();
        }

        const bool measure =
            Logger::Instance().IsEnabled(LogLevel::Warn) && !is_expected_modal_msg(msg.message);
        const int64_t dispatch_start_qpc = measure ? Logger::NowQpcTicks() : 0;

        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);

        if (measure && !Logger::IsSlowOpSuppressed()) {
            const double elapsed_ms =
                Logger::QpcElapsedMs(dispatch_start_qpc, Logger::NowQpcTicks());
            if (elapsed_ms >= kSlowUiDispatchThresholdMs) {
                uint32_t suppressed = 0;
                if (slow_msg_limiter.Allow(suppressed)) {
                    LS_LOG_WARN(
                        "Perf",
                        "Slow UI message dispatch: msg=0x{:04X} hwnd=0x{:X} elapsed={:.1f}ms (suppressed={})",
                        static_cast<unsigned int>(msg.message),
                        reinterpret_cast<uintptr_t>(msg.hwnd),
                        elapsed_ms,
                        suppressed);
                }
            }
        }
    }

    if (msg.message == WM_QUIT && msg.wParam != 0) {
        exit_code_.store(static_cast<uint32_t>(msg.wParam), std::memory_order_release);
    }
    return exit_code_.load(std::memory_order_acquire);
}

void ShellHostApp::Shutdown() noexcept {
    if (!initialized_ && !lifecycle_active_) {
        return;
    }

    LS_LOG_INFO("Host", "ShellHostApp::Shutdown started (exit_code={})", exit_code_.load(std::memory_order_acquire));
    Logger::Instance().Flush();

    // Arm process-level exit dead-man's switch BEFORE tearing down Desktop/Taskbar windows,
    // so a worker thread blocked in DCOM/Shell/ThreadPool::Shutdown can never leave a black screen.
    if (auto cb = GetExitDeadManSwitchCallback(); cb != nullptr) {
        cb(static_cast<HostExitCode>(exit_code_.load(std::memory_order_acquire)), false);
    }

    // 1. Stop external IPC, background startup pipeline, posture watcher, and input hooks first
    posture_apply_gen_.fetch_add(1u, std::memory_order_acq_rel);
    StopTabletPostureWatcher();
    const HWND ctrl_hwnd = host_control_window_.GetHwnd();
    if (ctrl_hwnd != nullptr && ::IsWindow(ctrl_hwnd)) {
        ::KillTimer(ctrl_hwnd, kStartupPipelineTimerId);
        ::KillTimer(ctrl_hwnd, kTouchPostureDebounceTimerId);
        ::KillTimer(ctrl_hwnd, kDwmBackdropReapplyTimerId);
        ::KillTimer(ctrl_hwnd, kGpuHardwareUpgradeTimerId);
        ::KillTimer(ctrl_hwnd, kDelayedResourceTrimTimerId);
    }
    startup_pipeline_.Stop();
    StopDropBridgePipeServer();
    StopIpcPipeServer();
    hotkey_router_.Shutdown();
    input_hook_.SetImmediateActionInterceptor(nullptr, nullptr);
    input_hook_.Stop();
    window_snap_mgr_.Shutdown();

    config_reload_sub_.Reset();
    flyout_vis_sub_.Reset();
    host_exit_sub_.Reset();
    device_recovered_sub_.Reset();
    idle_trim_sub_.Reset();
    mic_mute_sub_.Reset();
    os::ProcessLauncher::SetUnassociatedFileCallback(nullptr);
    os::ProcessLauncher::SetWindowsDefenderUiCallback(nullptr);
    os::ProcessLauncher::SetDiskImageMountResultCallback(nullptr);

    // 2. Shutdown all 7 L4 modules in strict reverse order
    const bool is_polite_restart =
        (exit_code_.load(std::memory_order_acquire) ==
         ToExitCodeValue(HostExitCode::RestartRequested));
    if (is_polite_restart) {
        for (auto it = modules_.rbegin(); it != modules_.rend(); ++it) {
            if (*it != nullptr) {
                (*it)->PrepareForRestart();
            }
        }
    }
    for (auto it = modules_.rbegin(); it != modules_.rend(); ++it) {
        if (*it != nullptr) {
            (*it)->Shutdown();
            it->reset();
        }
    }
    modules_.clear();

    // 3. Destroy Host Control Window & Heartbeat Timer
    ++lockscreen_sync_gen_;
    DestroyHostControlWindow();

    // 3.5. Drain background worker threads before tearing down L3.5/L2 services they reference.
    // Modules (step 2) have already run InvokeStaSync revocation, and no worker calls blocking
    // SendMessageW to a host window.
    shell_view::ShellContextExtensionManager::ShutdownIfInitialized();
    thread_pool_.Shutdown();

    // 4. Shutdown L3.5 Shared ShellView Services in reverse order
    shell_view::PortableDeviceManager::Shutdown();
    context_menu_host_.Shutdown();
    file_op_engine_.Shutdown();
    pinned_mgr_.Shutdown();
    icon_pipeline_.Shutdown();
    desktop_model_.Shutdown();

    // 5. Shutdown L1 OS Services
    privacy_service_.Stop();
    notification_service_.Stop();
    cast_service_.Stop();
    keep_awake_service_.Stop();
    night_light_service_.Stop();
    brightness_service_.Stop();
    audio_service_.Stop();
    bluetooth_service_.Stop();
    radio_service_.Stop();
    shell_hooks_.Shutdown();
    if (work_area_topology_cb_id_ != 0) {
        work_area_mgr_.RemoveTopologyChangedCallback(work_area_topology_cb_id_);
        work_area_topology_cb_id_ = 0;
    }
    work_area_mgr_.Shutdown();

    // 6. Shutdown L2 Core Services in reverse order
    texture_pool_.Shutdown();
    brush_font_cache_.Shutdown();
    render_engine_.Shutdown();
    theme_manager_.Shutdown();
    config_center_.Shutdown();
    event_bus_.Shutdown();

    if (shell_ready_event_ != nullptr) {
        ::CloseHandle(shell_ready_event_);
        shell_ready_event_ = nullptr;
    }

    if (heartbeat_event_ != nullptr) {
        ::CloseHandle(heartbeat_event_);
        heartbeat_event_ = nullptr;
    }
    if (log_level_sync_event_ != nullptr) {
        ::CloseHandle(log_level_sync_event_);
        log_level_sync_event_ = nullptr;
    }

    lifecycle_active_ = false;
    initialized_ = false;
}

void ShellHostApp::SetExitDeadManSwitchCallback(ExitDeadManSwitchCallback callback) noexcept {
    g_exit_deadman_cb.store(callback, std::memory_order_release);
}

bool ShellHostApp::ShouldPreserveImeOnCleanExit() noexcept {
    return g_preserve_ime_on_clean_exit.load(std::memory_order_acquire);
}

void ShellHostApp::SetPreserveImeOnCleanExit(bool preserve) noexcept {
    g_preserve_ime_on_clean_exit.store(preserve, std::memory_order_release);
}

void ShellHostApp::SignalWatchdogCleanExitAck() noexcept {
    if (HANDLE ev = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, kCleanExitAckEventName);
        ev != nullptr) {
        (void)::SetEvent(ev);
        ::CloseHandle(ev);
    }
}

bool ShellHostApp::OnImmediateHookAction(uint32_t action_id, void* context) noexcept {
    HostExitCode urgent_code = HostExitCode::CleanExit;
    if (action_id == static_cast<uint32_t>(HotkeyActionId::EmergencyFallbackExplorer)) {
        urgent_code = HostExitCode::FallbackToExplorer;
    } else if (action_id == static_cast<uint32_t>(HotkeyActionId::EmergencyRestartHost)) {
        urgent_code = HostExitCode::RestartRequested;
    } else {
        return false;
    }

    auto* self = static_cast<ShellHostApp*>(context);
    if (self != nullptr) {
        (void)UpgradeStoredExitCode(self->exit_code_, ToExitCodeValue(urgent_code));
    }
    if (auto cb = GetExitDeadManSwitchCallback(); cb != nullptr) {
        cb(urgent_code, true);
    }

    // When Watchdog is active in this session, pass emergency chords through immediately
    // so Watchdog's kernel RegisterHotKey receives them even during the first 6s of a UI hang.
    HANDLE h = ::OpenMutexW(SYNCHRONIZE, FALSE, kWatchdogMutexName);
    if (h != nullptr) {
        ::CloseHandle(h);
        return true;
    }
    return ::GetLastError() == ERROR_ACCESS_DENIED;
}

void ShellHostApp::RequestExit(HostExitCode exit_code) noexcept {
    const uint32_t effective_val = UpgradeStoredExitCode(exit_code_, ToExitCodeValue(exit_code));
    if (effective_val == ToExitCodeValue(HostExitCode::CleanExit)) {
        SignalWatchdogCleanExitAck();
    }
    if (auto cb = GetExitDeadManSwitchCallback(); cb != nullptr) {
        cb(static_cast<HostExitCode>(effective_val), false);
    }

    const HWND ctrl_hwnd = host_control_window_.GetHwnd();
    if (ctrl_hwnd != nullptr && ::IsWindow(ctrl_hwnd)) {
        ::PostMessageW(ctrl_hwnd, kMsgHostRequestExit, static_cast<WPARAM>(effective_val), 0);
    } else {
        ::PostQuitMessage(static_cast<int>(effective_val));
    }
}

bool ShellHostApp::CreateHostControlWindow() {
    os::WindowCreateParams params{};
    params.class_name = drop_bridge::kHostControlWindowClassName;
    params.window_name = L"LiteShell Host Control";
    params.style = WS_POPUP;
    params.ex_style = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    params.bounds = RectI{0, 0, 0, 0};

    host_control_window_.SetMessageCallback(
        [this](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
            return OnHostWindowMessage(hwnd, msg, wparam, lparam);
        });

    if (!host_control_window_.Create(params)) {
        return false;
    }

    const HWND hwnd = host_control_window_.GetHwnd();
    ::SetTimer(hwnd, kHeartbeatTimerId, kHeartbeatIntervalMs, nullptr);

    if (::WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION) != FALSE) {
        wts_registered_ = true;
    }

    DEV_BROADCAST_DEVICEINTERFACE_W dbi{};
    dbi.dbcc_size = sizeof(dbi);
    dbi.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    dbi.dbcc_classguid = ime_compat::detail::kGuidDevInterfaceKeyboard;
    kbd_dev_notify_ = ::RegisterDeviceNotificationW(hwnd, &dbi, DEVICE_NOTIFY_WINDOW_HANDLE);

    DEV_BROADCAST_DEVICEINTERFACE_W vol_dbi{};
    vol_dbi.dbcc_size = sizeof(vol_dbi);
    vol_dbi.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    vol_dbi.dbcc_classguid = kGuidDevInterfaceVolume;
    vol_dev_notify_ = ::RegisterDeviceNotificationW(hwnd, &vol_dbi, DEVICE_NOTIFY_WINDOW_HANDLE);

    DEV_BROADCAST_DEVICEINTERFACE_W wpd_dbi{};
    wpd_dbi.dbcc_size = sizeof(wpd_dbi);
    wpd_dbi.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    wpd_dbi.dbcc_classguid = kGuidDevInterfaceWpd;
    wpd_dev_notify_ = ::RegisterDeviceNotificationW(hwnd, &wpd_dbi, DEVICE_NOTIFY_WINDOW_HANDLE);

    last_logical_drives_mask_ = ::GetLogicalDrives();
    drive_topology_bridge_msg_ = ::RegisterWindowMessageW(drop_bridge::kDriveTopologyBridgeMsgName);
    if (drive_topology_bridge_msg_ != 0) {
        (void)::ChangeWindowMessageFilterEx(hwnd, drive_topology_bridge_msg_, MSGFLT_ALLOW, nullptr);
    }

    battery_pct_notify_ = ::RegisterPowerSettingNotification(
        hwnd, &GUID_BATTERY_PERCENTAGE_REMAINING, DEVICE_NOTIFY_WINDOW_HANDLE);
    acdc_power_notify_ = ::RegisterPowerSettingNotification(
        hwnd, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);

    return true;
}

void ShellHostApp::DestroyHostControlWindow() noexcept {
    StopTabletPostureWatcher();
    if (battery_pct_notify_ != nullptr) {
        ::UnregisterPowerSettingNotification(battery_pct_notify_);
        battery_pct_notify_ = nullptr;
    }
    if (acdc_power_notify_ != nullptr) {
        ::UnregisterPowerSettingNotification(acdc_power_notify_);
        acdc_power_notify_ = nullptr;
    }
    if (kbd_dev_notify_ != nullptr) {
        ::UnregisterDeviceNotification(kbd_dev_notify_);
        kbd_dev_notify_ = nullptr;
    }
    if (vol_dev_notify_ != nullptr) {
        ::UnregisterDeviceNotification(vol_dev_notify_);
        vol_dev_notify_ = nullptr;
    }
    if (wpd_dev_notify_ != nullptr) {
        ::UnregisterDeviceNotification(wpd_dev_notify_);
        wpd_dev_notify_ = nullptr;
    }
    const HWND hwnd = host_control_window_.GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        ::KillTimer(hwnd, kHeartbeatTimerId);
        ::KillTimer(hwnd, kStartupPipelineTimerId);
        ::KillTimer(hwnd, kTouchPostureDebounceTimerId);
        ::KillTimer(hwnd, kDwmBackdropReapplyTimerId);
        ::KillTimer(hwnd, kGpuHardwareUpgradeTimerId);
        ::KillTimer(hwnd, kDelayedResourceTrimTimerId);
        ::KillTimer(hwnd, kDriveTopologyRescanTimerId);
        if (wts_registered_) {
            ::WTSUnRegisterSessionNotification(hwnd);
            wts_registered_ = false;
        }
    }
    host_control_window_.Destroy();
}

void CALLBACK ShellHostApp::OnSlateModeRegChanged(
    PVOID context,
    BOOLEAN /*timer_or_wait_fired*/) noexcept {
    auto* self = static_cast<ShellHostApp*>(context);
    if (self == nullptr) {
        return;
    }
    if (self->slate_mode_reg_event_ != nullptr && self->slate_mode_reg_key_ != nullptr) {
        (void)::ResetEvent(self->slate_mode_reg_event_);
        (void)::RegNotifyChangeKeyValue(
            self->slate_mode_reg_key_,
            FALSE,
            REG_NOTIFY_CHANGE_LAST_SET,
            self->slate_mode_reg_event_,
            TRUE);
    }
    const HWND hwnd = self->host_control_window_.GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        (void)::PostMessageW(hwnd, kMsgCheckTabletPosture, 0, 0);
    }
}

void ShellHostApp::StartTabletPostureWatcher() noexcept {
    if (slate_mode_wait_handle_ != nullptr) {
        return;
    }
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            ime_compat::detail::kPriorityControlSubKey,
            0,
            KEY_NOTIFY | KEY_WOW64_64KEY,
            &slate_mode_reg_key_) != ERROR_SUCCESS) {
        slate_mode_reg_key_ = nullptr;
        return;
    }
    slate_mode_reg_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (slate_mode_reg_event_ == nullptr) {
        ::RegCloseKey(slate_mode_reg_key_);
        slate_mode_reg_key_ = nullptr;
        return;
    }
    if (::RegNotifyChangeKeyValue(
            slate_mode_reg_key_,
            FALSE,
            REG_NOTIFY_CHANGE_LAST_SET,
            slate_mode_reg_event_,
            TRUE) != ERROR_SUCCESS ||
        ::RegisterWaitForSingleObject(
            &slate_mode_wait_handle_,
            slate_mode_reg_event_,
            &ShellHostApp::OnSlateModeRegChanged,
            this,
            INFINITE,
            WT_EXECUTEDEFAULT) == FALSE) {
        ::CloseHandle(slate_mode_reg_event_);
        slate_mode_reg_event_ = nullptr;
        ::RegCloseKey(slate_mode_reg_key_);
        slate_mode_reg_key_ = nullptr;
        slate_mode_wait_handle_ = nullptr;
    }
}

void ShellHostApp::StopTabletPostureWatcher() noexcept {
    if (slate_mode_wait_handle_ != nullptr) {
        (void)::UnregisterWaitEx(slate_mode_wait_handle_, INVALID_HANDLE_VALUE);
        slate_mode_wait_handle_ = nullptr;
    }
    if (slate_mode_reg_event_ != nullptr) {
        ::CloseHandle(slate_mode_reg_event_);
        slate_mode_reg_event_ = nullptr;
    }
    if (slate_mode_reg_key_ != nullptr) {
        ::RegCloseKey(slate_mode_reg_key_);
        slate_mode_reg_key_ = nullptr;
    }
}

void ShellHostApp::ScheduleTabletPostureCheck() noexcept {
    const HWND hwnd = host_control_window_.GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        ::SetTimer(hwnd, kTouchPostureDebounceTimerId, kTouchPostureDebounceMs, nullptr);
    }
}

void ShellHostApp::EvaluateTabletPosture(bool force) noexcept {
    const bool is_tablet = ime_compat::IsTabletPosture();
    const std::string tk_mode = config_center_.GetConfig().taskbar.touch_keyboard_icon;
    const std::string prev_tk_mode = applied_touch_keyboard_mode_;
    const bool allow_auto_tabtip = is_tablet && (tk_mode != "never");
    const bool force_cleanup = !allow_auto_tabtip &&
        ((prev_tk_mode == "always" && tk_mode != "always") ||
         (tk_mode == "never" && prev_tk_mode != "never"));
    const bool posture_changed = !has_evaluated_posture_ || (is_tablet != is_tablet_posture_);
    const bool tabtip_policy_changed =
        !has_evaluated_posture_ || (allow_auto_tabtip != applied_touch_keyboard_auto_) || force_cleanup;
    applied_touch_keyboard_mode_ = tk_mode;
    if (!force && !posture_changed && !tabtip_policy_changed) {
        return;
    }
    is_tablet_posture_ = is_tablet;
    applied_touch_keyboard_auto_ = allow_auto_tabtip;
    has_evaluated_posture_ = true;

    if (force || tabtip_policy_changed) {
        const uint64_t gen = posture_apply_gen_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        thread_pool_.PostMta([this, allow_auto_tabtip, gen]() noexcept {
            if (posture_apply_gen_.load(std::memory_order_acquire) != gen) {
                return;
            }
            ime_compat::ApplyTouchKeyboardPosture(allow_auto_tabtip, HKEY_CURRENT_USER);
        });
    }

    if (force || posture_changed) {
        event_bus_.Publish(events::TabletPostureChangedEvent{is_tablet});
    }
}

void ShellHostApp::ReconcileLogicalDriveTopology(
    DWORD hint_arrival_mask,
    DWORD hint_removal_mask,
    bool is_media_change,
    bool schedule_followup_rescan) noexcept {
    const DWORD current_mask = ::GetLogicalDrives();
    const DWORD diff_added = current_mask & ~last_logical_drives_mask_;
    const DWORD diff_removed = last_logical_drives_mask_ & ~current_mask;
    last_logical_drives_mask_ = current_mask;

    DWORD effective_arrival = diff_added;
    DWORD effective_removal = diff_removed;
    if (is_media_change) {
        effective_arrival |= hint_arrival_mask;
        effective_removal |= hint_removal_mask;
    }

    if (effective_arrival != 0 || effective_removal != 0) {
        const DWORD touched = effective_arrival | effective_removal;
        for (int i = 0; i < 26; ++i) {
            if ((touched & (1u << i)) != 0) {
                os::DriveStorageUtils::InvalidateCachedDriveInfo(static_cast<wchar_t>(L'A' + i));
            }
        }
        event_bus_.Publish(events::ShellDriveTopologyChangedEvent{
            effective_arrival,
            effective_removal,
            is_media_change});
    }

    if (schedule_followup_rescan) {
        const HWND hwnd = host_control_window_.GetHwnd();
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ::SetTimer(hwnd, kDriveTopologyRescanTimerId, kDriveTopologyRescanDelayMs, nullptr);
        }
    }
}

std::optional<LRESULT> ShellHostApp::OnHostWindowMessage(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (drive_topology_bridge_msg_ != 0 && msg == drive_topology_bridge_msg_) {
        const DWORD unit_mask = static_cast<DWORD>(wparam) & 0x03FFFFFFu;
        const bool is_removal = ((lparam & 0xFFFF) == drop_bridge::kDriveTopologyFlagRemoval);
        const bool is_media = ((lparam & drop_bridge::kDriveTopologyFlagMedia) != 0);
        ReconcileLogicalDriveTopology(
            is_removal ? 0u : unit_mask,
            is_removal ? unit_mask : 0u,
            is_media,
            /*schedule_followup_rescan=*/true);
        return 0;
    }
    switch (msg) {
        case WM_TIMER:
            if (wparam == kHeartbeatTimerId) {
                SignalHeartbeat();
                return 0;
            }
            if (wparam == kStartupPipelineTimerId) {
                ::KillTimer(hwnd, kStartupPipelineTimerId);
                const auto startup_cfg = config_center_.GetConfig().startup;
                if (startup_cfg.enabled) {
                    os::StartupPipelineOptions opts{};
                    opts.enabled = true;
                    opts.completion_notify_hwnd = hwnd;
                    opts.completion_notify_msg = kMsgStartupPipelineFinished;
                    (void)startup_pipeline_.StartAsync(opts);
                }
                return 0;
            }
            if (wparam == kTouchPostureDebounceTimerId) {
                ::KillTimer(hwnd, kTouchPostureDebounceTimerId);
                EvaluateTabletPosture(false);
                return 0;
            }
            if (wparam == kDwmBackdropReapplyTimerId) {
                ::KillTimer(hwnd, kDwmBackdropReapplyTimerId);
                theme_manager_.SetBackdropDegraded(render_engine_.IsUsingSoftwareRendering());
                (void)theme_manager_.ReapplyAllWindowMaterials(/*force_republish_wnf=*/true);
                return 0;
            }
            if (wparam == kGpuHardwareUpgradeTimerId) {
                ::KillTimer(hwnd, kGpuHardwareUpgradeTimerId);
                if (!render_engine_.IsUsingSoftwareRendering()) {
                    gpu_hw_upgrade_retries_left_ = 0;
                    return 0;
                }
                if (render_engine_.TryRecoverHardwareAdapter()) {
                    gpu_hw_upgrade_retries_left_ = 0;
                } else if (gpu_hw_upgrade_retries_left_ > 0) {
                    --gpu_hw_upgrade_retries_left_;
                    ::SetTimer(hwnd, kGpuHardwareUpgradeTimerId, kGpuHardwareUpgradeRetryMs, nullptr);
                }
                return 0;
            }
            if (wparam == kDelayedResourceTrimTimerId) {
                ::KillTimer(hwnd, kDelayedResourceTrimTimerId);
                PerformDelayedResourceTrim();
                return 0;
            }
            if (wparam == kDriveTopologyRescanTimerId) {
                ::KillTimer(hwnd, kDriveTopologyRescanTimerId);
                ReconcileLogicalDriveTopology(0u, 0u, false, false);
                return 0;
            }
            break;

        case os::InputHookThread::kDefaultHotkeyWindowMessage: {
            const auto action_id = static_cast<uint32_t>(wparam);
            if (action_id == os::InputHookThread::kVolumeUpKeyActionId) {
                (void)audio_service_.StepVolume(+2, /*suppressOsd=*/false);
                return 0;
            }
            if (action_id == os::InputHookThread::kVolumeDownKeyActionId) {
                (void)audio_service_.StepVolume(-2, /*suppressOsd=*/false);
                return 0;
            }
            if (action_id == os::InputHookThread::kVolumeMuteKeyActionId) {
                (void)audio_service_.ToggleMute(/*suppressOsd=*/false);
                return 0;
            }
            hotkey_router_.DispatchHotkeyAction(action_id);
            return 0;
        }

        case WM_WTSSESSION_CHANGE:
            if (wparam == WTS_SESSION_LOCK || wparam == WTS_CONSOLE_DISCONNECT) {
                const bool had_open_flyout = (active_flyout_mask_ != 0);
                if (had_open_flyout) {
                    events::RequestDismissAllFlyoutsEvent dismiss_ev{};
                    event_bus_.Publish(dismiss_ev);
                }
                if (!had_open_flyout || active_flyout_mask_ != 0) {
                    TrimAllModulesAndGpu();
                }
            } else if (wparam == WTS_SESSION_UNLOCK || wparam == WTS_CONSOLE_CONNECT) {
                input_hook_.OnSessionUnlockOrPowerResume();
                if (brightness_service_.IsRunning()) {
                    brightness_service_.OnDisplayChange();
                }
                if (night_light_service_.IsRunning()) {
                    night_light_service_.OnDisplayChange();
                }
                if (bluetooth_service_.IsRunning()) {
                    bluetooth_service_.RequestRefreshAsync();
                }
                ScheduleTabletPostureCheck();
            }
            return 0;

        case WM_POWERBROADCAST:
            if (wparam == PBT_APMSUSPEND) {
                const bool had_open_flyout = (active_flyout_mask_ != 0);
                if (had_open_flyout) {
                    events::RequestDismissAllFlyoutsEvent dismiss_ev{};
                    event_bus_.Publish(dismiss_ev);
                }
                if (!had_open_flyout || active_flyout_mask_ != 0) {
                    TrimAllModulesAndGpu();
                }
            } else if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
                input_hook_.OnSessionUnlockOrPowerResume();
                if (brightness_service_.IsRunning()) {
                    brightness_service_.OnDisplayChange();
                }
                if (night_light_service_.IsRunning()) {
                    night_light_service_.OnDisplayChange();
                }
                if (bluetooth_service_.IsRunning()) {
                    bluetooth_service_.RequestRefreshAsync();
                }
                event_bus_.Publish(events::SystemStatusChangedEvent{});
                EvaluateBatteryAutoPowerSaver(/*is_threshold_change=*/false);
                ScheduleTabletPostureCheck();
                SignalHeartbeat();
            } else if (wparam == PBT_APMPOWERSTATUSCHANGE) {
                EvaluateBatteryAutoPowerSaver(/*is_threshold_change=*/false);
                event_bus_.Publish(events::SystemStatusChangedEvent{});
            } else if (wparam == PBT_POWERSETTINGCHANGE && lparam != 0) {
                const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
                if (::IsEqualGUID(pbs->PowerSetting, GUID_BATTERY_PERCENTAGE_REMAINING) ||
                    ::IsEqualGUID(pbs->PowerSetting, GUID_ACDC_POWER_SOURCE)) {
                    EvaluateBatteryAutoPowerSaver(/*is_threshold_change=*/false);
                    event_bus_.Publish(events::SystemStatusChangedEvent{});
                }
            }
            return TRUE;

        case WM_DISPLAYCHANGE:
            work_area_mgr_.OnDisplayOrSettingChange(msg, wparam, lparam);
            theme_manager_.RefreshDesktopWallpaperThumbCache();
            SyncLockScreenForCurrentOrientation(/*force_query_current=*/true);
            if (brightness_service_.IsRunning()) {
                brightness_service_.OnDisplayChange();
            }
            if (night_light_service_.IsRunning()) {
                night_light_service_.OnDisplayChange();
            }
            if (render_engine_.IsUsingSoftwareRendering()) {
                ScheduleGpuHardwareUpgradeCheck(/*reset_retry_budget=*/true, 1500u);
                ScheduleDwmBackdropReapply(350u);
            }
            return 0;

        case WM_TIMECHANGE:
            if (night_light_service_.IsRunning()) {
                night_light_service_.OnTimeChanged();
            }
            event_bus_.Publish(events::SystemStatusChangedEvent{});
            return 0;

        case WM_SETTINGCHANGE:
            work_area_mgr_.OnDisplayOrSettingChange(msg, wparam, lparam);
            theme_manager_.HandleSystemBroadcastMessage(msg, wparam, lparam);
            if (lparam != 0) {
                const auto* setting = reinterpret_cast<const wchar_t*>(lparam);
                if (::_wcsicmp(setting, L"ConvertibleSlateMode") == 0 ||
                    ::_wcsicmp(setting, L"UserInteractionMode") == 0) {
                    ScheduleTabletPostureCheck();
                }
            }
            return 0;

        case WM_DEVICECHANGE:
            if (wparam == DBT_DEVICEARRIVAL ||
                wparam == DBT_DEVICEREMOVECOMPLETE ||
                wparam == DBT_DEVNODES_CHANGED) {
                DWORD vol_mask = 0;
                bool is_media = false;
                const bool has_vol = os::DriveStorageUtils::TryParseDeviceChangeVolumeBroadcast(
                    lparam, vol_mask, is_media);
                const DWORD hint_arrival =
                    (has_vol && wparam == DBT_DEVICEARRIVAL) ? vol_mask : 0u;
                const DWORD hint_removal =
                    (has_vol && wparam == DBT_DEVICEREMOVECOMPLETE) ? vol_mask : 0u;
                ReconcileLogicalDriveTopology(
                    hint_arrival,
                    hint_removal,
                    is_media,
                    /*schedule_followup_rescan=*/true);
                shell_view::PortableDeviceManager::RefreshAsync(
                    &thread_pool_, &event_bus_, nullptr, true);
                ScheduleTabletPostureCheck();
                if (render_engine_.IsUsingSoftwareRendering()) {
                    ScheduleGpuHardwareUpgradeCheck(/*reset_retry_budget=*/true, 2000u);
                }
            }
            return TRUE;

        case kMsgCheckTabletPosture:
            ScheduleTabletPostureCheck();
            return 0;

        case WM_DWMCOMPOSITIONCHANGED:
            ScheduleDwmBackdropReapply();
            if (render_engine_.IsUsingSoftwareRendering()) {
                ScheduleGpuHardwareUpgradeCheck(/*reset_retry_budget=*/true, 1500u);
            }
            return 0;

        case WM_DWMCOLORIZATIONCOLORCHANGED:
            theme_manager_.HandleSystemBroadcastMessage(msg, wparam, lparam);
            return 0;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wparam != FALSE) {
                posture_apply_gen_.fetch_add(1u, std::memory_order_acq_rel);
                ::KillTimer(hwnd, kStartupPipelineTimerId);
                ::KillTimer(hwnd, kTouchPostureDebounceTimerId);
                ::KillTimer(hwnd, kDwmBackdropReapplyTimerId);
                ::KillTimer(hwnd, kGpuHardwareUpgradeTimerId);
                ::KillTimer(hwnd, kDelayedResourceTrimTimerId);
                ::KillTimer(hwnd, kDriveTopologyRescanTimerId);
                startup_pipeline_.Stop();
                (void)ime_compat::RestoreManagedImeAtRoot(HKEY_CURRENT_USER, false);
                SetPreserveImeOnCleanExit(true);
                SignalWatchdogCleanExitAck();
                exit_code_.store(ToExitCodeValue(HostExitCode::CleanExit), std::memory_order_release);
                ::PostQuitMessage(static_cast<int>(HostExitCode::CleanExit));
            }
            return 0;

        case kMsgStartupPipelineFinished:
            if (!startup_pipeline_.IsRunning()) {
                startup_pipeline_.Stop();
            }
            return 0;

        case kMsgHostRequestExit: {
            const uint32_t effective_code =
                UpgradeStoredExitCode(exit_code_, static_cast<uint32_t>(wparam));
            ::PostQuitMessage(static_cast<int>(effective_code));
            return 0;
        }

        case WM_CLOSE:
            ::PostQuitMessage(static_cast<int>(exit_code_.load(std::memory_order_acquire)));
            return 0;

        default:
            break;
    }

    return std::nullopt;
}

void ShellHostApp::SignalHeartbeat() noexcept {
    input_hook_.NotifyMainThreadHeartbeat();
    if (heartbeat_event_ != nullptr) {
        ::SetEvent(heartbeat_event_);
    }
}

void ShellHostApp::SignalWatchdogLogLevelSync() noexcept {
    if (log_level_sync_event_ != nullptr) {
        ::SetEvent(log_level_sync_event_);
    }
}

void ShellHostApp::ScheduleDwmBackdropReapply(UINT delay_ms) noexcept {
    const HWND hwnd = host_control_window_.GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        ::SetTimer(hwnd, kDwmBackdropReapplyTimerId, delay_ms, nullptr);
    }
}

void ShellHostApp::ScheduleGpuHardwareUpgradeCheck(
    bool reset_retry_budget,
    UINT delay_ms) noexcept {
    const HWND hwnd = host_control_window_.GetHwnd();
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    if (reset_retry_budget) {
        gpu_hw_upgrade_retries_left_ = kGpuHardwareUpgradeMaxRetries;
    }
    ::SetTimer(hwnd, kGpuHardwareUpgradeTimerId, delay_ms, nullptr);
}

void ShellHostApp::OnGpuDeviceLostRecovered() noexcept {
    const bool software_rendering = render_engine_.IsUsingSoftwareRendering();
    theme_manager_.SetBackdropDegraded(software_rendering);
    ScheduleDwmBackdropReapply();

    if (software_rendering) {
        ScheduleGpuHardwareUpgradeCheck(/*reset_retry_budget=*/true);
    } else {
        gpu_hw_upgrade_retries_left_ = 0;
        const HWND hwnd = host_control_window_.GetHwnd();
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ::KillTimer(hwnd, kGpuHardwareUpgradeTimerId);
        }
    }
}

void ShellHostApp::BridgeWorkAreaTopologyCallback() {
    // 7.2.2 L1 -> L2 Callback Bridging Contract:
    // WorkAreaManager supports multiple std::function callbacks; Host registers its listener
    // so TaskbarModule and Host can coexist without overwriting each other.
    if (work_area_topology_cb_id_ != 0) {
        work_area_mgr_.RemoveTopologyChangedCallback(work_area_topology_cb_id_);
        work_area_topology_cb_id_ = 0;
    }
    work_area_topology_cb_id_ = work_area_mgr_.AddTopologyChangedCallback(
        [this](const std::vector<os::MonitorInfo>& monitors) {
            events::DisplayTopologyChangedEvent topo_ev{};
            topo_ev.monitors.reserve(monitors.size());

            const auto vis_mode = static_cast<events::TaskbarVisibilityMode>(
                work_area_mgr_.GetVisibilityMode());

            for (const auto& mon : monitors) {
                events::MonitorDescriptor desc{};
                desc.monitor = mon.handle;
                desc.deviceId = mon.device_name;
                desc.physicalRect = os::Win32Window::ToWin32Rect(mon.monitor_rect);
                desc.workAreaRect = os::Win32Window::ToWin32Rect(mon.work_area_rect);
                desc.dpi = mon.dpi;
                desc.isPrimary = mon.is_primary;
                desc.isPortrait = mon.is_portrait;
                topo_ev.monitors.push_back(std::move(desc));
            }

            event_bus_.Publish(topo_ev);

            for (const auto& mon : monitors) {
                events::WorkAreaChangedEvent wa_ev{};
                wa_ev.monitor = mon.handle;
                wa_ev.newWorkArea = os::Win32Window::ToWin32Rect(mon.work_area_rect);
                wa_ev.taskbarMode = vis_mode;
                event_bus_.Publish(wa_ev);
            }
        });
}

void ShellHostApp::SyncLockScreenForCurrentOrientation(bool force_query_current) noexcept {
    try {
        const auto theme_cfg = config_center_.GetThemeConfig();
        if (theme_cfg.wallpaper.lockscreen_portrait.empty()) {
            last_synced_lockscreen_path_.clear();
            return;
        }
        const auto orient = core::QueryMonitorOrientationAspect(nullptr);
        const std::wstring target_path = orient.is_portrait
            ? theme_cfg.wallpaper.lockscreen_portrait
            : theme_cfg.wallpaper.lockscreen_landscape;
        if (target_path.empty()) {
            return;
        }
        const DWORD attrs = ::GetFileAttributesW(target_path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return;
        }
        if (!force_query_current && !last_synced_lockscreen_path_.empty() &&
            ::_wcsicmp(last_synced_lockscreen_path_.c_str(), target_path.c_str()) == 0) {
            return;
        }
        last_synced_lockscreen_path_ = target_path;
        const uint64_t seq = ++lockscreen_sync_gen_;
        thread_pool_.SubmitMta([this, seq, target_path, force_query_current]() {
            if (lockscreen_sync_gen_.load(std::memory_order_acquire) != seq) {
                return;
            }
            if (force_query_current) {
                const auto cur_info = os::QueryLockScreenWallpaperInfo();
                if (!cur_info.current_image_path.empty() &&
                    ::_wcsicmp(cur_info.current_image_path.c_str(), target_path.c_str()) == 0) {
                    return;
                }
            }
            if (lockscreen_sync_gen_.load(std::memory_order_acquire) != seq) {
                return;
            }
            std::wstring err;
            if (!os::SetLockScreenWallpaper(target_path, err)) {
                LS_LOG_WARN(
                    "Host",
                    "SyncLockScreenForCurrentOrientation failed: {}",
                    FileSystemUtils::WideToUtf8(err));
            }
        });
    } catch (...) {
    }
}

void ShellHostApp::OnConfigReloaded(ConfigReloadDomain domain_mask) {
    if (HasReloadDomain(domain_mask, ConfigReloadDomain::Config)) {
        const Language prev_lang = I18n::GetLanguage();
        const auto app_cfg = config_center_.GetConfig();
        I18n::SetLanguageByCode(app_cfg.general.language);
        if (I18n::GetLanguage() != prev_lang) {
            brush_font_cache_.RefreshForLanguageChange();
        }

        const LogLevel prev_level = Logger::Instance().GetLevel();
        const LogLevel next_level = ParseLogLevel(app_cfg.general.log_level);
        if (!Logger::Instance().HasEnvLevelOverride() && next_level != prev_level) {
            if (next_level == LogLevel::Off) {
                LS_LOG_INFO("Host", "Log level updated: {} -> off", LogLevelToString(prev_level));
                (void)Logger::Instance().ApplyConfigLevel(next_level);
            } else if (Logger::Instance().ApplyConfigLevel(next_level)) {
                LS_LOG_INFO(
                    "Host",
                    "Log level updated: {} -> {}",
                    LogLevelToString(prev_level),
                    LogLevelToString(next_level));
            }
        }
        SignalWatchdogLogLevelSync();

        const auto vis_mode = os::ParseTaskbarVisibilityMode(app_cfg.taskbar.visibility_mode);
        work_area_mgr_.SetVisibilityMode(
            vis_mode,
            static_cast<float>((std::max)(36, app_cfg.taskbar.height_dip)),
            static_cast<float>((std::max)(20, app_cfg.taskbar.half_hidden_height_dip)),
            app_cfg.taskbar.show_on_secondary_monitors);

        if (app_cfg.taskbar.touch_keyboard_icon != applied_touch_keyboard_mode_) {
            EvaluateTabletPosture(false);
        }
    }

    for (auto& mod : modules_) {
        if (mod != nullptr) {
            mod->OnConfigReloaded(domain_mask);
        }
    }
}

void ShellHostApp::EvaluateBatteryAutoPowerSaver(bool is_threshold_change) noexcept {
    const auto bat = os::PowerAndSession::QueryBatteryStatus();
    if (!bat.has_battery) {
        return;
    }
    const uint32_t threshold = os::QueryEnergySaverBatteryThresholdPercent();
    const bool auto_disable_on_ac =
        config_center_.GetConfig().general.power_saver_auto_disable_on_ac;
    const auto decision = os::PowerAndSession::EvaluateAutoPowerSaverTransition(
        bat, threshold, auto_disable_on_ac, is_threshold_change);
    if (decision.should_change) {
        LS_LOG_INFO(
            "Power",
            "Auto power saver transition -> {} (battery={}%, ac={}, threshold={}%, auto_disable_on_ac={})",
            decision.target_enable ? "ON" : "OFF",
            static_cast<int>(bat.percent),
            (bat.ac_online || bat.is_charging) ? "true" : "false",
            threshold,
            auto_disable_on_ac ? "true" : "false");
        ApplyAutoPowerSaverAsync(decision.target_enable);
    }
}

void ShellHostApp::ApplyAutoPowerSaverAsync(bool enable) noexcept {
    os::PowerAndSession::SetCustomPowerSaverDesired(enable);
    event_bus_.Publish(events::SystemStatusChangedEvent{});

    os::DisplayBrightnessService* brightness_svc = &brightness_service_;
    core::EventBus* bus = &event_bus_;
    thread_pool_.SubmitMta([brightness_svc, bus]() {
        auto query_brightness = [brightness_svc]() -> std::optional<int32_t> {
            if (brightness_svc == nullptr) {
                return std::nullopt;
            }
            for (int i = 0; i < 10 && !brightness_svc->IsSupported(); ++i) {
                if (!brightness_svc->IsRunning()) {
                    break;
                }
                ::Sleep(10);
            }
            if (!brightness_svc->IsSupported()) {
                return std::nullopt;
            }
            return std::clamp(brightness_svc->GetBrightnessPercent(), 0, 100);
        };

        auto apply_brightness = [brightness_svc](int32_t pct) {
            if (brightness_svc != nullptr && brightness_svc->IsSupported()) {
                brightness_svc->SetBrightnessPercent(pct, /*suppressOsd=*/true, nullptr);
            }
        };

        os::PowerAndSession::SyncCustomPowerSaverOnWorker(query_brightness, apply_brightness);
        if (bus != nullptr) {
            bus->PostToMainThread(events::SystemStatusChangedEvent{});
        }
    });
}

void ShellHostApp::OnFlyoutVisibilityChanged(const events::FlyoutVisibilityChangedEvent& ev) {
    const auto source_idx = static_cast<uint32_t>(ev.source);
    if (source_idx == 0 || source_idx >= 32) {
        return;
    }

    const uint32_t bit = 1u << source_idx;
    if (ev.isVisible) {
        active_flyout_mask_ |= bit;
        CancelDelayedResourceTrim();
    } else {
        active_flyout_mask_ &= ~bit;
        if (active_flyout_mask_ == 0) {
            TrimAllModulesAndGpu();
        }
    }
}

bool ShellHostApp::HasAnyOpenTransientPanelOrWindow() const noexcept {
    if (active_flyout_mask_ != 0) {
        return true;
    }

    bool has_open = false;
    ::EnumThreadWindows(
        ::GetCurrentThreadId(),
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* found = reinterpret_cast<bool*>(lparam);
            wchar_t cls_buf[96]{};
            const int len = ::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
            if (len <= 0) {
                return TRUE;
            }
            const std::wstring_view cls(cls_buf, static_cast<size_t>(len));
            if (cls == L"LiteShell_FileExplorerWnd") {
                *found = true;
                return FALSE;
            }
            if (!::IsWindowVisible(hwnd)) {
                return TRUE;
            }
            if (cls == L"Shell_TrayWnd" ||
                cls == L"Shell_SecondaryTrayWnd" ||
                cls == L"LiteShell_DesktopHostWnd" ||
                cls == L"LiteShell_HostControlWnd" ||
                cls == L"LiteShell_ThemeBroadcastListenerWnd" ||
                cls == L"LiteShell_UsbEjectTrayWnd" ||
                cls == L"Progman" ||
                cls == L"WorkerW") {
                return TRUE;
            }
            if (StartsWithIgnoreCaseW(cls, L"LiteShell_") ||
                StartsWithIgnoreCaseW(cls, L"LiteLauncher_")) {
                *found = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&has_open));
    return has_open;
}

void ShellHostApp::ScheduleDelayedResourceTrim(UINT delay_ms) noexcept {
    const HWND hwnd = host_control_window_.GetHwnd();
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    ::SetTimer(
        hwnd,
        kDelayedResourceTrimTimerId,
        (delay_ms > 0) ? delay_ms : kDelayedResourceTrimDebounceMs,
        nullptr);
}

void ShellHostApp::CancelDelayedResourceTrim() noexcept {
    const HWND hwnd = host_control_window_.GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        ::KillTimer(hwnd, kDelayedResourceTrimTimerId);
    }
}

void ShellHostApp::PerformDelayedResourceTrim() noexcept {
    if (!initialized_ || HasAnyOpenTransientPanelOrWindow()) {
        return;
    }
    // Reclaim any late-arriving DynamicLru thumbnails/large icons and oversized SharedTypeIcon
    // bitmaps (e.g. 128/256px File Explorer LargeIcons) once all transient windows are closed.
    // Desktop & Taskbar pinned textures remain untouched in TextureCacheTier::Pinned.
    texture_pool_.TrimDynamicPool(0);
    texture_pool_.TrimSharedTypePool(0);
    icon_pipeline_.PruneEvictedMetadata();
    brush_font_cache_.TrimTransientCaches();
    render_engine_.TrimDxgiDevice();
    winrt::clear_factory_cache();
    // COM's CoFreeUnusedLibrariesEx(0, 0) uses a two-pass state machine:
    // the first pass releases idle class factories and the second pass unloads unused DLLs.
    ::CoFreeUnusedLibrariesEx(0, 0);
    ::CoFreeUnusedLibrariesEx(0, 0);
    OptimizeProcessHeapsBestEffort();
}

void ShellHostApp::TrimAllModulesAndGpu() noexcept {
    window_snap_mgr_.CancelActiveSnapDrag();
    for (auto& mod : modules_) {
        if (mod != nullptr) {
            mod->TrimResources();
        }
    }
    if (!HasAnyOpenTransientPanelOrWindow()) {
        brush_font_cache_.TrimTransientCaches();
    }
    render_engine_.TrimDxgiDevice();
    ScheduleDelayedResourceTrim();
}

void ShellHostApp::HandleExternalCommandLine(std::wstring_view raw_command_line) {
    if (raw_command_line.empty() || raw_command_line.size() > kMaxIpcCommandChars) {
        return;
    }

    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(std::wstring(raw_command_line).c_str(), &argc);
    if (argv == nullptr || argc <= 1) {
        if (argv != nullptr) {
            ::LocalFree(argv);
        }
        return;
    }

    bool next_is_select_target = false;
    bool next_is_root_target = false;
    bool saw_internal_dash_switch = false;
    bool force_native_explorer_passthrough = false;
    bool has_unquoted_split_tail = false;
    std::vector<std::wstring> select_target_paths;
    std::wstring folder_target_path;

    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg.empty()) {
            continue;
        }

        if (EqualsIgnoreCaseW(arg, L"--exit") || EqualsIgnoreCaseW(arg, L"--quit")) {
            bool preserve_ime = false;
            for (int j = i + 1; j < argc; ++j) {
                if (EqualsIgnoreCaseW(argv[j], L"--preserve-ime")) {
                    preserve_ime = true;
                    break;
                }
            }
            if (preserve_ime) {
                SetPreserveImeOnCleanExit(true);
            }
            ::LocalFree(argv);
            RequestExit(HostExitCode::CleanExit);
            return;
        }
        if (EqualsIgnoreCaseW(arg, L"--restart")) {
            ::LocalFree(argv);
            RequestExit(HostExitCode::RestartRequested);
            return;
        }
        if (EqualsIgnoreCaseW(arg, L"--fallback-explorer")) {
            ::LocalFree(argv);
            RequestExit(HostExitCode::FallbackToExplorer);
            return;
        }

        if (next_is_select_target) {
            std::wstring target = TrimWideQuotesAndSpaces(arg);
            if (!target.empty()) {
                select_target_paths.push_back(std::move(target));
            }
            next_is_select_target = false;
            continue;
        }

        if (next_is_root_target) {
            folder_target_path = TrimWideQuotesAndSpaces(arg);
            next_is_root_target = false;
            continue;
        }

        // Ignore any unwhitelisted '-' / '--' LiteShell internal switches
        if (arg.front() == L'-') {
            saw_internal_dash_switch = true;
            continue;
        }

        // Native Explorer-only switches (COM factory / IDList / separate process): pass through
        if (StartsWithIgnoreCaseW(arg, L"/factory") ||
            StartsWithIgnoreCaseW(arg, L"/idlist") ||
            EqualsIgnoreCaseW(arg, L"/separate") ||
            StartsWithIgnoreCaseW(arg, L"/separate,")) {
            force_native_explorer_passthrough = true;
            continue;
        }

        // Handle explorer.exe switches: /n, /e, /root,<path>, /select,<path>
        std::wstring_view cleaned = arg;
        bool had_root_prefix = false;
        while (true) {
            if (StartsWithIgnoreCaseW(cleaned, L"/n,")) {
                cleaned.remove_prefix(3);
            } else if (StartsWithIgnoreCaseW(cleaned, L"/e,")) {
                cleaned.remove_prefix(3);
            } else if (StartsWithIgnoreCaseW(cleaned, L"/root,")) {
                cleaned.remove_prefix(6);
                had_root_prefix = true;
            } else {
                break;
            }
        }

        if (EqualsIgnoreCaseW(cleaned, L"/n") || EqualsIgnoreCaseW(cleaned, L"/e")) {
            continue;
        }

        if (StartsWithIgnoreCaseW(cleaned, L"/root")) {
            cleaned.remove_prefix(5);
            while (!cleaned.empty() &&
                   (cleaned.front() == L',' || cleaned.front() == L' ' || cleaned.front() == L'=')) {
                cleaned.remove_prefix(1);
            }
            if (!cleaned.empty()) {
                folder_target_path = TrimWideQuotesAndSpaces(cleaned);
            } else {
                next_is_root_target = true;
            }
            continue;
        }

        if (StartsWithIgnoreCaseW(cleaned, kArgSelectPrefix)) {
            cleaned.remove_prefix(std::wstring_view(kArgSelectPrefix).size());
            while (!cleaned.empty() &&
                   (cleaned.front() == L',' || cleaned.front() == L' ' || cleaned.front() == L'=')) {
                cleaned.remove_prefix(1);
            }
            if (!cleaned.empty()) {
                std::wstring target = TrimWideQuotesAndSpaces(cleaned);
                if (!target.empty()) {
                    select_target_paths.push_back(std::move(target));
                }
            } else {
                next_is_select_target = true;
            }
            continue;
        }

        if (had_root_prefix) {
            if (!cleaned.empty() && folder_target_path.empty()) {
                folder_target_path = TrimWideQuotesAndSpaces(cleaned);
            }
            continue;
        }

        // Reject any other unknown '/switch'
        if (!cleaned.empty() && cleaned.front() == L'/') {
            continue;
        }

        if (!cleaned.empty()) {
            if (!select_target_paths.empty()) {
                has_unquoted_split_tail = true;
            }
            if (folder_target_path.empty()) {
                folder_target_path = TrimWideQuotesAndSpaces(cleaned);
            }
        }
    }

    ::LocalFree(argv);

    if (force_native_explorer_passthrough) {
        ForwardArgumentsToNativeExplorer(ExtractRawArgumentsTail(raw_command_line));
        return;
    }

    if (!select_target_paths.empty()) {
        // Recover unquoted "/select,C:\My Folder\file.ext" paths split by CommandLineToArgvW.
        // Guarded by has_unquoted_split_tail and local-path check so normal quoted /select,
        // SHOpenFolderAndSelectItems, multi-select, and UNC shares do zero UI-thread disk I/O.
        if (has_unquoted_split_tail &&
            select_target_paths.size() == 1 &&
            !select_target_paths.front().starts_with(L"\\\\") &&
            ::GetFileAttributesW(select_target_paths.front().c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::wstring lower_cmd(raw_command_line);
            for (wchar_t& ch : lower_cmd) {
                ch = static_cast<wchar_t>(::towlower(ch));
            }
            const size_t sel_pos = lower_cmd.find(L"/select");
            if (sel_pos != std::wstring::npos) {
                size_t cur = sel_pos + 7;
                while (cur < raw_command_line.size() &&
                       (raw_command_line[cur] == L',' || raw_command_line[cur] == L' ' ||
                        raw_command_line[cur] == L'=')) {
                    ++cur;
                }
                if (cur < raw_command_line.size() && raw_command_line[cur] != L'"') {
                    size_t end = raw_command_line.find(L" /", cur);
                    if (end == std::wstring_view::npos) {
                        end = raw_command_line.size();
                    }
                    std::wstring candidate = TrimWideQuotesAndSpaces(
                        raw_command_line.substr(cur, end - cur));
                    if (candidate.size() > select_target_paths.front().size() &&
                        ::GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        select_target_paths.front() = std::move(candidate);
                    }
                }
            }
        }

        std::vector<std::wstring> allowed_selects;
        allowed_selects.reserve(select_target_paths.size());
        for (auto& sel : select_target_paths) {
            while (sel.size() > 3 && (sel.back() == L'\\' || sel.back() == L'/')) {
                sel.pop_back();
            }
            if (!sel.empty() &&
                IsAllowedNavigationTargetPath(sel) &&
                !IsExternalExplorerOnlyTarget(sel)) {
                allowed_selects.push_back(std::move(sel));
            }
        }
        if (!allowed_selects.empty()) {
            std::filesystem::path target_fs(allowed_selects.front());
            std::wstring parent_dir = target_fs.parent_path().wstring();
            if (parent_dir.empty()) {
                parent_dir = allowed_selects.front();
            }

            events::RequestNavigateAndSelectEvent ev{};
            ev.folderOrVirtualPath = std::move(parent_dir);
            ev.selectItemPaths = std::move(allowed_selects);
            ev.forceNewWindow = false;
            ev.openInNewTab = true;
            event_bus_.PostToMainThread(std::move(ev));
            return;
        }
        if (!saw_internal_dash_switch) {
            ForwardArgumentsToNativeExplorer(ExtractRawArgumentsTail(raw_command_line));
        }
        return;
    }

    if (!folder_target_path.empty()) {
        if (StartsWithIgnoreCaseW(folder_target_path, L"shell:AppsFolder\\") &&
            folder_target_path.size() > 17) {
            os::ProcessLauncher::LaunchUwpByAumidAsync(folder_target_path.substr(17));
            return;
        }
        if (IsUriSchemeArgument(folder_target_path)) {
            os::ProcessLauncher::OpenUriAsync(folder_target_path);
            return;
        }
        if (IsExternalExplorerOnlyTarget(folder_target_path)) {
            ForwardArgumentsToNativeExplorer(ExtractRawArgumentsTail(raw_command_line));
            return;
        }
        if (IsAllowedNavigationTargetPath(folder_target_path)) {
            if (os::DriveStorageUtils::IsDiskImagePath(folder_target_path)) {
                const DWORD attrs = ::GetFileAttributesW(
                    os::FileSystemUtils::ToExtendedLengthPath(folder_target_path).c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    os::ProcessLauncher::MountDiskImageAsync(std::move(folder_target_path));
                    return;
                }
            }
            events::RequestNavigateAndSelectEvent ev{};
            ev.folderOrVirtualPath = std::move(folder_target_path);
            ev.forceNewWindow = false;
            ev.openInNewTab = true;
            event_bus_.PostToMainThread(std::move(ev));
            return;
        }
        if (!saw_internal_dash_switch) {
            ForwardArgumentsToNativeExplorer(ExtractRawArgumentsTail(raw_command_line));
        }
    }
}

void ShellHostApp::StartIpcPipeServer() {
    if (ipc_thread_.joinable()) {
        return;
    }

    ipc_stop_requested_.store(false, std::memory_order_release);
    ipc_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ipc_thread_ = std::thread(&ShellHostApp::IpcPipeServerThreadLoop, this);
}

void ShellHostApp::StopIpcPipeServer() noexcept {
    ipc_stop_requested_.store(true, std::memory_order_release);
    if (ipc_stop_event_ != nullptr) {
        ::SetEvent(ipc_stop_event_);
    }

    if (ipc_thread_.joinable()) {
        ipc_thread_.join();
    }
    if (drop_bridge_thread_.joinable()) {
        drop_bridge_thread_.join();
    }

    if (ipc_stop_event_ != nullptr) {
        ::CloseHandle(ipc_stop_event_);
        ipc_stop_event_ = nullptr;
    }
}

void ShellHostApp::StartDropBridgePipeServer() {
    if (drop_bridge_thread_.joinable()) {
        return;
    }
    drop_bridge_thread_ = std::thread(&ShellHostApp::DropBridgePipeServerThreadLoop, this);
}

void ShellHostApp::StopDropBridgePipeServer() noexcept {
    ipc_stop_requested_.store(true, std::memory_order_release);
    if (ipc_stop_event_ != nullptr) {
        ::SetEvent(ipc_stop_event_);
    }
    if (drop_bridge_thread_.joinable()) {
        drop_bridge_thread_.join();
    }
}

void ShellHostApp::DropBridgePipeServerThreadLoop() {
    using namespace liteshell::drop_bridge;

    HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!io_event) {
        return;
    }

    const uint32_t self_session_id = GetCurrentSessionId();
    const std::wstring pipe_name = BuildSessionDropBridgePipeName(self_session_id);

    PSECURITY_DESCRIPTOR sd_with_il = nullptr;
    PSECURITY_DESCRIPTOR sd_dacl_only = nullptr;
    (void)BuildSameUserSecurityDescriptor(&sd_with_il, true);
    (void)BuildSameUserSecurityDescriptor(&sd_dacl_only, false);

    struct ScopedSdFree {
        PSECURITY_DESCRIPTOR a;
        PSECURITY_DESCRIPTOR b;
        HANDLE ev;
        ~ScopedSdFree() noexcept {
            if (a != nullptr) ::LocalFree(a);
            if (b != nullptr) ::LocalFree(b);
            if (ev != nullptr) ::CloseHandle(ev);
        }
    } guard{sd_with_il, sd_dacl_only, io_event};

    auto create_pipe = [&]() noexcept -> HANDLE {
        const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
        const DWORD pipe_mode =
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
        if (sd_with_il != nullptr) {
            SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd_with_il, FALSE};
            HANDLE h = ::CreateNamedPipeW(
                pipe_name.c_str(), open_mode, pipe_mode, 4, 4096, kMaxPayloadBytes, 500, &sa);
            if (h != INVALID_HANDLE_VALUE) {
                return h;
            }
        }
        if (sd_dacl_only != nullptr) {
            SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd_dacl_only, FALSE};
            return ::CreateNamedPipeW(
                pipe_name.c_str(), open_mode, pipe_mode, 4, 4096, kMaxPayloadBytes, 500, &sa);
        }
        return INVALID_HANDLE_VALUE;
    };

    HANDLE pipe = create_pipe();
    std::vector<uint8_t> req_buf;
    req_buf.resize(kMaxPayloadBytes);

    while (!ipc_stop_requested_.load(std::memory_order_acquire)) {
        if (pipe == INVALID_HANDLE_VALUE) {
            if (ipc_stop_event_) {
                ::WaitForSingleObject(ipc_stop_event_, 200);
            } else {
                ::Sleep(200);
            }
            pipe = create_pipe();
            continue;
        }

        ::ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;
        BOOL connected = ::ConnectNamedPipe(pipe, &ov);
        if (!connected) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {ipc_stop_event_, io_event};
                const DWORD wr = ::WaitForMultipleObjects(
                    ipc_stop_event_ ? 2u : 1u,
                    ipc_stop_event_ ? waits : &io_event,
                    FALSE,
                    INFINITE);
                if (ipc_stop_requested_.load(std::memory_order_acquire) ||
                    (ipc_stop_event_ && wr == WAIT_OBJECT_0)) {
                    if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                        DWORD ignored = 0;
                        (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                    }
                    break;
                }
                DWORD dummy = 0;
                connected = ::GetOverlappedResult(pipe, &ov, &dummy, FALSE);
            } else if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
        }

        if (!connected) {
            ::DisconnectNamedPipe(pipe);
            continue;
        }

        ULONG client_session = 0;
        if (!::GetNamedPipeClientSessionId(pipe, &client_session) ||
            client_session != self_session_id) {
            ::DisconnectNamedPipe(pipe);
            continue;
        }

        while (!ipc_stop_requested_.load(std::memory_order_acquire)) {
            ::ResetEvent(io_event);
            OVERLAPPED rov{};
            rov.hEvent = io_event;
            DWORD bytes_read = 0;
            BOOL rok = ::ReadFile(
                pipe, req_buf.data(), static_cast<DWORD>(req_buf.size()), &bytes_read, &rov);
            if (!rok) {
                const DWORD rerr = ::GetLastError();
                if (rerr == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {ipc_stop_event_, io_event};
                    const DWORD wr = ::WaitForMultipleObjects(
                        ipc_stop_event_ ? 2u : 1u,
                        ipc_stop_event_ ? waits : &io_event,
                        FALSE,
                        INFINITE);
                    if (ipc_stop_requested_.load(std::memory_order_acquire) ||
                        (ipc_stop_event_ && wr == WAIT_OBJECT_0)) {
                        if (::CancelIoEx(pipe, &rov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                            DWORD ignored = 0;
                            (void)::GetOverlappedResult(pipe, &rov, &ignored, TRUE);
                        }
                        break;
                    }
                    rok = ::GetOverlappedResult(pipe, &rov, &bytes_read, FALSE);
                }
            }
            if (!rok || bytes_read < sizeof(DropBridgeRequestHeader)) {
                break;
            }

            DropBridgeRequestHeader hdr{};
            std::memcpy(&hdr, req_buf.data(), sizeof(hdr));
            if (hdr.magic != kProtocolMagic) {
                break;
            }

            const uint64_t expected_bytes =
                sizeof(DropBridgeRequestHeader) +
                static_cast<uint64_t>(hdr.stage_root_chars) * sizeof(wchar_t) +
                static_cast<uint64_t>(hdr.paths_blob_chars) * sizeof(wchar_t);
            if (expected_bytes > bytes_read) {
                break;
            }

            const wchar_t* wstr_ptr =
                reinterpret_cast<const wchar_t*>(req_buf.data() + sizeof(DropBridgeRequestHeader));
            std::wstring stage_root(wstr_ptr, hdr.stage_root_chars);
            const wchar_t* blob_ptr = wstr_ptr + hdr.stage_root_chars;
            std::vector<std::wstring> paths;
            paths.reserve((std::min<uint32_t>)(hdr.path_count, 4096u));
            size_t pos = 0;
            while (pos < hdr.paths_blob_chars && paths.size() < hdr.path_count) {
                size_t end = pos;
                while (end < hdr.paths_blob_chars && blob_ptr[end] != L'\0') {
                    ++end;
                }
                if (end > pos) {
                    paths.emplace_back(blob_ptr + pos, end - pos);
                }
                pos = end + 1;
            }

            const auto op = static_cast<DropBridgeOp>(hdr.op);
            const HWND target_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(hdr.target_hwnd));
            const PointI screen_pt{hdr.screen_x, hdr.screen_y};
            const DWORD key_state = hdr.key_state;
            const DWORD allowed = hdr.allowed_effects;
            const bool has_virtual = (hdr.flags & kFlagHasVirtualOrDeferred) != 0;
            const bool is_staged = (hdr.flags & kFlagIsStagedTemp) != 0;

            struct DispatchState {
                std::mutex mtx;
                std::condition_variable cv;
                bool done{false};
                DWORD result_effect{DROPEFFECT_NONE};
            };
            auto state = std::make_shared<DispatchState>();
            event_bus_.PostCallbackToMainThread(
                [state, op, target_hwnd, screen_pt, key_state, allowed, has_virtual, is_staged,
                 paths = std::move(paths), stage_root = std::move(stage_root)]() {
                    DWORD eff = DROPEFFECT_NONE;
                    if (op == DropBridgeOp::DragEnter || op == DropBridgeOp::DragOver) {
                        eff = shell_view::OleDragDropEngine::DispatchBridgedDragHover(
                            target_hwnd,
                            screen_pt,
                            key_state,
                            allowed,
                            paths,
                            has_virtual,
                            op == DropBridgeOp::DragEnter);
                    } else if (op == DropBridgeOp::DragLeave) {
                        shell_view::OleDragDropEngine::DispatchBridgedDragLeave(target_hwnd);
                    } else if (op == DropBridgeOp::Drop) {
                        eff = shell_view::OleDragDropEngine::DispatchBridgedDrop(
                            target_hwnd,
                            screen_pt,
                            key_state,
                            allowed,
                            paths,
                            is_staged,
                            stage_root);
                    }
                    {
                        std::lock_guard lock(state->mtx);
                        state->result_effect = eff;
                        state->done = true;
                    }
                    state->cv.notify_one();
                });

            const auto timeout = (op == DropBridgeOp::Drop)
                ? std::chrono::milliseconds(10000)
                : std::chrono::milliseconds(1000);
            DWORD out_effect = DROPEFFECT_NONE;
            {
                std::unique_lock lock(state->mtx);
                (void)state->cv.wait_for(lock, timeout, [&]() {
                    return state->done || ipc_stop_requested_.load(std::memory_order_acquire);
                });
                out_effect = state->result_effect;
            }

            DropBridgeResponse resp{kProtocolMagic, out_effect};
            ::ResetEvent(io_event);
            OVERLAPPED wov{};
            wov.hEvent = io_event;
            DWORD bytes_written = 0;
            BOOL wok = ::WriteFile(pipe, &resp, sizeof(resp), &bytes_written, &wov);
            if (!wok && ::GetLastError() == ERROR_IO_PENDING) {
                HANDLE waits[2] = {ipc_stop_event_, io_event};
                const DWORD wr = ::WaitForMultipleObjects(
                    ipc_stop_event_ ? 2u : 1u,
                    ipc_stop_event_ ? waits : &io_event,
                    FALSE,
                    1000);
                if (wr == WAIT_OBJECT_0 + (ipc_stop_event_ ? 1u : 0u)) {
                    wok = ::GetOverlappedResult(pipe, &wov, &bytes_written, FALSE);
                } else {
                    if (::CancelIoEx(pipe, &wov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                        DWORD ignored = 0;
                        (void)::GetOverlappedResult(pipe, &wov, &ignored, TRUE);
                    }
                }
            }
            if (!wok) {
                break;
            }
        }

        ::DisconnectNamedPipe(pipe);
    }

    if (pipe != INVALID_HANDLE_VALUE) {
        ::CloseHandle(pipe);
    }
}

void ShellHostApp::IpcPipeServerThreadLoop() {
    HANDLE connect_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (connect_event == nullptr) {
        return;
    }

    const uint32_t self_session_id = GetCurrentSessionId();
    const std::wstring pipe_name = BuildSessionHostIpcPipeName(self_session_id);

    PSECURITY_DESCRIPTOR sd_with_il = nullptr;
    PSECURITY_DESCRIPTOR sd_dacl_only = nullptr;
    (void)BuildSameUserSecurityDescriptor(&sd_with_il, true);
    (void)BuildSameUserSecurityDescriptor(&sd_dacl_only, false);

    struct ScopedSdFree {
        PSECURITY_DESCRIPTOR a;
        PSECURITY_DESCRIPTOR b;
        ~ScopedSdFree() noexcept {
            if (a != nullptr) ::LocalFree(a);
            if (b != nullptr) ::LocalFree(b);
        }
    } sd_guard{sd_with_il, sd_dacl_only};

    constexpr DWORD kPipeBufferBytes = static_cast<DWORD>(kMaxIpcCommandChars * sizeof(wchar_t));

    auto create_pipe_instance = [&](bool first_instance) noexcept -> HANDLE {
        const DWORD open_mode =
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
            (first_instance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
        const DWORD pipe_mode =
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;

        if (sd_with_il != nullptr) {
            SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd_with_il, FALSE};
            HANDLE h = ::CreateNamedPipeW(
                pipe_name.c_str(),
                open_mode,
                pipe_mode,
                kMaxIpcPipeInstances,
                kPipeBufferBytes,
                kPipeBufferBytes,
                500,
                &sa);
            if (h != INVALID_HANDLE_VALUE) {
                return h;
            }
            const DWORD err = ::GetLastError();
            if (err == ERROR_ACCESS_DENIED) {
                return INVALID_HANDLE_VALUE;
            }
        }

        if (sd_dacl_only != nullptr) {
            SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd_dacl_only, FALSE};
            return ::CreateNamedPipeW(
                pipe_name.c_str(),
                open_mode,
                pipe_mode,
                kMaxIpcPipeInstances,
                kPipeBufferBytes,
                kPipeBufferBytes,
                500,
                &sa);
        }

        return INVALID_HANDLE_VALUE;
    };

    HANDLE pipe = create_pipe_instance(true);

    while (!ipc_stop_requested_.load(std::memory_order_acquire)) {
        if (pipe == INVALID_HANDLE_VALUE) {
            if (::WaitForSingleObject(ipc_stop_event_, 200) == WAIT_OBJECT_0) {
                break;
            }
            pipe = create_pipe_instance(true);
            continue;
        }

        ::ResetEvent(connect_event);
        OVERLAPPED ov{};
        ov.hEvent = connect_event;

        const BOOL connected = ::ConnectNamedPipe(pipe, &ov);
        DWORD err = connected ? ERROR_PIPE_CONNECTED : ::GetLastError();

        if (!connected && err == ERROR_IO_PENDING) {
            const HANDLE wait_handles[2] = {ipc_stop_event_, connect_event};
            const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
            if (wait_res == WAIT_OBJECT_0) {
                if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                    DWORD ignored = 0;
                    (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                }
                ::CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                break;
            }
            DWORD transferred = 0;
            if (::GetOverlappedResult(pipe, &ov, &transferred, FALSE) != FALSE) {
                err = ERROR_PIPE_CONNECTED;
            }
        }

        // Pre-create next server instance BEFORE closing current pipe so concurrent clients
        // never hit a 0-instance window and our security descriptor stays anchored continuously.
        HANDLE next_pipe = INVALID_HANDLE_VALUE;
        if (!ipc_stop_requested_.load(std::memory_order_acquire)) {
            next_pipe = create_pipe_instance(false);
        }

        if (err == ERROR_PIPE_CONNECTED && !ipc_stop_requested_.load(std::memory_order_acquire)) {
            ULONG client_session_id = 0;
            const bool session_valid =
                (::GetNamedPipeClientSessionId(pipe, &client_session_id) != FALSE) &&
                (client_session_id == self_session_id || client_session_id == 0);

            if (session_valid) {
                std::vector<wchar_t> buffer(kMaxIpcCommandChars + 1, L'\0');
                OVERLAPPED read_ov{};
                read_ov.hEvent = connect_event;
                ::ResetEvent(connect_event);

                DWORD bytes_read = 0;
                BOOL read_ok = ::ReadFile(
                    pipe,
                    buffer.data(),
                    kPipeBufferBytes,
                    &bytes_read,
                    &read_ov);

                if (!read_ok && ::GetLastError() == ERROR_IO_PENDING) {
                    const HANDLE wait_handles[2] = {ipc_stop_event_, connect_event};
                    const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, 1000);
                    if (wait_res == WAIT_OBJECT_0 + 1) {
                        read_ok = ::GetOverlappedResult(pipe, &read_ov, &bytes_read, FALSE);
                    } else {
                        if (::CancelIoEx(pipe, &read_ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                            DWORD ignored = 0;
                            (void)::GetOverlappedResult(pipe, &read_ov, &ignored, TRUE);
                        }
                    }
                }

                // Reject oversized (ERROR_MORE_DATA -> read_ok == FALSE) or misaligned payloads
                if (read_ok && bytes_read >= sizeof(wchar_t) &&
                    bytes_read <= kPipeBufferBytes &&
                    (bytes_read % sizeof(wchar_t)) == 0) {
                    const size_t char_count = bytes_read / sizeof(wchar_t);
                    std::wstring cmd_line(buffer.data(), char_count);
                    while (!cmd_line.empty() && cmd_line.back() == L'\0') {
                        cmd_line.pop_back();
                    }

                    if (!cmd_line.empty() && cmd_line.find(L'\0') == std::wstring::npos) {
                        event_bus_.PostCallbackToMainThread([this, cmd = std::move(cmd_line)]() {
                            HandleExternalCommandLine(cmd);
                        });
                    }
                }
            }

            ::DisconnectNamedPipe(pipe);
        }

        ::CloseHandle(pipe);
        pipe = next_pipe;
    }

    if (pipe != INVALID_HANDLE_VALUE) {
        ::CloseHandle(pipe);
    }
    ::CloseHandle(connect_event);
}

bool ShellHostApp::ForwardCommandLineToPrimaryInstance(
    std::wstring_view raw_command_line,
    uint32_t timeout_ms) noexcept {
    if (raw_command_line.empty() || raw_command_line.size() > kMaxIpcCommandChars) {
        return false;
    }

    const uint32_t self_session_id = GetCurrentSessionId();
    const std::wstring pipe_name = BuildSessionHostIpcPipeName(self_session_id);

    if (::WaitNamedPipeW(pipe_name.c_str(), timeout_ms) == FALSE) {
        return false;
    }

    HANDLE pipe = ::CreateFileW(
        pipe_name.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        return false;
    }

    HANDLE write_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (write_event == nullptr) {
        ::CloseHandle(pipe);
        return false;
    }

    OVERLAPPED ov{};
    ov.hEvent = write_event;
    const DWORD bytes_to_write =
        static_cast<DWORD>(raw_command_line.size() * sizeof(wchar_t));
    DWORD bytes_written = 0;
    BOOL ok = ::WriteFile(
        pipe,
        raw_command_line.data(),
        bytes_to_write,
        &bytes_written,
        &ov);
    if (!ok && ::GetLastError() == ERROR_IO_PENDING) {
        if (::WaitForSingleObject(write_event, (std::min)(timeout_ms, 500u)) == WAIT_OBJECT_0) {
            ok = ::GetOverlappedResult(pipe, &ov, &bytes_written, FALSE);
        } else {
            ::CancelIo(pipe);
            (void)::GetOverlappedResult(pipe, &ov, &bytes_written, TRUE);
        }
    }

    ::CloseHandle(write_event);
    ::CloseHandle(pipe);
    return ok != FALSE && bytes_written == bytes_to_write;
}

} // namespace liteshell::host
