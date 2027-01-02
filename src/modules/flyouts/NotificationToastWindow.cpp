#include "os/pch.h"
#include "NotificationToastWindow.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/services/NotificationListenerService.h"
#include "os/system/FileSystemUtils.h"
#include "core/async/ThreadPool.h"
#include "common/I18n.h"
#include "ui/LayoutEngine.h"

#include <mmsystem.h>
#include <windowsx.h>
#include <format>

namespace liteshell::modules {

namespace {

constexpr wchar_t kNotificationToastWindowClassName[] = L"LiteShell_NotificationToastWnd";
constexpr UINT_PTR kFrameTimerId = 0x3511;
constexpr UINT kFrameIntervalMs = 16;
constexpr float kCardPadX = 14.0f;
constexpr float kCardPadTop = 10.0f;
constexpr float kCardPadBottom = 12.0f;
constexpr float kIconBoxDip = 32.0f;
constexpr float kIconRightGapDip = 12.0f;
constexpr float kActionBtnSizeDip = 24.0f;
constexpr float kActionBtnGapDip = 4.0f;
constexpr float kHeaderHeightDip = 20.0f;
constexpr uint64_t kSoundCooldownMs = 450;

[[nodiscard]] std::wstring ToLowerWide(std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (wchar_t ch : sv) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] bool StartsWithWideIgnoreCase(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(s[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool QueryRegDwordIfExists(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD& out_val) noexcept {
    DWORD type = 0;
    DWORD cb = sizeof(out_val);
    const LSTATUS st = ::RegGetValueW(
        root,
        subkey,
        value_name,
        RRF_RT_REG_DWORD,
        &type,
        &out_val,
        &cb);
    return st == ERROR_SUCCESS;
}

enum class RegSoundLookup : uint8_t {
    KeyMissing = 0,
    ExplicitNone = 1,
    HasPath = 2,
};

[[nodiscard]] RegSoundLookup QuerySoundEventWavPath(
    std::wstring_view event_name,
    std::wstring& out_path) {
    std::wstring subkey = L"AppEvents\\Schemes\\Apps\\.Default\\";
    subkey.append(event_name);
    subkey.append(L"\\.Current");

    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS ||
        key == nullptr) {
        return RegSoundLookup::KeyMissing;
    }

    wchar_t buf[MAX_PATH * 2]{};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    const LSTATUS st = ::RegQueryValueExW(
        key,
        nullptr,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(buf),
        &cb);
    ::RegCloseKey(key);

    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return RegSoundLookup::KeyMissing;
    }

    const size_t wchar_len = cb / sizeof(wchar_t);
    size_t len = 0;
    while (len < wchar_len && buf[len] != L'\0') {
        ++len;
    }
    if (len == 0) {
        return RegSoundLookup::ExplicitNone;
    }

    std::wstring raw(buf, len);
    wchar_t expanded[MAX_PATH * 2]{};
    const DWORD exp_n = ::ExpandEnvironmentStringsW(raw.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
    if (exp_n > 0 && exp_n < std::size(expanded)) {
        out_path.assign(expanded);
    } else {
        out_path = std::move(raw);
    }

    if (out_path.find(L'\\') == std::wstring::npos &&
        out_path.find(L'/') == std::wstring::npos &&
        out_path.find(L':') == std::wstring::npos) {
        wchar_t win_dir[MAX_PATH]{};
        const UINT n = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring full(win_dir, n);
            if (!full.empty() && full.back() != L'\\') {
                full.push_back(L'\\');
            }
            full += L"Media\\";
            full += out_path;
            out_path = std::move(full);
        }
    }
    return RegSoundLookup::HasPath;
}

[[nodiscard]] std::wstring ExtractWinSoundEventName(std::wstring_view audio_src) {
    if (audio_src.empty()) {
        return L"Notification.Default";
    }
    constexpr std::wstring_view kPrefix = L"ms-winsoundevent:";
    std::wstring_view name = audio_src;
    if (StartsWithWideIgnoreCase(name, kPrefix)) {
        name.remove_prefix(kPrefix.size());
    } else {
        return L"Notification.Default";
    }
    if (name.empty() || name.size() > 64) {
        return L"Notification.Default";
    }
    for (wchar_t ch : name) {
        const bool ok =
            (ch >= L'a' && ch <= L'z') ||
            (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9') ||
            ch == L'.' || ch == L'_';
        if (!ok) {
            return L"Notification.Default";
        }
    }
    return std::wstring(name);
}

void PlaySystemNotificationSoundWorker(std::wstring app_id, std::wstring audio_src) noexcept {
    // 1. Respect Windows global notification sound toggle if explicitly disabled
    DWORD global_allow = 1;
    if (QueryRegDwordIfExists(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings",
            L"NOC_GLOBAL_SETTING_ALLOW_NOTIFICATION_SOUND",
            global_allow) &&
        global_allow == 0) {
        return;
    }

    // 2. Respect per-app Windows notification sound setting if explicitly disabled
    if (!app_id.empty() && app_id.size() <= 256 &&
        app_id.find(L'\\') == std::wstring::npos &&
        app_id.find(L'/') == std::wstring::npos) {
        std::wstring app_key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings\\";
        app_key += app_id;
        DWORD enable_sound = 1;
        if (QueryRegDwordIfExists(HKEY_CURRENT_USER, app_key.c_str(), L"EnableSound", enable_sound) &&
            enable_sound == 0) {
            return;
        }
    }

    const std::wstring event_name = ExtractWinSoundEventName(audio_src);
    std::wstring wav_path;
    RegSoundLookup lookup = QuerySoundEventWavPath(event_name, wav_path);
    if (lookup == RegSoundLookup::ExplicitNone) {
        return; // User selected "(None)" in Windows Sound Scheme
    }
    if (lookup == RegSoundLookup::KeyMissing && event_name != L"Notification.Default") {
        lookup = QuerySoundEventWavPath(L"Notification.Default", wav_path);
        if (lookup == RegSoundLookup::ExplicitNone) {
            return;
        }
    }
    if (lookup == RegSoundLookup::KeyMissing) {
        lookup = QuerySoundEventWavPath(L"SystemNotification", wav_path);
        if (lookup == RegSoundLookup::ExplicitNone) {
            return;
        }
    }

    if (lookup == RegSoundLookup::HasPath && !wav_path.empty()) {
        if (::PlaySoundW(wav_path.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT | SND_SYSTEM) != FALSE) {
            return;
        }
    }

    // Final fallback if custom path failed to load
    (void)::PlaySoundW(L"SystemNotification", nullptr, SND_ALIAS | SND_ASYNC | SND_NODEFAULT | SND_SYSTEM);
}

} // namespace

NotificationToastWindow::NotificationToastWindow() = default;

NotificationToastWindow::~NotificationToastWindow() noexcept {
    Shutdown();
}

bool NotificationToastWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    if (ctx_.configCenter != nullptr) {
        ApplyConfig(ctx_.configCenter->GetConfig().flyouts);
    }
    return true;
}

void NotificationToastWindow::Shutdown() noexcept {
    DisarmFrameTimer();
    for (auto& card : visible_cards_) {
        FinalizeCardDismissal(card, false, !retain_on_timeout_);
        card.icon_bitmap.Reset();
    }
    visible_cards_.clear();
    pending_queue_.clear();
    hovered_card_index_ = -1;
    hovered_part_ = CardHitPart::None;
    pressed_card_index_ = -1;
    pressed_part_ = CardHitPart::None;
    is_window_visible_ = false;
    surface_.Shutdown();
    Destroy();
}

void NotificationToastWindow::ApplyConfig(const FlyoutsConfig& cfg) {
    notifications_enabled_ = cfg.notifications_enabled;
    notification_sound_enabled_ = cfg.notification_sound_enabled;
    notification_timeout_ms_ = std::clamp(cfg.notification_timeout_ms, 1500u, 30000u);

    muted_apps_lower_.clear();
    muted_apps_lower_.reserve(cfg.notification_muted_apps.size());
    for (const auto& entry : cfg.notification_muted_apps) {
        std::wstring wide = FileSystemUtils::Utf8ToWide(entry);
        std::wstring low = ToLowerWide(wide);
        if (!low.empty()) {
            muted_apps_lower_.push_back(std::move(low));
        }
    }

    if (!notifications_enabled_ && is_window_visible_) {
        HideAllImmediate();
    }
}

bool NotificationToastWindow::IsAppMuted(
    std::wstring_view app_id,
    std::wstring_view app_name) const noexcept {
    if (muted_apps_lower_.empty()) {
        return false;
    }
    const std::wstring id_low = ToLowerWide(app_id);
    const std::wstring name_low = ToLowerWide(app_name);
    for (const auto& muted : muted_apps_lower_) {
        if (!id_low.empty() && id_low == muted) {
            return true;
        }
        if (!name_low.empty() && name_low == muted) {
            return true;
        }
    }
    return false;
}

void NotificationToastWindow::EnqueueNotification(const ShowNotificationToastEvent& event) {
    if (event.title.empty() && event.body.empty()) {
        return;
    }

    const bool is_internal = (event.source == NotificationToastSource::InternalAction);

    // Respect global disable switch (internal update notifications have their own filter controls)
    if (!is_internal && !notifications_enabled_) {
        if (event.source == NotificationToastSource::TrayBalloon) {
            os::TrayProtocolParser::DispatchBalloonEvent(
                event.trayOwnerHwnd, event.trayUid, event.trayCallbackMsg,
                event.trayVersion, NIN_BALLOONSHOW);
            os::TrayProtocolParser::DispatchBalloonEvent(
                event.trayOwnerHwnd, event.trayUid, event.trayCallbackMsg,
                event.trayVersion, NIN_BALLOONTIMEOUT);
        }
        return;
    }

    // Respect per-app mute list: consume muted notifications silently so they do not pile up
    if (!is_internal && IsAppMuted(event.appId, event.appName)) {
        if (event.source == NotificationToastSource::WinRtToast) {
            if (ctx_.notificationService != nullptr && event.winrtId != 0) {
                ctx_.notificationService->RemoveNotificationAsync(event.winrtId);
            }
        } else if (event.source == NotificationToastSource::TrayBalloon) {
            os::TrayProtocolParser::DispatchBalloonEvent(
                event.trayOwnerHwnd, event.trayUid, event.trayCallbackMsg,
                event.trayVersion, NIN_BALLOONSHOW);
            os::TrayProtocolParser::DispatchBalloonEvent(
                event.trayOwnerHwnd, event.trayUid, event.trayCallbackMsg,
                event.trayVersion, NIN_BALLOONTIMEOUT);
        }
        return;
    }

    // Deduplicate active WinRT notification IDs
    if (event.source == NotificationToastSource::WinRtToast && event.winrtId != 0) {
        for (const auto& c : visible_cards_) {
            if (c.data.source == NotificationToastSource::WinRtToast &&
                c.data.winrtId == event.winrtId) {
                return;
            }
        }
        for (const auto& q : pending_queue_) {
            if (q.source == NotificationToastSource::WinRtToast &&
                q.winrtId == event.winrtId) {
                return;
            }
        }
    }

    if (pending_queue_.size() >= kMaxPendingQueue) {
        const auto dropped = std::move(pending_queue_.front());
        pending_queue_.pop_front();
        if (dropped.source == NotificationToastSource::WinRtToast) {
            if (ctx_.notificationService != nullptr && dropped.winrtId != 0) {
                ctx_.notificationService->RemoveNotificationAsync(dropped.winrtId);
            }
        } else if (dropped.source == NotificationToastSource::TrayBalloon) {
            os::TrayProtocolParser::DispatchBalloonEvent(
                dropped.trayOwnerHwnd, dropped.trayUid, dropped.trayCallbackMsg,
                dropped.trayVersion, NIN_BALLOONSHOW);
            os::TrayProtocolParser::DispatchBalloonEvent(
                dropped.trayOwnerHwnd, dropped.trayUid, dropped.trayCallbackMsg,
                dropped.trayVersion, NIN_BALLOONTIMEOUT);
        }
    }

    pending_queue_.push_back(event);
    PumpQueueIntoVisible();
}

void NotificationToastWindow::DismissByWinRtId(uint32_t winrt_id) {
    if (winrt_id == 0) {
        return;
    }
    for (auto it = pending_queue_.begin(); it != pending_queue_.end();) {
        if (it->source == NotificationToastSource::WinRtToast && it->winrtId == winrt_id) {
            it = pending_queue_.erase(it);
        } else {
            ++it;
        }
    }
    for (size_t i = 0; i < visible_cards_.size(); ++i) {
        if (visible_cards_[i].data.source == NotificationToastSource::WinRtToast &&
            visible_cards_[i].data.winrtId == winrt_id) {
            visible_cards_[i].winrt_removed = true;
            BeginDismissCard(i, false, false);
        }
    }
}

void NotificationToastWindow::HideAllImmediate() noexcept {
    DisarmFrameTimer();
    for (auto& card : visible_cards_) {
        FinalizeCardDismissal(card, false, !retain_on_timeout_);
        card.icon_bitmap.Reset();
    }
    visible_cards_.clear();
    pending_queue_.clear();
    hovered_card_index_ = -1;
    hovered_part_ = CardHitPart::None;
    pressed_card_index_ = -1;
    pressed_part_ = CardHitPart::None;
    tracking_mouse_leave_ = false;
    if (is_window_visible_) {
        is_window_visible_ = false;
        Hide();
    }
    surface_.SuspendSurfaceResources();
}

void NotificationToastWindow::HideAllWithoutConsuming() noexcept {
    DisarmFrameTimer();
    for (auto& card : visible_cards_) {
        FinalizeCardDismissal(card, false, false);
        card.icon_bitmap.Reset();
    }
    visible_cards_.clear();
    pending_queue_.clear();
    hovered_card_index_ = -1;
    hovered_part_ = CardHitPart::None;
    pressed_card_index_ = -1;
    pressed_part_ = CardHitPart::None;
    tracking_mouse_leave_ = false;
    if (is_window_visible_) {
        is_window_visible_ = false;
        Hide();
    }
    surface_.SuspendSurfaceResources();
}

void NotificationToastWindow::PlayNotificationSoundIfAllowed(
    const ShowNotificationToastEvent& ev) noexcept {
    if (!notification_sound_enabled_ || ev.audioSilent) {
        return;
    }
    if (ev.source == NotificationToastSource::TrayBalloon &&
        (ev.infoFlags & NIIF_NOSOUND) != 0) {
        return;
    }

    const uint64_t now = ::GetTickCount64();
    if (last_sound_tick_ms_ != 0 && now >= last_sound_tick_ms_ &&
        (now - last_sound_tick_ms_) < kSoundCooldownMs) {
        return;
    }
    last_sound_tick_ms_ = now;

    std::wstring app_id = ev.appId;
    std::wstring audio_src = ev.audioSrc;
    if (ctx_.threadPool != nullptr && ctx_.threadPool->IsRunning()) {
        ctx_.threadPool->PostMta([app_id = std::move(app_id), audio_src = std::move(audio_src)]() mutable {
            PlaySystemNotificationSoundWorker(std::move(app_id), std::move(audio_src));
        });
    } else {
        PlaySystemNotificationSoundWorker(std::move(app_id), std::move(audio_src));
    }
}

bool NotificationToastWindow::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kNotificationToastWindowClassName;
        params.window_name = L"LiteShell Notifications";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST |
                          WS_EX_NOREDIRECTIONBITMAP;
        params.bounds = RectI::FromXYWH(
            0, 0,
            DipToPhysical(kCardWidthDip + kOuterPadDip * 2.0f, kDefaultSystemDpi),
            DipToPhysical(kCardMinHeightDip + kOuterPadDip * 2.0f, kDefaultSystemDpi));

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        const SizeI client_px = GetClientSizePx();
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                GetDpi())) {
            Destroy();
            return false;
        }
        RefreshThemeAndMaterial();
    }
    return true;
}

bool NotificationToastWindow::PumpQueueIntoVisible() {
    bool added_any = false;
    const uint64_t now = ::GetTickCount64();

    RectI mon_rect{};
    int32_t taskbar_top = 0;
    uint32_t mon_dpi = kDefaultSystemDpi;
    ResolvePrimaryMonitorMetrics(mon_rect, taskbar_top, mon_dpi);
    const float max_stack_h_dip = ComputeMaxStackHeightDip(mon_rect, taskbar_top, mon_dpi);

    float current_stack_h_dip = kOuterPadDip * 2.0f;
    for (size_t i = 0; i < visible_cards_.size(); ++i) {
        current_stack_h_dip += visible_cards_[i].height_dip;
        if (i + 1 < visible_cards_.size()) {
            current_stack_h_dip += kCardGapDip;
        }
    }

    while (visible_cards_.size() < kMaxVisibleCards && !pending_queue_.empty()) {
        if (!visible_cards_.empty()) {
            const float next_h_dip = MeasureCardHeightDip(pending_queue_.front());
            if (current_stack_h_dip + kCardGapDip + next_h_dip > max_stack_h_dip) {
                break;
            }
        }

        ShowNotificationToastEvent ev = std::move(pending_queue_.front());
        pending_queue_.pop_front();

        if (!EnsureWindowAndSurface()) {
            if (ev.source == NotificationToastSource::TrayBalloon) {
                os::TrayProtocolParser::DispatchBalloonEvent(
                    ev.trayOwnerHwnd, ev.trayUid, ev.trayCallbackMsg,
                    ev.trayVersion, NIN_BALLOONSHOW);
                os::TrayProtocolParser::DispatchBalloonEvent(
                    ev.trayOwnerHwnd, ev.trayUid, ev.trayCallbackMsg,
                    ev.trayVersion, NIN_BALLOONTIMEOUT);
            }
            return added_any;
        }

        if (ev.source == NotificationToastSource::TrayBalloon) {
            os::TrayProtocolParser::DispatchBalloonEvent(
                ev.trayOwnerHwnd, ev.trayUid, ev.trayCallbackMsg,
                ev.trayVersion, NIN_BALLOONSHOW);
        }

        ToastCard card{};
        card.instance_id = next_instance_id_++;
        card.data = std::move(ev);
        card.height_dip = MeasureCardHeightDip(card.data);
        card.slide_x_dip = 0.0f;
        card.opacity = 1.0f;
        card.anim_state = CardAnimState::Idle;
        card.anim_start_ms = now;
        card.remaining_ms = notification_timeout_ms_;

        // Newest card enters at the bottom (index 0 = oldest/top, back() = newest/bottom)
        PlayNotificationSoundIfAllowed(card.data);
        if (!visible_cards_.empty()) {
            current_stack_h_dip += kCardGapDip;
        }
        current_stack_h_dip += card.height_dip;
        visible_cards_.push_back(std::move(card));
        added_any = true;
    }

    if (!added_any) {
        return false;
    }

    const bool first_show = !is_window_visible_;
    RecomputeCardLayouts(first_show);
    ResizeAndPositionWindow();

    last_tick_ms_ = now;
    is_window_visible_ = true;
    RenderFrame();
    if (first_show) {
        Show(SW_SHOWNOACTIVATE);
    }
    ArmFrameTimer();
    return true;
}

float NotificationToastWindow::MeasureCardHeightDip(
    const ShowNotificationToastEvent& ev) const noexcept {
    const float text_w = kCardWidthDip - kCardPadX * 2.0f - kIconBoxDip - kIconRightGapDip;
    float content_h = kHeaderHeightDip + 2.0f;

    if (!ev.title.empty()) {
        float title_h = 20.0f;
        if (ctx_.brushFontCache != nullptr) {
            if (auto layout = ctx_.brushFontCache->CreateTextLayout(
                    ev.title, TextFormatRole::BodyStrong, text_w, 22.0f, true)) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    title_h = std::clamp(std::ceil(m.height), 18.0f, 22.0f);
                }
            }
        }
        content_h += title_h;
    }

    if (!ev.body.empty()) {
        float body_h = 18.0f;
        if (ctx_.brushFontCache != nullptr) {
            if (auto layout = ctx_.brushFontCache->CreateTextLayout(
                    ev.body, TextFormatRole::Caption, text_w, 52.0f, true)) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    body_h = std::clamp(std::ceil(m.height), 16.0f, 52.0f);
                }
            }
        }
        content_h += 2.0f + body_h;
    }

    const float total = kCardPadTop + content_h + kCardPadBottom;
    return std::clamp(total, kCardMinHeightDip, kCardMaxHeightDip);
}

void NotificationToastWindow::RecomputeCardLayouts(bool snap_positions) {
    float y = kOuterPadDip;
    for (auto& card : visible_cards_) {
        card.target_y_dip = y;
        if (snap_positions || card.current_y_dip <= 0.001f) {
            card.current_y_dip = y;
        }
        y += card.height_dip + kCardGapDip;
    }
}

HMONITOR NotificationToastWindow::ResolvePrimaryMonitor() const noexcept {
    if (ctx_.workAreaMgr != nullptr) {
        if (const MonitorInfo* primary = ctx_.workAreaMgr->GetPrimaryMonitor()) {
            if (primary->handle != nullptr) {
                return primary->handle;
            }
        }
    }
    POINT origin{0, 0};
    return ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

void NotificationToastWindow::ResolvePrimaryMonitorMetrics(
    RectI& out_mon_rect,
    int32_t& out_taskbar_top,
    uint32_t& out_dpi,
    uint32_t dpi_override) const noexcept {
    HMONITOR mon = ResolvePrimaryMonitor();
    out_dpi = (dpi_override != 0) ? dpi_override : GetDpiForMonitorSafe(mon);
    out_mon_rect = {};
    out_taskbar_top = 0;

    if (ctx_.workAreaMgr != nullptr && mon != nullptr) {
        if (const MonitorInfo* info = ctx_.workAreaMgr->FindMonitor(mon)) {
            out_mon_rect = info->monitor_rect;
            if (dpi_override == 0 && info->dpi > 0) {
                out_dpi = info->dpi;
            }
            out_taskbar_top =
                (info->taskbar_full_rect.IsEmpty() || (dpi_override != 0 && info->dpi != out_dpi))
                    ? (out_mon_rect.bottom -
                       DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi))
                    : info->taskbar_full_rect.top;
        }
    }
    if (out_mon_rect.IsEmpty() && mon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(mon, &mi) != FALSE) {
            out_mon_rect = FromWin32Rect(mi.rcMonitor);
            out_taskbar_top = out_mon_rect.bottom -
                DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi);
        }
    }
    if (out_mon_rect.IsEmpty()) {
        out_mon_rect = RectI{0, 0, 1920, 1080};
        out_taskbar_top = out_mon_rect.bottom -
            DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi);
    }
}

float NotificationToastWindow::ComputeMaxStackHeightDip(
    const RectI& mon_rect,
    int32_t taskbar_top,
    uint32_t dpi) const noexcept {
    const uint32_t eff_dpi = (dpi > 0) ? dpi : kDefaultSystemDpi;
    const int32_t top_margin_px =
        DipToPhysical((std::max)(0.0f, kScreenTopMarginDip - kOuterPadDip), eff_dpi);
    const int32_t bottom_gap_px =
        DipToPhysical(kAboveTaskbarGapDip - kOuterPadDip, eff_dpi);
    const int32_t min_top_px = mon_rect.top + top_margin_px;
    const int32_t bottom_px = taskbar_top - bottom_gap_px;
    const int32_t avail_h_px = (std::max)(0, bottom_px - min_top_px);
    const float scale = static_cast<float>(eff_dpi) / 96.0f;
    return static_cast<float>(avail_h_px) / (scale > 0.0f ? scale : 1.0f);
}

void NotificationToastWindow::ResizeAndPositionWindow(uint32_t dpi_override) {
    if (!IsValid() || visible_cards_.empty()) {
        return;
    }

    float stack_h_dip = kOuterPadDip * 2.0f;
    for (size_t i = 0; i < visible_cards_.size(); ++i) {
        stack_h_dip += visible_cards_[i].height_dip;
        if (i + 1 < visible_cards_.size()) {
            stack_h_dip += kCardGapDip;
        }
    }
    const float win_w_dip = kCardWidthDip + kOuterPadDip * 2.0f;

    RectI mon_rect{};
    int32_t taskbar_top = 0;
    uint32_t dpi = kDefaultSystemDpi;
    ResolvePrimaryMonitorMetrics(mon_rect, taskbar_top, dpi, dpi_override);

    const int32_t width_px = DipToPhysical(win_w_dip, dpi);
    const int32_t height_px = DipToPhysical(stack_h_dip, dpi);
    const int32_t right_margin_px = DipToPhysical(kScreenRightMarginDip - kOuterPadDip, dpi);
    const int32_t top_margin_px =
        DipToPhysical((std::max)(0.0f, kScreenTopMarginDip - kOuterPadDip), dpi);
    const int32_t bottom_gap_px = DipToPhysical(kAboveTaskbarGapDip - kOuterPadDip, dpi);

    const int32_t left_px = mon_rect.right - right_margin_px - width_px;
    const int32_t min_top_px = mon_rect.top + top_margin_px;
    const int32_t bottom_px = taskbar_top - bottom_gap_px;
    const int32_t top_px = (std::max)(min_top_px, bottom_px - height_px);
    const int32_t clamped_h_px = (std::max)(1, bottom_px - top_px);
    const RectI bounds{left_px, top_px, left_px + width_px, top_px + clamped_h_px};

    is_applying_geometry_ = true;
    ::SetWindowPos(
        GetHwnd(),
        HWND_TOPMOST,
        bounds.left,
        bounds.top,
        bounds.Width(),
        bounds.Height(),
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    is_applying_geometry_ = false;

    if (surface_.IsValid() &&
        (surface_.GetSizePx() != bounds.Size() || surface_.GetDpi() != dpi)) {
        surface_.Resize(bounds.Width(), bounds.Height(), dpi);
    }
}

void NotificationToastWindow::BeginDismissCard(
    size_t index,
    bool user_clicked,
    bool consume_in_store) {
    if (index >= visible_cards_.size()) {
        return;
    }
    ToastCard& card = visible_cards_[index];
    FinalizeCardDismissal(card, user_clicked, consume_in_store);

    if (card.anim_state != CardAnimState::Exiting) {
        card.anim_state = CardAnimState::Exiting;
        card.anim_start_ms = ::GetTickCount64();
        ArmFrameTimer();
    }
}

void NotificationToastWindow::FinalizeCardDismissal(
    ToastCard& card,
    bool user_clicked,
    bool consume_in_store) noexcept {
    if (card.data.source == NotificationToastSource::TrayBalloon) {
        if (!card.tray_notified_end) {
            card.tray_notified_end = true;
            os::TrayProtocolParser::DispatchBalloonEvent(
                card.data.trayOwnerHwnd,
                card.data.trayUid,
                card.data.trayCallbackMsg,
                card.data.trayVersion,
                user_clicked ? NIN_BALLOONUSERCLICK : NIN_BALLOONTIMEOUT);
        }
    } else if (card.data.source == NotificationToastSource::WinRtToast) {
        if (consume_in_store && !card.winrt_removed) {
            card.winrt_removed = true;
            if (ctx_.notificationService != nullptr && card.data.winrtId != 0) {
                ctx_.notificationService->RemoveNotificationAsync(card.data.winrtId);
            }
        }
    }

    if (consume_in_store && toast_consumed_cb_) {
        try {
            toast_consumed_cb_(card.data, false);
        } catch (...) {
        }
    }
}

void NotificationToastWindow::MuteAppFromCard(size_t index) {
    if (index >= visible_cards_.size()) {
        return;
    }
    const std::wstring app_id = !visible_cards_[index].data.appId.empty()
        ? visible_cards_[index].data.appId
        : visible_cards_[index].data.appName;
    const std::wstring app_label = !visible_cards_[index].data.appName.empty()
        ? visible_cards_[index].data.appName
        : app_id;

    if (!app_id.empty()) {
        const std::wstring app_id_low = ToLowerWide(app_id);
        if (std::find(muted_apps_lower_.begin(), muted_apps_lower_.end(), app_id_low) ==
            muted_apps_lower_.end()) {
            muted_apps_lower_.push_back(app_id_low);
        }

        if (ctx_.configCenter != nullptr) {
            AppConfig cfg = ctx_.configCenter->GetConfig();
            const std::string utf8_id = FileSystemUtils::WideToUtf8(app_id);
            bool exists = false;
            for (const auto& s : cfg.flyouts.notification_muted_apps) {
                if (ToLowerWide(FileSystemUtils::Utf8ToWide(s)) == app_id_low) {
                    exists = true;
                    break;
                }
            }
            if (!exists && !utf8_id.empty()) {
                cfg.flyouts.notification_muted_apps.push_back(utf8_id);
                (void)ctx_.configCenter->SaveConfig(cfg, true);
            }
        }
    }

    // Drop any queued items from this app
    for (auto it = pending_queue_.begin(); it != pending_queue_.end();) {
        if (IsAppMuted(it->appId, it->appName)) {
            if (it->source == NotificationToastSource::WinRtToast &&
                ctx_.notificationService != nullptr && it->winrtId != 0) {
                ctx_.notificationService->RemoveNotificationAsync(it->winrtId);
            }
            it = pending_queue_.erase(it);
        } else {
            ++it;
        }
    }

    // Notify center so muted app's archived history items are cleared too
    if (toast_consumed_cb_) {
        try {
            toast_consumed_cb_(visible_cards_[index].data, true);
        } catch (...) {
        }
    }

    // Dismiss all visible cards from this app
    for (size_t i = 0; i < visible_cards_.size(); ++i) {
        if (i == index || IsAppMuted(visible_cards_[i].data.appId, visible_cards_[i].data.appName)) {
            BeginDismissCard(i, false, true);
        }
    }

    // Brief confirmation OSD
    if (ctx_.eventBus != nullptr && !app_label.empty()) {
        ShowMiniOsdEvent osd{};
        osd.kind = MiniOsdKind::ToastWarning;
        try {
            osd.messageText = std::vformat(
                Tr(StringId::NotificationMutedToastFmt),
                std::make_wformat_args(app_label));
        } catch (...) {
            osd.messageText = app_label;
        }
        osd.durationMs = 2400;
        ctx_.eventBus->Publish(osd);
    }
}

ID2D1Bitmap1* NotificationToastWindow::EnsureCardIconBitmap(ToastCard& card) {
    if (card.icon_bitmap) {
        return card.icon_bitmap.Get();
    }
    if (ctx_.renderEngine == nullptr || !card.data.iconBgra ||
        card.data.iconWidth <= 0 || card.data.iconHeight <= 0) {
        return nullptr;
    }
    const size_t expected =
        static_cast<size_t>(card.data.iconWidth) * static_cast<size_t>(card.data.iconHeight) * 4u;
    if (card.data.iconBgra->size() < expected) {
        return nullptr;
    }
    auto res = ctx_.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(card.data.iconWidth),
        static_cast<uint32_t>(card.data.iconHeight),
        static_cast<uint32_t>(card.data.iconWidth) * 4u,
        card.data.iconBgra->data());
    if (res.IsOk() && res.Value()) {
        card.icon_bitmap = std::move(res.Value());
        return card.icon_bitmap.Get();
    }
    return nullptr;
}

void NotificationToastWindow::TickAnimationAndTimers() {
    if (!is_window_visible_ || visible_cards_.empty()) {
        HideAllImmediate();
        return;
    }

    const uint64_t now = ::GetTickCount64();
    const uint32_t dt_ms = (last_tick_ms_ > 0 && now >= last_tick_ms_)
        ? static_cast<uint32_t>((std::min)(now - last_tick_ms_, 100ULL))
        : kFrameIntervalMs;
    last_tick_ms_ = now;

    bool needs_repaint = false;
    bool removed_any = false;

    for (size_t i = 0; i < visible_cards_.size();) {
        ToastCard& card = visible_cards_[i];

        // Snap vertical stack Y offset directly without multi-frame lerp
        if (card.current_y_dip != card.target_y_dip) {
            card.current_y_dip = card.target_y_dip;
            needs_repaint = true;
        }

        if (card.anim_state == CardAnimState::Entering) {
            card.anim_state = CardAnimState::Idle;
            card.opacity = 1.0f;
            card.slide_x_dip = 0.0f;
            needs_repaint = true;
        }

        if (card.anim_state == CardAnimState::Exiting) {
            FinalizeCardDismissal(card, false, false);
            visible_cards_.erase(visible_cards_.begin() + static_cast<std::ptrdiff_t>(i));
            removed_any = true;
            needs_repaint = true;
            continue;
        }

        // Idle: count down auto-dismiss timer unless hovered
        const bool is_hovered = (hovered_card_index_ == static_cast<int32_t>(i));
        if (!is_hovered) {
            if (card.remaining_ms <= dt_ms) {
                card.remaining_ms = 0;
                FinalizeCardDismissal(card, false, !retain_on_timeout_);
                visible_cards_.erase(visible_cards_.begin() + static_cast<std::ptrdiff_t>(i));
                removed_any = true;
                needs_repaint = true;
                continue;
            } else {
                card.remaining_ms -= dt_ms;
            }
        }
        ++i;
    }

    if (removed_any) {
        hovered_card_index_ = -1;
        hovered_part_ = CardHitPart::None;
        pressed_card_index_ = -1;
        pressed_part_ = CardHitPart::None;

        if (!pending_queue_.empty() && PumpQueueIntoVisible()) {
            return;
        }
        if (visible_cards_.empty()) {
            HideAllImmediate();
            return;
        }
        RecomputeCardLayouts(false);
        ResizeAndPositionWindow();
        needs_repaint = true;
    }

    if (needs_repaint) {
        RenderFrame();
    }
}

void NotificationToastWindow::RenderFrame() {
    if (!is_window_visible_ || !surface_.IsValid() || ctx_.brushFontCache == nullptr) {
        return;
    }

    surface_.Invalidate();
    if (!surface_.BeginDraw()) {
        return;
    }
    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    if (dc == nullptr) {
        (void)surface_.EndDrawAndPresent(false);
        return;
    }

    const bool is_dark = (ctx_.themeManager != nullptr)
        ? ctx_.themeManager->GetResolvedTheme().is_dark_mode
        : true;
    auto* brushes = ctx_.brushFontCache;

    ColorRgba base_bg = brushes->GetBrushColor(ThemeBrushRole::BgElevated);
    if (is_dark) {
        base_bg.a = (std::max)(base_bg.a, 0.94f);
    } else {
        base_bg.a = (std::max)(base_bg.a, 0.96f);
    }
    const ColorRgba base_border = brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
    const ColorRgba hover_fill = brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
    const ColorRgba press_fill = brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);

    for (size_t i = 0; i < visible_cards_.size(); ++i) {
        ToastCard& card = visible_cards_[i];
        const float op = std::clamp(card.opacity, 0.0f, 1.0f);
        if (op <= 0.005f) {
            continue;
        }

        const bool is_hovered =
            (hovered_card_index_ == static_cast<int32_t>(i)) &&
            (card.anim_state != CardAnimState::Exiting);

        const float card_x = kOuterPadDip + card.slide_x_dip;
        const float card_y = card.current_y_dip;
        const float card_w = kCardWidthDip;
        const float card_h = card.height_dip;
        card.card_rect = RectF::FromXYWH(card_x, card_y, card_w, card_h);

        // Soft multi-layer elevation shadow (subtle, Fluent Win11 feel)
        {
            ColorRgba sh_outer{0.0f, 0.0f, 0.0f, (is_dark ? 0.24f : 0.11f) * op};
            if (auto* b = brushes->GetOrCreateSolidBrush(sh_outer)) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(card_x - 1.5f, card_y + 3.0f, card_x + card_w + 1.5f, card_y + card_h + 6.0f),
                        corner_radius_dip_ + 2.0f,
                        corner_radius_dip_ + 2.0f),
                    b);
            }
            ColorRgba sh_inner{0.0f, 0.0f, 0.0f, (is_dark ? 0.18f : 0.07f) * op};
            if (auto* b = brushes->GetOrCreateSolidBrush(sh_inner)) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(card_x - 0.5f, card_y + 1.0f, card_x + card_w + 0.5f, card_y + card_h + 2.5f),
                        corner_radius_dip_ + 0.5f,
                        corner_radius_dip_ + 0.5f),
                    b);
            }
        }

        // Card background
        const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
            D2D1::RectF(card_x, card_y, card_x + card_w, card_y + card_h),
            corner_radius_dip_,
            corner_radius_dip_);
        {
            ColorRgba bg = base_bg;
            bg.a *= op;
            if (auto* b = brushes->GetOrCreateSolidBrush(bg)) {
                dc->FillRoundedRectangle(bg_rr, b);
            }
            if (is_hovered) {
                ColorRgba hv = hover_fill;
                hv.a *= 0.45f * op;
                if (auto* b = brushes->GetOrCreateSolidBrush(hv)) {
                    dc->FillRoundedRectangle(bg_rr, b);
                }
            }
        }

        // Crisp 1 DIP border
        {
            ColorRgba bd = base_border;
            bd.a *= (is_hovered ? 1.25f : 1.0f) * op;
            bd.a = std::clamp(bd.a, 0.0f, 1.0f);
            if (auto* b = brushes->GetOrCreateSolidBrush(bd)) {
                dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(card_x + 0.5f, card_y + 0.5f, card_x + card_w - 0.5f, card_y + card_h - 0.5f),
                        corner_radius_dip_,
                        corner_radius_dip_),
                    b,
                    1.0f);
            }
        }

        auto mod_brush = [&](ThemeBrushRole role) -> ID2D1SolidColorBrush* {
            if (op >= 0.999f) {
                return brushes->GetBrush(role);
            }
            ColorRgba c = brushes->GetBrushColor(role);
            c.a *= op;
            return brushes->GetOrCreateSolidBrush(c);
        };

        // Left app icon (32x32 centered vertically in upper body)
        const uint32_t dpi = (GetDpi() >= 96) ? GetDpi() : 96;
        const float icon_x = card_x + kCardPadX;
        const float icon_y = card_y + (card_h - kIconBoxDip) * 0.5f;
        const RectF icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
            RectF::FromXYWH(icon_x, icon_y, kIconBoxDip, kIconBoxDip), dpi);
        const D2D1_RECT_F icon_dest = D2D1::RectF(
            icon_snap.left, icon_snap.top, icon_snap.right, icon_snap.bottom);

        if (ID2D1Bitmap1* bmp = EnsureCardIconBitmap(card)) {
            const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
            const uint32_t dest_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(kIconBoxDip, dpi)));
            const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
            dc->DrawBitmap(
                bmp,
                icon_dest,
                op,
                exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            // Clean tinted circular fallback badge
            ColorRgba badge_bg = brushes->GetBrushColor(ThemeBrushRole::AccentSubtle);
            ThemeBrushRole glyph_role = ThemeBrushRole::AccentTextFill;
            FluentIconGlyph glyph = FluentIconGlyph::Ringer;
            if (card.data.source == NotificationToastSource::TrayBalloon) {
                const uint32_t icon_mask = card.data.infoFlags & NIIF_ICON_MASK;
                if (icon_mask == NIIF_WARNING) {
                    glyph = FluentIconGlyph::Warning;
                    glyph_role = ThemeBrushRole::Warning;
                } else if (icon_mask == NIIF_ERROR) {
                    glyph = FluentIconGlyph::ErrorBadge;
                    glyph_role = ThemeBrushRole::Danger;
                }
            } else if (card.data.source == NotificationToastSource::InternalAction) {
                const bool is_update_completed =
                    (card.data.activationType == L"liteshell:open-settings-updates" &&
                     card.data.launchArgs.empty());
                glyph = is_update_completed ? FluentIconGlyph::CheckMark : FluentIconGlyph::Download;
            }
            badge_bg.a *= op;
            if (auto* b = brushes->GetOrCreateSolidBrush(badge_bg)) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(icon_dest, kIconBoxDip * 0.5f, kIconBoxDip * 0.5f),
                    b);
            }
            if (auto* gb = mod_brush(glyph_role)) {
                brushes->DrawIconGlyph(
                    dc,
                    glyph,
                    RectF::FromXYWH(icon_x, icon_y, kIconBoxDip, kIconBoxDip),
                    gb,
                    16.0f);
            }
        }

        // Top-right action buttons (Close + Mute app)
        const bool is_update_completed =
            (card.data.source == NotificationToastSource::InternalAction &&
             card.data.activationType == L"liteshell:open-settings-updates" &&
             card.data.launchArgs.empty());
        const float close_x = card_x + card_w - kCardPadX - kActionBtnSizeDip + 4.0f;
        const float btn_y = card_y + kCardPadTop - 2.0f;
        const float mute_x = close_x - kActionBtnGapDip - kActionBtnSizeDip;
        card.close_btn_rect = RectF::FromXYWH(close_x, btn_y, kActionBtnSizeDip, kActionBtnSizeDip);
        card.mute_btn_rect = is_update_completed
            ? RectF{}
            : RectF::FromXYWH(mute_x, btn_y, kActionBtnSizeDip, kActionBtnSizeDip);

        // Text column geometry
        const float text_x = icon_x + kIconBoxDip + kIconRightGapDip;
        const float header_right = (is_hovered && !is_update_completed) ? (mute_x - 6.0f) : (close_x - 4.0f);
        const float header_w = (std::max)(40.0f, header_right - text_x);
        const float text_w = (std::max)(40.0f, (card_x + card_w - kCardPadX) - text_x);

        ID2D1SolidColorBrush* primary_brush = mod_brush(ThemeBrushRole::TextPrimary);
        ID2D1SolidColorBrush* secondary_brush = mod_brush(ThemeBrushRole::TextSecondary);

        // Header: App display name
        const std::wstring app_label = !card.data.appName.empty()
            ? card.data.appName
            : std::wstring(Tr(StringId::NotificationDefaultApp));
        if (secondary_brush != nullptr) {
            if (auto layout = brushes->GetOrCreateTextLayout(
                    app_label, TextFormatRole::Caption, header_w, kHeaderHeightDip, true)) {
                dc->DrawTextLayout(D2D1::Point2F(text_x, card_y + kCardPadTop), layout.Get(), secondary_brush);
            }
        }

        // Draw action buttons: always show subtle close on hover (and mute on hover)
        if (is_hovered) {
            auto draw_action_btn = [&](const RectF& rc, CardHitPart part, FluentIconGlyph glyph) {
                const bool part_hovered =
                    (hovered_card_index_ == static_cast<int32_t>(i) && hovered_part_ == part);
                const bool part_pressed =
                    (pressed_card_index_ == static_cast<int32_t>(i) && pressed_part_ == part);
                if (part_pressed || part_hovered) {
                    ColorRgba fill = part_pressed ? press_fill : hover_fill;
                    fill.a *= op;
                    if (auto* fb = brushes->GetOrCreateSolidBrush(fill)) {
                        dc->FillRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f),
                            fb);
                    }
                }
                if (auto* ib = part_hovered ? primary_brush : secondary_brush) {
                    brushes->DrawIconGlyph(dc, glyph, rc, ib, 11.5f);
                }
            };
            if (!is_update_completed) {
                draw_action_btn(card.mute_btn_rect, CardHitPart::MuteButton, FluentIconGlyph::RingerSilent);
            }
            draw_action_btn(card.close_btn_rect, CardHitPart::CloseButton, FluentIconGlyph::Cancel);
        }

        // Title & body
        float cursor_y = card_y + kCardPadTop + kHeaderHeightDip + 1.0f;
        if (!card.data.title.empty() && primary_brush != nullptr) {
            if (auto layout = brushes->GetOrCreateTextLayout(
                    card.data.title, TextFormatRole::BodyStrong, text_w, 22.0f, true)) {
                DWRITE_TEXT_METRICS m{};
                float h = 20.0f;
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    h = std::clamp(std::ceil(m.height), 18.0f, 22.0f);
                }
                dc->DrawTextLayout(D2D1::Point2F(text_x, cursor_y), layout.Get(), primary_brush);
                cursor_y += h + 2.0f;
            }
        }

        if (!card.data.body.empty() && secondary_brush != nullptr) {
            const float avail_h = (std::max)(16.0f, (card_y + card_h - kCardPadBottom) - cursor_y);
            if (auto layout = brushes->GetOrCreateTextLayout(
                    card.data.body, TextFormatRole::Caption, text_w, avail_h, true)) {
                dc->DrawTextLayout(D2D1::Point2F(text_x, cursor_y), layout.Get(), secondary_brush);
            }
        }
    }

    (void)surface_.EndDrawAndPresent(false);
}

std::pair<int32_t, NotificationToastWindow::CardHitPart> NotificationToastWindow::HitTestDip(
    PointF dip_pt) const noexcept {
    for (size_t i = 0; i < visible_cards_.size(); ++i) {
        const auto& card = visible_cards_[i];
        if (card.anim_state == CardAnimState::Exiting) {
            continue;
        }
        if (card.card_rect.Contains(dip_pt)) {
            if (card.close_btn_rect.Contains(dip_pt)) {
                return {static_cast<int32_t>(i), CardHitPart::CloseButton};
            }
            if (card.mute_btn_rect.Contains(dip_pt)) {
                return {static_cast<int32_t>(i), CardHitPart::MuteButton};
            }
            return {static_cast<int32_t>(i), CardHitPart::Body};
        }
    }
    return {-1, CardHitPart::None};
}

void NotificationToastWindow::UpdateHoverFromClientPx(PointI client_px) {
    const uint32_t dpi = surface_.IsValid() ? surface_.GetDpi() : GetDpi();
    const PointF dip_pt{
        PhysicalToDip(client_px.x, dpi),
        PhysicalToDip(client_px.y, dpi),
    };
    const auto [idx, part] = HitTestDip(dip_pt);

    if (idx != hovered_card_index_ || part != hovered_part_) {
        // Give a hovered card a small grace period when pointer leaves it
        if (hovered_card_index_ >= 0 &&
            hovered_card_index_ < static_cast<int32_t>(visible_cards_.size()) &&
            hovered_card_index_ != idx) {
            auto& prev = visible_cards_[static_cast<size_t>(hovered_card_index_)];
            prev.remaining_ms = (std::max)(prev.remaining_ms, 1500u);
        }
        hovered_card_index_ = idx;
        hovered_part_ = part;
        RenderFrame();
    }
}

void NotificationToastWindow::RefreshThemeAndMaterial() {
    if (ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip + 2.0f, 6.0f, 14.0f);
    }
    if (is_window_visible_) {
        RenderFrame();
    }
}

void NotificationToastWindow::OnDeviceLostRecovered() {
    for (auto& card : visible_cards_) {
        card.icon_bitmap.Reset();
    }
    if (!is_window_visible_) {
        surface_.SuspendSurfaceResources();
        return;
    }
    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        RenderFrame();
    }
}

void NotificationToastWindow::RepositionOnPrimaryMonitor() {
    if (!is_window_visible_ || !IsValid()) {
        return;
    }
    ResizeAndPositionWindow();
    RenderFrame();
}

void NotificationToastWindow::TrimResources() {
    if (!is_window_visible_) {
        DisarmFrameTimer();
        surface_.SuspendSurfaceResources();
    }
}

void NotificationToastWindow::ArmFrameTimer() noexcept {
    if (!frame_timer_armed_ && IsValid()) {
        ::SetTimer(GetHwnd(), kFrameTimerId, kFrameIntervalMs, nullptr);
        frame_timer_armed_ = true;
    }
}

void NotificationToastWindow::DisarmFrameTimer() noexcept {
    if (frame_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kFrameTimerId);
    }
    frame_timer_armed_ = false;
}

std::optional<LRESULT> NotificationToastWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST: {
            if (!is_window_visible_ || visible_cards_.empty()) {
                return HTTRANSPARENT;
            }
            POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ::ScreenToClient(GetHwnd(), &pt);
            const uint32_t dpi = surface_.IsValid() ? surface_.GetDpi() : GetDpi();
            const PointF dip_pt{PhysicalToDip(pt.x, dpi), PhysicalToDip(pt.y, dpi)};
            const auto [idx, part] = HitTestDip(dip_pt);
            return (idx >= 0) ? HTCLIENT : HTTRANSPARENT;
        }

        case WM_MOUSEMOVE: {
            if (!tracking_mouse_leave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = GetHwnd();
                if (::TrackMouseEvent(&tme) != FALSE) {
                    tracking_mouse_leave_ = true;
                }
            }
            UpdateHoverFromClientPx(PointI{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            return 0;
        }

        case WM_MOUSELEAVE: {
            tracking_mouse_leave_ = false;
            if (hovered_card_index_ >= 0 &&
                hovered_card_index_ < static_cast<int32_t>(visible_cards_.size())) {
                auto& prev = visible_cards_[static_cast<size_t>(hovered_card_index_)];
                prev.remaining_ms = (std::max)(prev.remaining_ms, 1500u);
            }
            hovered_card_index_ = -1;
            hovered_part_ = CardHitPart::None;
            pressed_card_index_ = -1;
            pressed_part_ = CardHitPart::None;
            RenderFrame();
            return 0;
        }

        case WM_LBUTTONDOWN: {
            const PointI pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            UpdateHoverFromClientPx(pt);
            pressed_card_index_ = hovered_card_index_;
            pressed_part_ = hovered_part_;
            if (pressed_card_index_ >= 0) {
                RenderFrame();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const PointI pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            UpdateHoverFromClientPx(pt);
            const int32_t idx = hovered_card_index_;
            const CardHitPart part = hovered_part_;
            const bool matched = (idx >= 0 && idx == pressed_card_index_ && part == pressed_part_);
            pressed_card_index_ = -1;
            pressed_part_ = CardHitPart::None;

            if (matched && idx < static_cast<int32_t>(visible_cards_.size())) {
                const size_t u = static_cast<size_t>(idx);
                if (part == CardHitPart::CloseButton) {
                    BeginDismissCard(u, false);
                } else if (part == CardHitPart::MuteButton) {
                    if (visible_cards_[u].data.source == NotificationToastSource::InternalAction &&
                        visible_cards_[u].data.activationType == L"liteshell:open-settings-updates") {
                        const std::wstring ver_w = visible_cards_[u].data.launchArgs;
                        const std::string ver_utf8 = os::FileSystemUtils::WideToUtf8(ver_w);
                        bool saved = false;
                        if (!ver_utf8.empty() && ctx_.configCenter != nullptr) {
                            auto cfg = ctx_.configCenter->GetConfig();
                            cfg.general.ignored_update_version = ver_utf8;
                            saved = ctx_.configCenter->SaveConfig(cfg, true);
                        }
                        BeginDismissCard(u, false);
                        if (saved && ctx_.eventBus != nullptr && !ver_w.empty()) {
                            events::ShowMiniOsdEvent osd{};
                            osd.kind = events::MiniOsdKind::ToastSuccess;
                            osd.messageText = I18n::IsEnglish()
                                ? std::format(L"Ignored update v{}", ver_w)
                                : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", ver_w));
                            osd.durationMs = 2400;
                            ctx_.eventBus->Publish(osd);
                        }
                    } else {
                        MuteAppFromCard(u);
                    }
                } else if (part == CardHitPart::Body) {
                    if (visible_cards_[u].data.source == NotificationToastSource::WinRtToast) {
                        os::ToastActivationRequest req{};
                        req.app_id = visible_cards_[u].data.appId;
                        req.app_name = visible_cards_[u].data.appName;
                        req.launch_args = visible_cards_[u].data.launchArgs;
                        req.activation_type = visible_cards_[u].data.activationType;
                        (void)::AllowSetForegroundWindow(ASFW_ANY);
                        BeginDismissCard(u, true);
                        os::NotificationListenerService::ActivateToastAsync(std::move(req));
                    } else if (visible_cards_[u].data.source == NotificationToastSource::InternalAction &&
                               visible_cards_[u].data.activationType == L"liteshell:open-settings-updates") {
                        BeginDismissCard(u, true);
                        if (ctx_.eventBus != nullptr) {
                            events::RequestToggleFlyoutEvent open_ev{};
                            open_ev.target = events::FlyoutKind::SettingsDialog;
                            open_ev.mode = events::FlyoutToggleMode::OpenOnly;
                            open_ev.settingsTab = events::SettingsTargetTab::LiteShell;
                            open_ev.scrollToBottom = true;
                            ctx_.eventBus->Publish(open_ev);
                        }
                    } else {
                        BeginDismissCard(u, true);
                    }
                }
            } else {
                RenderFrame();
            }
            return 0;
        }

        case WM_TIMER: {
            if (wparam == kFrameTimerId) {
                TickAnimationAndTimers();
                return 0;
            }
            break;
        }

        case WM_CLOSE:
            HideAllImmediate();
            return 0;

        default:
            break;
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void NotificationToastWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    (void)suggested_rect;
    if (is_applying_geometry_) {
        return;
    }
    if (is_window_visible_ && !visible_cards_.empty()) {
        ResizeAndPositionWindow(new_dpi);
        RenderFrame();
    }
}

void NotificationToastWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_window_visible_ && surface_.IsValid()) {
        RenderFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
