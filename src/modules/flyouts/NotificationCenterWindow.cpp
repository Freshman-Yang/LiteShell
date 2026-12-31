#include "os/pch.h"
#include "NotificationCenterWindow.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/services/NotificationListenerService.h"
#include "os/services/SystemSettingsService.h"
#include "os/system/FileSystemUtils.h"
#include "common/I18n.h"
#include "ui/LayoutEngine.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>

namespace liteshell::modules {

namespace {

constexpr wchar_t kNotificationCenterWindowClassName[] = L"LiteShell_NotificationCenterWnd";
constexpr float kOuterPadXDip = 12.0f;
constexpr float kListPadTopDip = 4.0f;
constexpr float kListPadBottomDip = 10.0f;
constexpr float kCardGapDip = 8.0f;
constexpr float kCardPadXDip = 12.0f;
constexpr float kCardPadTopDip = 10.0f;
constexpr float kCardPadBottomDip = 10.0f;
constexpr float kCardRadiusDip = 8.0f;
constexpr float kCardMinHeightDip = 64.0f;
constexpr float kCardMaxHeightDip = 120.0f;
constexpr float kIconBoxDip = 18.0f;
constexpr float kIconRightGapDip = 8.0f;
constexpr float kMetaRowHeightDip = 20.0f;
constexpr float kActionBtnSizeDip = 22.0f;
constexpr float kActionBtnGapDip = 2.0f;
constexpr float kHeaderBtnHeightDip = 26.0f;
constexpr float kScrollWheelStepDip = 48.0f;
constexpr UINT_PTR kTooltipTimerId = 1;
constexpr UINT kTooltipDelayMs = 350;

// Kernel-published WNF_DX_DISPLAY_CONFIG_CHANGE_NOTIFICATION (same trigger used by
// Windows 11 QuietHours.dll QuietMomentPresentation; fires without explorer.exe).
constexpr uint64_t kWnfDxDisplayConfigChange = 0x41C61629A3BC5835ULL;
constexpr uint64_t kFileTimeUnixEpochOffset = 116444736000000000ULL;
constexpr uint64_t kFeatureUpdateQuietWindowSec = 3600ULL;
constexpr uint64_t kFeatureUpdateQuietWindowMs = kFeatureUpdateQuietWindowSec * 1000ULL;

using PfnDisplayWnfCallback = LONG(NTAPI*)(
    uint64_t state_name,
    uint32_t change_stamp,
    void* type_id,
    void* callback_context,
    const void* buffer,
    uint32_t length);

using PfnRtlSubscribeWnfStateChangeNotification = LONG(NTAPI*)(
    void** subscription,
    uint64_t state_name,
    uint32_t change_stamp,
    PfnDisplayWnfCallback callback,
    void* callback_context,
    void* type_id,
    uint32_t serialization_group,
    uint32_t flags);

using PfnRtlUnsubscribeWnfNotificationWaitForCompletion = LONG(NTAPI*)(void* subscription);

struct DisplayWnfApi {
    PfnRtlSubscribeWnfStateChangeNotification subscribe = nullptr;
    PfnRtlUnsubscribeWnfNotificationWaitForCompletion unsubscribe = nullptr;
};

[[nodiscard]] const DisplayWnfApi& GetDisplayWnfApi() noexcept {
    static const DisplayWnfApi api = []() noexcept {
        DisplayWnfApi a{};
        if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
            a.subscribe = reinterpret_cast<PfnRtlSubscribeWnfStateChangeNotification>(
                ::GetProcAddress(ntdll, "RtlSubscribeWnfStateChangeNotification"));
            a.unsubscribe = reinterpret_cast<PfnRtlUnsubscribeWnfNotificationWaitForCompletion>(
                ::GetProcAddress(ntdll, "RtlUnsubscribeWnfNotificationWaitForCompletion"));
        }
        return a;
    }();
    return api;
}

[[nodiscard]] bool IsFullscreenOcclusion(OcclusionState state) noexcept {
    return state == OcclusionState::FullscreenExclusiveGame ||
           state == OcclusionState::FullscreenRemoteOrVm;
}

[[nodiscard]] bool IsHourInDndWindow(int32_t hour, int32_t start_hour, int32_t end_hour) noexcept {
    if (start_hour == end_hour) {
        return false;
    }
    return (start_hour < end_hour)
        ? (hour >= start_hour && hour < end_hour)
        : (hour >= start_hour || hour < end_hour);
}

[[nodiscard]] uint32_t MsUntilNextDndBoundary(
    const SYSTEMTIME& local, int32_t start_hour, int32_t end_hour, bool in_window) noexcept {
    constexpr int64_t kMsPerDay = 86400000LL;
    const int64_t now_ms =
        ((static_cast<int64_t>(local.wHour) * 60LL + local.wMinute) * 60LL + local.wSecond) * 1000LL +
        local.wMilliseconds;
    const int64_t target_ms = static_cast<int64_t>(in_window ? end_hour : start_hour) * 3600000LL;
    int64_t delta = target_ms - now_ms;
    if (delta <= 0) {
        delta += kMsPerDay;
    }
    return static_cast<uint32_t>(std::clamp<int64_t>(delta + 100LL, 250LL, 60000LL));
}

[[nodiscard]] int64_t DaysFromCivilDate(int32_t y, uint32_t m, uint32_t d) noexcept {
    y -= (m <= 2u) ? 1 : 0;
    const int32_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153u * (m + (m > 2u ? static_cast<uint32_t>(-3) : 9u)) + 2u) / 5u + d - 1u;
    const uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
}

[[nodiscard]] int64_t ComputeDndSchedulePeriodKey(
    const SYSTEMTIME& local,
    int32_t start_hour,
    int32_t end_hour,
    bool in_window) noexcept {
    int64_t anchor_day = DaysFromCivilDate(local.wYear, local.wMonth, local.wDay);
    const int32_t hour = static_cast<int32_t>(local.wHour);
    if (start_hour > end_hour) {
        if (in_window && hour < end_hour) {
            --anchor_day;
        }
    } else {
        if (!in_window && hour < start_hour) {
            --anchor_day;
        }
    }
    return (anchor_day << 1) | (in_window ? 1LL : 0LL);
}

[[nodiscard]] std::wstring ToLowerWideLocal(std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (wchar_t ch : sv) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] uint64_t GetCurrentUtcFileTime() noexcept {
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

// Checks whether Windows is within the first hour after a feature update (Post-OOBE):
// 1) HKCU\...\Notifications\QuietHours\PostOOBETimer\FirstRunTime (Unix time_t seconds,
//    maintained by WpnUserService / QuietHours.dll on first sign-in after update);
// 2) HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\InstallTime (UTC FILETIME) or
//    InstallDate (Unix seconds), updated by Windows Setup on every feature update.
// Returns remaining quiet milliseconds (0 when outside the 1-hour window).
[[nodiscard]] uint32_t ComputePostFeatureUpdateRemainingMs() noexcept {
    const uint64_t now_ft = GetCurrentUtcFileTime();
    const uint64_t now_unix = (now_ft >= kFileTimeUnixEpochOffset)
        ? ((now_ft - kFileTimeUnixEpochOffset) / 10000000ULL)
        : 0ULL;

    uint32_t remaining_ms = 0;

    // Source 1: WpnUserService PostOOBETimer\FirstRunTime (8-byte Unix time_t)
    {
        int64_t first_run_unix = 0;
        DWORD cb = sizeof(first_run_unix);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\QuietHours\\PostOOBETimer",
                L"FirstRunTime",
                RRF_RT_REG_BINARY | RRF_RT_REG_QWORD,
                nullptr,
                &first_run_unix,
                &cb) == ERROR_SUCCESS &&
            cb == sizeof(first_run_unix) &&
            first_run_unix > 0 &&
            now_unix >= static_cast<uint64_t>(first_run_unix)) {
            const uint64_t elapsed_sec = now_unix - static_cast<uint64_t>(first_run_unix);
            if (elapsed_sec < kFeatureUpdateQuietWindowSec) {
                const uint32_t rem = static_cast<uint32_t>(
                    (kFeatureUpdateQuietWindowSec - elapsed_sec) * 1000ULL);
                remaining_ms = (std::max)(remaining_ms, rem);
            }
        }
    }

    // Source 2: CurrentVersion\InstallTime (UTC FILETIME) -> fallback InstallDate (Unix seconds)
    {
        uint64_t install_ft = 0;
        DWORD cb = sizeof(install_ft);
        if (::RegGetValueW(
                HKEY_LOCAL_MACHINE,
                L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                L"InstallTime",
                RRF_RT_REG_QWORD,
                nullptr,
                &install_ft,
                &cb) == ERROR_SUCCESS &&
            cb == sizeof(install_ft) &&
            install_ft > 0) {
            if (now_ft >= install_ft) {
                const uint64_t elapsed_ms = (now_ft - install_ft) / 10000ULL;
                if (elapsed_ms < kFeatureUpdateQuietWindowMs) {
                    const uint32_t rem = static_cast<uint32_t>(
                        kFeatureUpdateQuietWindowMs - elapsed_ms);
                    remaining_ms = (std::max)(remaining_ms, rem);
                }
            }
        } else {
            DWORD install_date = 0;
            DWORD cb_date = sizeof(install_date);
            if (::RegGetValueW(
                    HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                    L"InstallDate",
                    RRF_RT_REG_DWORD,
                    nullptr,
                    &install_date,
                    &cb_date) == ERROR_SUCCESS &&
                cb_date == sizeof(install_date) &&
                install_date > 0 &&
                now_unix >= static_cast<uint64_t>(install_date)) {
                const uint64_t elapsed_sec = now_unix - static_cast<uint64_t>(install_date);
                if (elapsed_sec < kFeatureUpdateQuietWindowSec) {
                    const uint32_t rem = static_cast<uint32_t>(
                        (kFeatureUpdateQuietWindowSec - elapsed_sec) * 1000ULL);
                    remaining_ms = (std::max)(remaining_ms, rem);
                }
            }
        }
    }

    return remaining_ms;
}

[[nodiscard]] bool SameAppIdentity(
    std::wstring_view a_id,
    std::wstring_view a_name,
    std::wstring_view b_id,
    std::wstring_view b_name) {
    const std::wstring al_id = ToLowerWideLocal(a_id);
    const std::wstring bl_id = ToLowerWideLocal(b_id);
    if (!al_id.empty() && !bl_id.empty() && al_id == bl_id) {
        return true;
    }
    const std::wstring al_name = ToLowerWideLocal(a_name);
    const std::wstring bl_name = ToLowerWideLocal(b_name);
    if (!al_name.empty() && !bl_name.empty() && al_name == bl_name) {
        return true;
    }
    if (!al_id.empty() && !bl_name.empty() && al_id == bl_name) {
        return true;
    }
    if (!al_name.empty() && !bl_id.empty() && al_name == bl_id) {
        return true;
    }
    return false;
}

[[nodiscard]] IDWriteTextFormat* GetCardTitleFormat(BrushAndFontCache* brushes) {
    return brushes->GetOrCreateTextFormat(
        L"",
        13.5f,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        DWRITE_WORD_WRAPPING_NO_WRAP);
}

[[nodiscard]] IDWriteTextFormat* GetCardBodyFormat(BrushAndFontCache* brushes) {
    return brushes->GetOrCreateTextFormat(
        L"",
        12.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        DWRITE_WORD_WRAPPING_WRAP);
}

} // namespace

NotificationCenterWindow::NotificationCenterWindow() = default;

NotificationCenterWindow::~NotificationCenterWindow() noexcept {
    Shutdown();
}

bool NotificationCenterWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    initialized_ = true;
    alive_token_ = std::make_shared<std::atomic<bool>>(true);
    if (schedule_timer_ == nullptr) {
        schedule_timer_ = ::CreateThreadpoolTimer(
            &NotificationCenterWindow::OnScheduleTimerCallback,
            this,
            nullptr);
    }
    if (ctx_.configCenter != nullptr) {
        ApplyConfig(ctx_.configCenter->GetConfig().flyouts);
    } else {
        SyncDisplayConfigWnfSubscription();
        RefreshDuplicatingDisplayState();
        SeedFullscreenOcclusionFromMonitors();
        EvaluateDoNotDisturbRules(true);
    }
    return true;
}

uint32_t NotificationCenterWindow::GetUnreadCount() const noexcept {
    uint32_t unread = 0;
    for (const auto& item : items_) {
        if (item.is_unread) {
            ++unread;
        }
    }
    return unread;
}

void NotificationCenterWindow::MarkAllRead() noexcept {
    for (auto& item : items_) {
        item.is_unread = false;
    }
}

void NotificationCenterWindow::PublishStateIfChanged(bool force) {
    if (ctx_.eventBus == nullptr) {
        return;
    }
    const uint32_t unread = GetUnreadCount();
    const uint32_t total = static_cast<uint32_t>(items_.size());
    if (!force && has_published_state_ &&
        last_published_dnd_ == do_not_disturb_ &&
        last_published_unread_ == unread &&
        last_published_total_ == total) {
        return;
    }
    has_published_state_ = true;
    last_published_dnd_ = do_not_disturb_;
    last_published_unread_ = unread;
    last_published_total_ = total;
    ctx_.eventBus->Publish(NotificationCenterStateChangedEvent{
        do_not_disturb_,
        unread,
        total,
    });
}

void NotificationCenterWindow::Shutdown() noexcept {
    initialized_ = false;
    has_published_state_ = false;
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    UnsubscribeDisplayConfigWnf();
    StopScheduleTimer();
    if (schedule_timer_ != nullptr) {
        ::CloseThreadpoolTimer(schedule_timer_);
        schedule_timer_ = nullptr;
    }
    monitor_occlusion_.clear();
    DismissTooltip();
    is_visible_ = false;
    tracking_mouse_leave_ = false;
    hovered_zone_ = HitZone::None;
    hovered_item_index_ = -1;
    pressed_zone_ = HitZone::None;
    pressed_item_index_ = -1;
    smooth_scroll_.Cancel(&anim_host_, 0.0f);
    anim_host_.SuspendAnimationTimer();
    anim_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr);
    anim_host_.SetRootWidget(nullptr);
    anim_owner_.reset();
    scrollbar_.Reset();
    for (auto& item : items_) {
        item.icon_bitmap.Reset();
    }
    items_.clear();
    surface_.Shutdown();
    Destroy();
}

void NotificationCenterWindow::ApplyConfig(const FlyoutsConfig& cfg) {
    const int32_t next_start = static_cast<int32_t>(cfg.notification_dnd_schedule_start_hour % 24u);
    const int32_t next_end = static_cast<int32_t>(cfg.notification_dnd_schedule_end_hour % 24u);
    const bool schedule_changed =
        (dnd_schedule_enabled_ != cfg.notification_dnd_schedule_enabled) ||
        (dnd_schedule_start_hour_ != next_start) ||
        (dnd_schedule_end_hour_ != next_end);
    const bool dup_rule_changed = (dnd_when_duplicating_ != cfg.notification_dnd_when_duplicating);
    const bool fs_rule_changed = (dnd_when_fullscreen_ != cfg.notification_dnd_when_fullscreen);
    const bool update_rule_changed =
        (dnd_after_feature_update_ != cfg.notification_dnd_after_feature_update);

    if (schedule_changed) {
        last_schedule_period_key_.reset();
        schedule_manual_override_.reset();
    }
    if (dup_rule_changed) {
        duplicating_suppressed_ = false;
    }
    if (fs_rule_changed) {
        fullscreen_suppressed_ = false;
    }
    if (update_rule_changed) {
        post_update_suppressed_ = false;
    }

    manual_do_not_disturb_ = cfg.notification_do_not_disturb;
    dnd_schedule_enabled_ = cfg.notification_dnd_schedule_enabled;
    dnd_schedule_start_hour_ = next_start;
    dnd_schedule_end_hour_ = next_end;
    dnd_when_duplicating_ = cfg.notification_dnd_when_duplicating;
    dnd_when_fullscreen_ = cfg.notification_dnd_when_fullscreen;
    dnd_after_feature_update_ = cfg.notification_dnd_after_feature_update;

    SyncDisplayConfigWnfSubscription();
    if (!has_published_state_ || dup_rule_changed) {
        RefreshDuplicatingDisplayState();
    }
    if (!has_published_state_ || (fs_rule_changed && dnd_when_fullscreen_)) {
        SeedFullscreenOcclusionFromMonitors();
    }

    EvaluateDoNotDisturbRules(!has_published_state_);
}

void NotificationCenterWindow::RefreshDuplicatingDisplayState() noexcept {
    if (!dnd_when_duplicating_) {
        duplicating_display_active_ = false;
        return;
    }
    duplicating_display_active_ =
        (os::QueryDisplayTopologyMode() == os::DisplayTopologyMode::Clone);
}

void NotificationCenterWindow::SeedFullscreenOcclusionFromMonitors() noexcept {
    if (ctx_.workAreaMgr == nullptr) {
        return;
    }
    const auto& monitors = ctx_.workAreaMgr->GetMonitors();
    for (const auto& mon : monitors) {
        if (mon.handle == nullptr) {
            continue;
        }
        if (monitor_occlusion_.find(mon.handle) == monitor_occlusion_.end()) {
            const bool is_fs = os::WorkAreaManager::IsMonitorRunningFullscreenApp(mon.handle);
            monitor_occlusion_[mon.handle] =
                is_fs ? OcclusionState::FullscreenExclusiveGame : OcclusionState::Normal;
        }
    }
}

bool NotificationCenterWindow::HasFullscreenMonitor() const noexcept {
    for (const auto& [mon, state] : monitor_occlusion_) {
        (void)mon;
        if (IsFullscreenOcclusion(state)) {
            return true;
        }
    }
    return false;
}

void NotificationCenterWindow::SyncDisplayConfigWnfSubscription() noexcept {
    if (!dnd_when_duplicating_) {
        UnsubscribeDisplayConfigWnf();
        return;
    }
    if (display_config_wnf_sub_ != nullptr) {
        return;
    }
    const DisplayWnfApi& wnf = GetDisplayWnfApi();
    if (wnf.subscribe == nullptr || wnf.unsubscribe == nullptr) {
        return;
    }
    const LONG st = wnf.subscribe(
        &display_config_wnf_sub_,
        kWnfDxDisplayConfigChange,
        0,
        &NotificationCenterWindow::OnDisplayConfigWnfCallback,
        this,
        nullptr,
        0,
        0);
    if (st < 0) {
        display_config_wnf_sub_ = nullptr;
    }
}

void NotificationCenterWindow::UnsubscribeDisplayConfigWnf() noexcept {
    if (display_config_wnf_sub_ == nullptr) {
        return;
    }
    const DisplayWnfApi& wnf = GetDisplayWnfApi();
    if (wnf.unsubscribe != nullptr) {
        (void)wnf.unsubscribe(display_config_wnf_sub_);
    }
    display_config_wnf_sub_ = nullptr;
}

LONG NTAPI NotificationCenterWindow::OnDisplayConfigWnfCallback(
    uint64_t /*state_name*/,
    uint32_t /*change_stamp*/,
    void* /*type_id*/,
    void* callback_context,
    const void* /*buffer*/,
    uint32_t /*length*/) noexcept {
    auto* self = static_cast<NotificationCenterWindow*>(callback_context);
    if (self == nullptr) {
        return 0;
    }
    auto token = self->alive_token_;
    if (!token || !token->load(std::memory_order_acquire) || self->ctx_.eventBus == nullptr) {
        return 0;
    }
    self->ctx_.eventBus->PostCallbackToMainThread([self, token]() {
        if (!token || !token->load(std::memory_order_acquire)) {
            return;
        }
        self->OnDisplayConfigChanged();
    });
    return 0;
}

void NotificationCenterWindow::OnDisplayConfigChanged() {
    RefreshDuplicatingDisplayState();
    EvaluateDoNotDisturbRules(false);
}

void NotificationCenterWindow::OnDisplayTopologyChanged(
    const std::vector<MonitorDescriptor>& monitors) {
    if (!monitors.empty()) {
        for (auto it = monitor_occlusion_.begin(); it != monitor_occlusion_.end(); ) {
            const bool still_present = std::any_of(
                monitors.begin(),
                monitors.end(),
                [h = it->first](const MonitorDescriptor& m) noexcept { return m.monitor == h; });
            if (!still_present) {
                it = monitor_occlusion_.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& mon : monitors) {
            if (mon.monitor != nullptr &&
                monitor_occlusion_.find(mon.monitor) == monitor_occlusion_.end()) {
                const bool is_fs = os::WorkAreaManager::IsMonitorRunningFullscreenApp(mon.monitor);
                monitor_occlusion_[mon.monitor] =
                    is_fs ? OcclusionState::FullscreenExclusiveGame : OcclusionState::Normal;
            }
        }
    }
    if (!initialized_) {
        return;
    }
    RefreshDuplicatingDisplayState();
    EvaluateDoNotDisturbRules(false);
}

void NotificationCenterWindow::OnMonitorOcclusionChanged(HMONITOR monitor, OcclusionState state) {
    if (monitor == nullptr) {
        return;
    }
    monitor_occlusion_[monitor] = state;
    if (!initialized_) {
        return;
    }
    EvaluateDoNotDisturbRules(false);
}

void NotificationCenterWindow::UpdateScheduleTimer(uint32_t delay_ms) noexcept {
    if (schedule_timer_ == nullptr) {
        return;
    }
    const uint32_t clamped_ms = std::clamp(delay_ms, 250u, 60000u);
    ULARGE_INTEGER uli{};
    uli.QuadPart = static_cast<ULONGLONG>(-static_cast<LONGLONG>(clamped_ms) * 10000LL);
    FILETIME due{};
    due.dwLowDateTime = uli.LowPart;
    due.dwHighDateTime = uli.HighPart;
    ::SetThreadpoolTimer(schedule_timer_, &due, 0, 100);
}

void NotificationCenterWindow::StopScheduleTimer() noexcept {
    if (schedule_timer_ != nullptr) {
        ::SetThreadpoolTimer(schedule_timer_, nullptr, 0, 0);
        ::WaitForThreadpoolTimerCallbacks(schedule_timer_, TRUE);
    }
}

void CALLBACK NotificationCenterWindow::OnScheduleTimerCallback(
    PTP_CALLBACK_INSTANCE /*instance*/,
    PVOID context,
    PTP_TIMER /*timer*/) noexcept {
    auto* self = static_cast<NotificationCenterWindow*>(context);
    if (self == nullptr) {
        return;
    }
    auto token = self->alive_token_;
    if (!token || !token->load(std::memory_order_acquire) || self->ctx_.eventBus == nullptr) {
        return;
    }
    self->ctx_.eventBus->PostCallbackToMainThread([self, token]() {
        if (!token || !token->load(std::memory_order_acquire)) {
            return;
        }
        self->ReevaluateDoNotDisturbSchedule();
    });
}

void NotificationCenterWindow::EvaluateDoNotDisturbRules(bool force_publish) {
    uint32_t next_timer_ms = 0;

    // 1. Scheduled quiet hours
    bool eff_schedule = false;
    if (dnd_schedule_enabled_ && dnd_schedule_start_hour_ != dnd_schedule_end_hour_) {
        SYSTEMTIME st{};
        ::GetLocalTime(&st);
        const bool in_window = IsHourInDndWindow(
            static_cast<int32_t>(st.wHour), dnd_schedule_start_hour_, dnd_schedule_end_hour_);
        const int64_t period_key = ComputeDndSchedulePeriodKey(
            st, dnd_schedule_start_hour_, dnd_schedule_end_hour_, in_window);
        next_timer_ms = MsUntilNextDndBoundary(
            st, dnd_schedule_start_hour_, dnd_schedule_end_hour_, in_window);

        if (last_schedule_period_key_.has_value() && *last_schedule_period_key_ != period_key) {
            schedule_manual_override_.reset();
        }
        last_schedule_period_key_ = period_key;
        eff_schedule = schedule_manual_override_.value_or(in_window);
    } else {
        last_schedule_period_key_.reset();
        schedule_manual_override_.reset();
    }

    // 2. Duplicating display (projection)
    const bool dup_active = dnd_when_duplicating_ && duplicating_display_active_;
    if (!dup_active) {
        duplicating_suppressed_ = false;
    }

    // 3. Fullscreen app (including fullscreen / borderless-fullscreen games)
    const bool fs_active = dnd_when_fullscreen_ && HasFullscreenMonitor();
    if (!fs_active) {
        fullscreen_suppressed_ = false;
    }

    // 4. First hour after Windows feature update
    uint32_t post_update_remaining_ms = 0;
    if (dnd_after_feature_update_) {
        post_update_remaining_ms = ComputePostFeatureUpdateRemainingMs();
    }
    post_feature_update_active_ = (post_update_remaining_ms > 0);
    if (!post_feature_update_active_) {
        post_update_suppressed_ = false;
    }
    if (post_update_remaining_ms > 0) {
        const uint32_t clamped = std::clamp(post_update_remaining_ms + 100u, 250u, 60000u);
        next_timer_ms = (next_timer_ms == 0) ? clamped : (std::min)(next_timer_ms, clamped);
    }

    if (next_timer_ms > 0) {
        UpdateScheduleTimer(next_timer_ms);
    } else if (schedule_timer_ != nullptr) {
        ::SetThreadpoolTimer(schedule_timer_, nullptr, 0, 0);
    }

    const bool eff_dup = dup_active && !duplicating_suppressed_;
    const bool eff_fs = fs_active && !fullscreen_suppressed_;
    const bool eff_post_update = post_feature_update_active_ && !post_update_suppressed_;

    const bool next_dnd = manual_do_not_disturb_ || eff_schedule || eff_dup || eff_fs || eff_post_update;

    const bool changed = (next_dnd != do_not_disturb_);
    do_not_disturb_ = next_dnd;
    PublishStateIfChanged(force_publish);

    if (changed && dnd_state_changed_cb_) {
        dnd_state_changed_cb_(do_not_disturb_);
    }
    if (changed && is_visible_) {
        RenderFrame();
    }
}

void NotificationCenterWindow::ReevaluateDoNotDisturbSchedule() {
    EvaluateDoNotDisturbRules(false);
}

void NotificationCenterWindow::SetDoNotDisturb(bool enabled) {
    if (enabled == do_not_disturb_) {
        return;
    }

    const bool has_valid_schedule =
        dnd_schedule_enabled_ && dnd_schedule_start_hour_ != dnd_schedule_end_hour_;
    if (enabled) {
        duplicating_suppressed_ = false;
        fullscreen_suppressed_ = false;
        post_update_suppressed_ = false;

        if (!has_valid_schedule) {
            manual_do_not_disturb_ = true;
            if (ctx_.configCenter != nullptr) {
                AppConfig cfg = ctx_.configCenter->GetConfig();
                if (!cfg.flyouts.notification_do_not_disturb) {
                    cfg.flyouts.notification_do_not_disturb = true;
                    (void)ctx_.configCenter->SaveConfig(cfg, true);
                }
            }
        } else {
            SYSTEMTIME st{};
            ::GetLocalTime(&st);
            const bool in_window = IsHourInDndWindow(
                static_cast<int32_t>(st.wHour), dnd_schedule_start_hour_, dnd_schedule_end_hour_);
            last_schedule_period_key_ = ComputeDndSchedulePeriodKey(
                st, dnd_schedule_start_hour_, dnd_schedule_end_hour_, in_window);
            schedule_manual_override_ = true;
        }
    } else {
        if (has_valid_schedule) {
            SYSTEMTIME st{};
            ::GetLocalTime(&st);
            const bool in_window = IsHourInDndWindow(
                static_cast<int32_t>(st.wHour), dnd_schedule_start_hour_, dnd_schedule_end_hour_);
            last_schedule_period_key_ = ComputeDndSchedulePeriodKey(
                st, dnd_schedule_start_hour_, dnd_schedule_end_hour_, in_window);
            if (in_window) {
                schedule_manual_override_ = false;
            } else {
                schedule_manual_override_.reset();
            }
        } else {
            schedule_manual_override_.reset();
        }
        if (dnd_when_duplicating_ && duplicating_display_active_) {
            duplicating_suppressed_ = true;
        }
        if (dnd_when_fullscreen_ && HasFullscreenMonitor()) {
            fullscreen_suppressed_ = true;
        }
        if (dnd_after_feature_update_ && post_feature_update_active_) {
            post_update_suppressed_ = true;
        }
        if (manual_do_not_disturb_) {
            manual_do_not_disturb_ = false;
            if (ctx_.configCenter != nullptr) {
                AppConfig cfg = ctx_.configCenter->GetConfig();
                if (cfg.flyouts.notification_do_not_disturb) {
                    cfg.flyouts.notification_do_not_disturb = false;
                    (void)ctx_.configCenter->SaveConfig(cfg, true);
                }
            }
        }
    }

    EvaluateDoNotDisturbRules(false);
}

void NotificationCenterWindow::SetDoNotDisturbScheduleEnabled(bool enabled) {
    if (ctx_.configCenter == nullptr) {
        return;
    }
    AppConfig cfg = ctx_.configCenter->GetConfig();
    const bool keep_manual_on =
        (!enabled && (manual_do_not_disturb_ || schedule_manual_override_.value_or(false)));
    last_schedule_period_key_.reset();
    schedule_manual_override_.reset();

    cfg.flyouts.notification_dnd_schedule_enabled = enabled;
    cfg.flyouts.notification_do_not_disturb = keep_manual_on;
    manual_do_not_disturb_ = keep_manual_on;
    dnd_schedule_enabled_ = enabled;
    (void)ctx_.configCenter->SaveConfig(cfg, true);
    EvaluateDoNotDisturbRules(false);
}

void NotificationCenterWindow::RecordNotification(const ShowNotificationToastEvent& event) {
    if (event.title.empty() && event.body.empty()) {
        return;
    }

    const uint64_t created_ft = (event.createdFileTime != 0)
        ? event.createdFileTime
        : GetCurrentUtcFileTime();

    // Deduplicate existing WinRT toast by ID (move updated copy to top)
    if (event.source == NotificationToastSource::WinRtToast && event.winrtId != 0) {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->data.source == NotificationToastSource::WinRtToast &&
                it->data.winrtId == event.winrtId) {
                it->icon_bitmap.Reset();
                items_.erase(it);
                break;
            }
        }
    }

    HistoryItem item{};
    item.history_id = next_history_id_++;
    item.data = event;
    item.created_filetime = created_ft;
    item.is_unread = !(is_visible_ && !hidden_for_insufficient_space_);
    item.height_dip = MeasureItemHeightDip(item.data);

    // Always newest at top -> oldest at bottom
    items_.push_front(std::move(item));

    while (items_.size() > kMaxHistoryItems) {
        auto& oldest = items_.back();
        if (oldest.data.source == NotificationToastSource::WinRtToast &&
            oldest.data.winrtId != 0 &&
            ctx_.notificationService != nullptr) {
            ctx_.notificationService->RemoveNotificationAsync(oldest.data.winrtId);
        }
        oldest.icon_bitmap.Reset();
        items_.pop_back();
    }

    RecalculateContentMetrics();
    PublishStateIfChanged();

    if (is_visible_) {
        scroll_offset_dip_ = 0.0f;
        smooth_scroll_.Cancel(&anim_host_, 0.0f);
        ApplyDockedGeometry();
        RenderFrame();
    }
}

void NotificationCenterWindow::RemoveByWinRtId(uint32_t winrt_id) {
    if (winrt_id == 0) {
        return;
    }
    bool removed = false;
    for (auto it = items_.begin(); it != items_.end();) {
        if (it->data.source == NotificationToastSource::WinRtToast &&
            it->data.winrtId == winrt_id) {
            it->icon_bitmap.Reset();
            it = items_.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (!removed) {
        return;
    }
    DismissTooltip();
    hovered_item_index_ = -1;
    pressed_item_index_ = -1;
    RecalculateContentMetrics();
    ClampScrollOffset();
    PublishStateIfChanged();
    if (is_visible_) {
        ApplyDockedGeometry();
        RenderFrame();
    }
}

void NotificationCenterWindow::RemoveByToastEvent(const ShowNotificationToastEvent& event) {
    if (event.source == NotificationToastSource::WinRtToast && event.winrtId != 0) {
        RemoveByWinRtId(event.winrtId);
        return;
    }
    bool removed = false;
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->data.source == event.source &&
            it->data.title == event.title &&
            it->data.body == event.body &&
            (event.source != NotificationToastSource::TrayBalloon ||
             (it->data.trayOwnerHwnd == event.trayOwnerHwnd && it->data.trayUid == event.trayUid))) {
            it->icon_bitmap.Reset();
            items_.erase(it);
            removed = true;
            break;
        }
    }
    if (!removed) {
        return;
    }
    DismissTooltip();
    hovered_item_index_ = -1;
    pressed_item_index_ = -1;
    RecalculateContentMetrics();
    ClampScrollOffset();
    PublishStateIfChanged();
    if (is_visible_) {
        ApplyDockedGeometry();
        RenderFrame();
    }
}

void NotificationCenterWindow::RemoveAllFromApp(
    std::wstring_view app_id,
    std::wstring_view app_name) {
    bool removed = false;
    for (auto it = items_.begin(); it != items_.end();) {
        if (it->data.source != NotificationToastSource::InternalAction &&
            SameAppIdentity(it->data.appId, it->data.appName, app_id, app_name)) {
            if (it->data.source == NotificationToastSource::WinRtToast &&
                it->data.winrtId != 0 &&
                ctx_.notificationService != nullptr) {
                ctx_.notificationService->RemoveNotificationAsync(it->data.winrtId);
            }
            it->icon_bitmap.Reset();
            it = items_.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (!removed) {
        return;
    }
    DismissTooltip();
    hovered_item_index_ = -1;
    pressed_item_index_ = -1;
    RecalculateContentMetrics();
    ClampScrollOffset();
    PublishStateIfChanged();
    if (is_visible_) {
        ApplyDockedGeometry();
        RenderFrame();
    }
}

void NotificationCenterWindow::ClearAll() {
    if (items_.empty()) {
        return;
    }
    for (auto& item : items_) {
        if (item.data.source == NotificationToastSource::WinRtToast &&
            item.data.winrtId != 0 &&
            ctx_.notificationService != nullptr) {
            ctx_.notificationService->RemoveNotificationAsync(item.data.winrtId);
        }
        item.icon_bitmap.Reset();
    }
    items_.clear();
    scroll_offset_dip_ = 0.0f;
    smooth_scroll_.Cancel(&anim_host_, 0.0f);
    scrollbar_.Reset();
    DismissTooltip();
    hovered_zone_ = HitZone::None;
    hovered_item_index_ = -1;
    pressed_zone_ = HitZone::None;
    pressed_item_index_ = -1;
    RecalculateContentMetrics();
    PublishStateIfChanged();
    if (is_visible_) {
        ApplyDockedGeometry();
        RenderFrame();
    }
}

bool NotificationCenterWindow::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kNotificationCenterWindowClassName;
        params.window_name = L"LiteShell Notification Center";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
        params.bounds = RectI::FromXYWH(
            0,
            0,
            DipToPhysical(kPanelWidthDip, kDefaultSystemDpi),
            DipToPhysical(kEmptyHeightDip, kDefaultSystemDpi));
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

    if (!anim_owner_) {
        anim_owner_ = std::make_shared<ui::Widget>();
        anim_host_.SetInternalTooltipEnabled(false);
        anim_host_.SetRootWidget(anim_owner_);
        smooth_scroll_.SetOnSettledCallback([this]() {
            if (is_visible_ && IsValid()) {
                UpdateHoverFromCursor();
            }
        });
    }
    anim_host_.BindWindowAndSurface(GetHwnd(), nullptr, ctx_.renderEngine, ctx_.brushFontCache);
    anim_host_.SetDpi((surface_.GetDpi() > 0) ? surface_.GetDpi() : active_dpi_);

    return true;
}

void NotificationCenterWindow::ShowDockedAbove(
    const RectI& calendar_bounds_px,
    HMONITOR monitor,
    uint32_t dpi,
    HWND anchor_calendar_hwnd) {
    if (!EnsureWindowAndSurface()) {
        return;
    }

    active_monitor_ = monitor;
    active_dpi_ = (dpi > 0) ? dpi : GetDpiForMonitorSafe(monitor);
    anchor_calendar_hwnd_ = anchor_calendar_hwnd;
    anchor_calendar_bounds_px_ = calendar_bounds_px;

    scroll_offset_dip_ = 0.0f;
    smooth_scroll_.Cancel(&anim_host_, 0.0f);
    anim_host_.SetDpi(active_dpi_);
    scrollbar_.Reset();
    DismissTooltip();
    hovered_zone_ = HitZone::None;
    hovered_item_index_ = -1;
    pressed_zone_ = HitZone::None;
    pressed_item_index_ = -1;

    RecalculateContentMetrics();
    ApplyDockedGeometry();
    RefreshThemeAndMaterial();

    is_visible_ = true;
    if (!hidden_for_insufficient_space_) {
        MarkAllRead();
        PublishStateIfChanged();
        RenderFrame();
        Show(SW_SHOWNOACTIVATE);
        SyncDockedZOrder(/*include_show_flag=*/true);
    }
}

void NotificationCenterWindow::RepositionAbove(
    const RectI& calendar_bounds_px,
    HMONITOR monitor,
    uint32_t dpi) {
    anchor_calendar_bounds_px_ = calendar_bounds_px;
    if (monitor != nullptr) {
        active_monitor_ = monitor;
    }
    if (dpi > 0) {
        active_dpi_ = dpi;
    }
    if (!is_visible_ || !IsValid()) {
        return;
    }
    ApplyDockedGeometry();
    if (!hidden_for_insufficient_space_) {
        RenderFrame();
    }
}

void NotificationCenterWindow::HidePanel() noexcept {
    tooltip_suppressed_zone_ = HitZone::None;
    tooltip_suppressed_item_index_ = -1;
    DismissTooltip();
    hidden_for_insufficient_space_ = false;
    if (!is_visible_) {
        return;
    }
    is_visible_ = false;
    tracking_mouse_leave_ = false;
    hovered_zone_ = HitZone::None;
    hovered_item_index_ = -1;
    pressed_zone_ = HitZone::None;
    pressed_item_index_ = -1;
    smooth_scroll_.Cancel(&anim_host_, scroll_offset_dip_);
    anim_host_.SuspendAnimationTimer();
    scrollbar_.Reset();
    for (auto& item : items_) {
        item.icon_bitmap.Reset();
    }
    if (IsValid()) {
        if (::GetCapture() == GetHwnd()) {
            ::ReleaseCapture();
        }
        Hide();
    }
    surface_.SuspendSurfaceResources();
}

bool NotificationCenterWindow::ContainsScreenPoint(PointI pt) const noexcept {
    return is_visible_ && !hidden_for_insufficient_space_ && IsValid() && GetWindowBounds().Contains(pt);
}

void NotificationCenterWindow::RefreshThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }
    if (ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Flyout,
            /*apply_rounded_corners=*/true,
            /*extend_glass_frame=*/false);
    }
    if (is_visible_ && surface_.IsValid()) {
        RenderFrame();
    }
}

void NotificationCenterWindow::OnDeviceLostRecovered() {
    for (auto& item : items_) {
        item.icon_bitmap.Reset();
    }
    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        if (is_visible_) {
            RenderFrame();
        }
    }
}

void NotificationCenterWindow::TrimResources() {
    if (!is_visible_) {
        for (auto& item : items_) {
            item.icon_bitmap.Reset();
        }
        surface_.SuspendSurfaceResources();
    }
}

float NotificationCenterWindow::MeasureItemHeightDip(
    const ShowNotificationToastEvent& ev) const noexcept {
    if (ctx_.brushFontCache == nullptr) {
        return kCardMinHeightDip;
    }
    auto* brushes = ctx_.brushFontCache;
    const float card_w = kPanelWidthDip - kOuterPadXDip * 2.0f;
    const float text_w = card_w - kCardPadXDip * 2.0f;

    float h = kCardPadTopDip + kMetaRowHeightDip;
    if (!ev.title.empty() || !ev.body.empty()) {
        h += 4.0f;
    }

    if (!ev.title.empty()) {
        if (IDWriteTextFormat* title_fmt = GetCardTitleFormat(brushes)) {
            if (auto layout = brushes->GetOrCreateTextLayout(ev.title, title_fmt, text_w, 22.0f, true)) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    h += std::clamp(std::ceil(m.height), 18.0f, 22.0f);
                } else {
                    h += 20.0f;
                }
            } else {
                h += 20.0f;
            }
        } else {
            h += 20.0f;
        }
        if (!ev.body.empty()) {
            h += 2.0f;
        }
    }

    if (!ev.body.empty()) {
        if (IDWriteTextFormat* body_fmt = GetCardBodyFormat(brushes)) {
            if (auto layout = brushes->GetOrCreateTextLayout(ev.body, body_fmt, text_w, 36.0f, true)) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    h += std::clamp(std::ceil(m.height), 16.0f, 36.0f);
                } else {
                    h += 18.0f;
                }
            } else {
                h += 18.0f;
            }
        } else {
            h += 18.0f;
        }
    }

    h += kCardPadBottomDip;
    return std::clamp(std::ceil(h), kCardMinHeightDip, kCardMaxHeightDip);
}

void NotificationCenterWindow::RecalculateContentMetrics() {
    float y = kListPadTopDip;
    for (size_t i = 0; i < items_.size(); ++i) {
        items_[i].height_dip = MeasureItemHeightDip(items_[i].data);
        items_[i].y_content_dip = y;
        y += items_[i].height_dip;
        if (i + 1 < items_.size()) {
            y += kCardGapDip;
        }
    }
    if (!items_.empty()) {
        y += kListPadBottomDip;
        total_content_height_dip_ = y;
    } else {
        total_content_height_dip_ = 0.0f;
    }
}

RectI NotificationCenterWindow::ComputeDockedBounds(
    const RectI& calendar_bounds_px,
    HMONITOR monitor,
    uint32_t dpi,
    float& out_viewport_h_dip) const noexcept {
    const uint32_t eff_dpi = (dpi > 0) ? dpi : kDefaultSystemDpi;

    RectI mon_rect{};
    if (ctx_.workAreaMgr != nullptr && monitor != nullptr) {
        if (const MonitorInfo* info = ctx_.workAreaMgr->FindMonitor(monitor)) {
            mon_rect = info->monitor_rect;
        }
    }
    if (mon_rect.IsEmpty() && monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(monitor, &mi) != FALSE) {
            mon_rect = FromWin32Rect(mi.rcMonitor);
        }
    }
    if (mon_rect.IsEmpty()) {
        mon_rect = RectI{0, 0, 1920, 1080};
    }

    const int32_t gap_px = DipToPhysical(kCalendarGapDip, eff_dpi);
    const int32_t top_margin_px = DipToPhysical(kScreenTopMarginDip, eff_dpi);
    const int32_t bottom_px = calendar_bounds_px.top - gap_px;
    const int32_t min_top_px = mon_rect.top + top_margin_px;
    const int32_t avail_h_px = (std::max)(0, bottom_px - min_top_px);

    const float scale = static_cast<float>(eff_dpi) / 96.0f;
    const float inv_scale = (scale > 0.0f) ? (1.0f / scale) : 1.0f;
    const float avail_h_dip = static_cast<float>(avail_h_px) * inv_scale;

    if (avail_h_dip < kTopActionHeightDip) {
        out_viewport_h_dip = 0.0f;
        return {};
    }

    float desired_h_dip = kEmptyHeightDip;
    if (!items_.empty()) {
        const float max_h_dip = (std::min)(kMaxPanelHeightDip, avail_h_dip);
        const float min_h_dip = (std::min)(kEmptyHeightDip, max_h_dip);
        desired_h_dip = std::clamp(
            kTopActionHeightDip + total_content_height_dip_,
            min_h_dip,
            max_h_dip);
    } else {
        desired_h_dip = (std::min)(kEmptyHeightDip, avail_h_dip);
    }

    const int32_t width_px = (calendar_bounds_px.Width() > 0)
        ? calendar_bounds_px.Width()
        : DipToPhysical(kPanelWidthDip, eff_dpi);
    const int32_t height_px = (std::min)(DipToPhysical(desired_h_dip, eff_dpi), avail_h_px);
    const int32_t top_px = (std::max)(min_top_px, bottom_px - height_px);
    const int32_t actual_h_px = bottom_px - top_px;
    if (actual_h_px <= 0) {
        out_viewport_h_dip = 0.0f;
        return {};
    }

    const float actual_h_dip = static_cast<float>(actual_h_px) * inv_scale;
    out_viewport_h_dip = (std::max)(0.0f, actual_h_dip - kTopActionHeightDip);

    const int32_t left_px = calendar_bounds_px.left;
    return RectI{left_px, top_px, left_px + width_px, bottom_px};
}

void NotificationCenterWindow::ApplyDockedGeometry() {
    if (!IsValid() || anchor_calendar_bounds_px_.IsEmpty()) {
        return;
    }

    float new_viewport_h = 0.0f;
    const RectI bounds = ComputeDockedBounds(
        anchor_calendar_bounds_px_,
        active_monitor_,
        active_dpi_,
        new_viewport_h);
    viewport_height_dip_ = new_viewport_h;
    ClampScrollOffset();

    if (bounds.IsEmpty()) {
        hidden_for_insufficient_space_ = true;
        DismissTooltip();
        smooth_scroll_.Cancel(&anim_host_, scroll_offset_dip_);
        anim_host_.SuspendAnimationTimer();
        if (::IsWindowVisible(GetHwnd()) != FALSE) {
            Hide();
        }
        return;
    }

    const bool was_hidden_for_space = hidden_for_insufficient_space_;
    hidden_for_insufficient_space_ = false;

    {
        struct ScopedRepositionGuard {
            bool& flag;
            explicit ScopedRepositionGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedRepositionGuard() noexcept { flag = false; }
        } reposition_guard(is_repositioning_);

        SetBounds(bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        if (GetWindowBounds() != bounds) {
            SetBounds(bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        }
    }
    if (is_visible_) {
        SyncDockedZOrder(/*include_show_flag=*/was_hidden_for_space);
    }

    if (surface_.IsValid() &&
        (surface_.GetSizePx() != bounds.Size() || surface_.GetDpi() != active_dpi_)) {
        surface_.Resize(bounds.Width(), bounds.Height(), active_dpi_);
    }

    if (is_visible_ && was_hidden_for_space) {
        MarkAllRead();
        PublishStateIfChanged();
        RenderFrame();
        Show(SW_SHOWNOACTIVATE);
        SyncDockedZOrder(/*include_show_flag=*/true);
    }
}

void NotificationCenterWindow::SyncDockedZOrder(bool include_show_flag) noexcept {
    if (!IsValid()) {
        return;
    }
    const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       (include_show_flag ? SWP_SHOWWINDOW : 0u);
    if (anchor_calendar_hwnd_ != nullptr &&
        anchor_calendar_hwnd_ != GetHwnd() &&
        ::IsWindow(anchor_calendar_hwnd_) != FALSE &&
        ::IsWindowVisible(anchor_calendar_hwnd_) != FALSE) {
        SetZOrder(anchor_calendar_hwnd_, flags);
    } else {
        SetZOrder(HWND_TOPMOST, flags);
    }
}

void NotificationCenterWindow::ClampScrollOffset() noexcept {
    const float max_scroll = (std::max)(0.0f, total_content_height_dip_ - viewport_height_dip_);
    scroll_offset_dip_ = std::clamp(scroll_offset_dip_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(&anim_host_, scroll_offset_dip_, max_scroll);
}

void NotificationCenterWindow::UpdateHoverFromCursor() {
    if (!IsValid()) {
        return;
    }
    POINT pt{};
    if (::GetCursorPos(&pt) != FALSE && ::ScreenToClient(GetHwnd(), &pt) != FALSE) {
        RECT client_rc{};
        if (::GetClientRect(GetHwnd(), &client_rc) != FALSE && ::PtInRect(&client_rc, pt) != FALSE) {
            UpdateHoverFromDip(ClientPxToDip(PointI{pt.x, pt.y}));
        }
    }
}

RectF NotificationCenterWindow::GetScrollbarTrackRect(
    float panel_w_dip,
    float panel_h_dip) const noexcept {
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        panel_w_dip,
        kTopActionHeightDip + 4.0f,
        panel_h_dip - 6.0f,
        ui::ScrollbarStyle::kHitTrackWidthDip);
}

PointF NotificationCenterWindow::ClientPxToDip(PointI client_px) const noexcept {
    const uint32_t dpi = (surface_.GetDpi() > 0) ? surface_.GetDpi() : active_dpi_;
    const float scale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
    return PointF{
        static_cast<float>(client_px.x) / scale,
        static_cast<float>(client_px.y) / scale};
}

std::wstring NotificationCenterWindow::FormatRelativeTime(uint64_t created_ft) const {
    if (created_ft == 0) {
        return std::wstring(Tr(StringId::NotificationCenterJustNow));
    }
    const uint64_t now_ft = GetCurrentUtcFileTime();
    if (now_ft <= created_ft) {
        return std::wstring(Tr(StringId::NotificationCenterJustNow));
    }
    const uint64_t diff_sec = (now_ft - created_ft) / 10000000ULL;
    if (diff_sec < 60) {
        return std::wstring(Tr(StringId::NotificationCenterJustNow));
    }
    if (diff_sec < 3600) {
        const uint64_t mins = diff_sec / 60;
        try {
            return std::vformat(Tr(StringId::NotificationCenterMinutesAgoFmt), std::make_wformat_args(mins));
        } catch (...) {
            return std::to_wstring(mins) + L"m";
        }
    }
    if (diff_sec < 86400) {
        const uint64_t hrs = diff_sec / 3600;
        try {
            return std::vformat(Tr(StringId::NotificationCenterHoursAgoFmt), std::make_wformat_args(hrs));
        } catch (...) {
            return std::to_wstring(hrs) + L"h";
        }
    }

    FILETIME utc_ft{};
    utc_ft.dwLowDateTime = static_cast<DWORD>(created_ft & 0xFFFFFFFFULL);
    utc_ft.dwHighDateTime = static_cast<DWORD>((created_ft >> 32) & 0xFFFFFFFFULL);
    FILETIME local_ft{};
    SYSTEMTIME st{};
    if (::FileTimeToLocalFileTime(&utc_ft, &local_ft) && ::FileTimeToSystemTime(&local_ft, &st)) {
        return std::format(L"{:02d}:{:02d}", st.wHour, st.wMinute);
    }
    return {};
}

ID2D1Bitmap1* NotificationCenterWindow::EnsureItemIconBitmap(HistoryItem& item) {
    if (item.icon_bitmap) {
        return item.icon_bitmap.Get();
    }
    if (ctx_.renderEngine == nullptr || !item.data.iconBgra ||
        item.data.iconWidth <= 0 || item.data.iconHeight <= 0) {
        return nullptr;
    }
    const size_t expected =
        static_cast<size_t>(item.data.iconWidth) * static_cast<size_t>(item.data.iconHeight) * 4u;
    if (item.data.iconBgra->size() < expected) {
        return nullptr;
    }
    auto res = ctx_.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(item.data.iconWidth),
        static_cast<uint32_t>(item.data.iconHeight),
        static_cast<uint32_t>(item.data.iconWidth) * 4u,
        item.data.iconBgra->data());
    if (res.IsOk() && res.Value()) {
        item.icon_bitmap = std::move(res.Value());
        return item.icon_bitmap.Get();
    }
    return nullptr;
}

void NotificationCenterWindow::ToggleDoNotDisturb() {
    SetDoNotDisturb(!do_not_disturb_);
    DismissTooltip();
    tooltip_suppressed_zone_ = HitZone::DndButton;
    tooltip_suppressed_item_index_ = -1;
}

void NotificationCenterWindow::ActivateItem(size_t index) {
    if (index >= items_.size()) {
        return;
    }
    ShowNotificationToastEvent data = items_[index].data;

    // Remove from store + WPN first so it won't linger after activation
    if (data.source == NotificationToastSource::WinRtToast &&
        data.winrtId != 0 &&
        ctx_.notificationService != nullptr) {
        ctx_.notificationService->RemoveNotificationAsync(data.winrtId);
    }
    items_[index].icon_bitmap.Reset();
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));

    DismissTooltip();
    hovered_zone_ = HitZone::None;
    hovered_item_index_ = -1;
    pressed_zone_ = HitZone::None;
    pressed_item_index_ = -1;
    RecalculateContentMetrics();
    ClampScrollOffset();
    PublishStateIfChanged();

    // Close Notification Center + Calendar before activating target app
    if (request_close_all_cb_) {
        request_close_all_cb_();
    } else {
        HidePanel();
    }

    if (data.source == NotificationToastSource::WinRtToast) {
        os::ToastActivationRequest req{};
        req.app_id = std::move(data.appId);
        req.app_name = std::move(data.appName);
        req.launch_args = std::move(data.launchArgs);
        req.activation_type = std::move(data.activationType);
        (void)::AllowSetForegroundWindow(ASFW_ANY);
        os::NotificationListenerService::ActivateToastAsync(std::move(req));
    } else if (data.source == NotificationToastSource::InternalAction &&
               data.activationType == L"liteshell:open-settings-updates") {
        if (ctx_.eventBus != nullptr) {
            events::RequestToggleFlyoutEvent open_ev{};
            open_ev.target = events::FlyoutKind::SettingsDialog;
            open_ev.mode = events::FlyoutToggleMode::OpenOnly;
            open_ev.settingsTab = events::SettingsTargetTab::LiteShell;
            open_ev.scrollToBottom = true;
            ctx_.eventBus->Publish(open_ev);
        }
    } else if (data.source == NotificationToastSource::TrayBalloon) {
        (void)::AllowSetForegroundWindow(ASFW_ANY);
        os::TrayProtocolParser::DispatchBalloonEvent(
            data.trayOwnerHwnd,
            data.trayUid,
            data.trayCallbackMsg,
            data.trayVersion,
            NIN_BALLOONUSERCLICK);
        if (data.trayOwnerHwnd != nullptr && ::IsWindow(data.trayOwnerHwnd) != FALSE) {
            const HWND root = ::GetAncestor(data.trayOwnerHwnd, GA_ROOTOWNER);
            const HWND target = (root != nullptr && ::IsWindowVisible(root) != FALSE)
                ? root
                : data.trayOwnerHwnd;
            if (::IsWindowVisible(target) != FALSE) {
                if (::IsIconic(target) != FALSE) {
                    ::ShowWindow(target, SW_RESTORE);
                }
                ::SetForegroundWindow(target);
            }
        }
    }
}

void NotificationCenterWindow::DismissItem(size_t index) {
    if (index >= items_.size()) {
        return;
    }
    if (items_[index].data.source == NotificationToastSource::WinRtToast &&
        items_[index].data.winrtId != 0 &&
        ctx_.notificationService != nullptr) {
        ctx_.notificationService->RemoveNotificationAsync(items_[index].data.winrtId);
    }
    items_[index].icon_bitmap.Reset();
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));

    DismissTooltip();
    hovered_zone_ = HitZone::None;
    hovered_item_index_ = -1;
    pressed_zone_ = HitZone::None;
    pressed_item_index_ = -1;
    RecalculateContentMetrics();
    ClampScrollOffset();
    PublishStateIfChanged();
    if (is_visible_) {
        ApplyDockedGeometry();
        RenderFrame();
    }
}

void NotificationCenterWindow::MuteAppFromItem(size_t index) {
    if (index >= items_.size()) {
        return;
    }
    const auto& data = items_[index].data;
    if (data.source == NotificationToastSource::InternalAction &&
        data.activationType == L"liteshell:open-settings-updates") {
        const std::wstring ver_w = data.launchArgs;
        bool saved = false;
        if (ctx_.configCenter != nullptr && !ver_w.empty()) {
            AppConfig cfg = ctx_.configCenter->GetConfig();
            cfg.general.ignored_update_version = FileSystemUtils::WideToUtf8(ver_w);
            saved = ctx_.configCenter->SaveConfig(cfg, true);
        }
        DismissItem(index);
        if (saved && ctx_.eventBus != nullptr && !ver_w.empty()) {
            events::ShowMiniOsdEvent osd{};
            osd.kind = events::MiniOsdKind::ToastSuccess;
            osd.messageText = I18n::IsEnglish()
                ? (L"Ignored version v" + ver_w)
                : (L"已忽略版本 v" + ver_w);
            osd.durationMs = 2400;
            ctx_.eventBus->Publish(osd);
        }
        return;
    }

    const std::wstring app_id = !data.appId.empty() ? data.appId : data.appName;
    const std::wstring app_label = !data.appName.empty() ? data.appName : app_id;

    if (!app_id.empty() && ctx_.configCenter != nullptr) {
        const std::wstring app_id_low = ToLowerWideLocal(app_id);
        AppConfig cfg = ctx_.configCenter->GetConfig();
        const std::string utf8_id = FileSystemUtils::WideToUtf8(app_id);
        bool exists = false;
        for (const auto& s : cfg.flyouts.notification_muted_apps) {
            if (ToLowerWideLocal(FileSystemUtils::Utf8ToWide(s)) == app_id_low) {
                exists = true;
                break;
            }
        }
        if (!exists && !utf8_id.empty()) {
            cfg.flyouts.notification_muted_apps.push_back(utf8_id);
            (void)ctx_.configCenter->SaveConfig(cfg, true);
        }
    }

    RemoveAllFromApp(app_id, app_label);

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

void NotificationCenterWindow::RenderFrame() {
    if (hidden_for_insufficient_space_ || !surface_.IsValid() || ctx_.brushFontCache == nullptr) {
        return;
    }

    auto* brushes = ctx_.brushFontCache;
    const SizeF size_dip = surface_.GetSizeDip();
    if (size_dip.width <= 1.0f || size_dip.height <= 1.0f) {
        return;
    }

    surface_.Invalidate();
    if (!surface_.BeginDraw()) {
        return;
    }

    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // 1. Flyout backdrop tint & subtle elevated header strip (matches CalendarFlyoutWindow)
    ColorRgba surface_bg = brushes->GetBrushColor(ThemeBrushRole::BgElevated);
    bool is_dark_theme = true;
    if (ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        is_dark_theme = theme.is_dark_mode;
        surface_bg = ThemeManager::ResolveWindowSurfaceTint(
            theme, core::ShellSurfaceKind::Flyout, backdrop_active_, false);
    }
    const D2D1_ROUNDED_RECT panel_rr = D2D1::RoundedRect(
        D2D1::RectF(0.0f, 0.0f, size_dip.width, size_dip.height),
        corner_radius_dip_,
        corner_radius_dip_);
    if (auto* bg_br = brushes->GetOrCreateSolidBrush(surface_bg)) {
        dc->FillRoundedRectangle(panel_rr, bg_br);
    }

    const ColorRgba hover_fill = brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
    const ColorRgba press_fill = brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
    const ColorRgba accent_subtle = brushes->GetBrushColor(ThemeBrushRole::AccentSubtle);
    ID2D1SolidColorBrush* primary_br = brushes->GetBrush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* secondary_br = brushes->GetBrush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* border_br = brushes->GetBrush(ThemeBrushRole::BorderSubtle);

    ColorRgba subtle_text_col = brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
    subtle_text_col.a *= 0.80f;
    ID2D1SolidColorBrush* subtle_text_br = brushes->GetOrCreateSolidBrush(subtle_text_col);

    // 2. Headerless Top-Right Controls (no title bar, no header tint, no divider)
    //    Top-right corner: Frameless DND bell-zz toggle (hollow U+F285 when off, filled accent U+F2A8 when on)
    //    Left of bell (when items exist): "全部清除" ghost button
    const float btn_top = 7.0f;
    float right_cursor = size_dip.width - 10.0f;

    // 2A. Top-right corner: Frameless DND bell with zz (hollow U+F285 when DND off, filled U+F2A8 when DND on)
    {
        constexpr float kDndBtnW = 28.0f;
        dnd_btn_rect_ = RectF::FromXYWH(
            right_cursor - kDndBtnW,
            btn_top,
            kDndBtnW,
            kHeaderBtnHeightDip);
        right_cursor = dnd_btn_rect_.left - 4.0f;

        const bool dnd_hovered = (hovered_zone_ == HitZone::DndButton);
        const bool dnd_pressed = (pressed_zone_ == HitZone::DndButton);
        ID2D1SolidColorBrush* bell_br = do_not_disturb_
            ? brushes->GetBrush(ThemeBrushRole::AccentTextFill)
            : ((dnd_hovered || dnd_pressed) ? primary_br : secondary_br);
        if (bell_br != nullptr) {
            brushes->DrawIconGlyph(
                dc,
                do_not_disturb_ ? FluentIconGlyph::BellSnoozeFilled : FluentIconGlyph::BellSnoozeOutline,
                dnd_btn_rect_,
                bell_br,
                15.5f);
        }
    }

    // 2B. Left of DND: "Clear all" ghost button (only when items exist)
    clear_btn_rect_ = {};
    if (!items_.empty()) {
        const std::wstring clear_text(Tr(StringId::NotificationCenterClearAll));
        IDWriteTextFormat* clear_fmt = brushes->GetOrCreateTextFormat(
            L"",
            12.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);

        float clear_text_w = 48.0f;
        if (clear_fmt != nullptr) {
            if (auto layout = brushes->GetOrCreateTextLayout(
                    clear_text, clear_fmt, 140.0f, kHeaderBtnHeightDip, false)) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    clear_text_w = std::ceil(m.widthIncludingTrailingWhitespace);
                }
            }
        }
        const float clear_w = (std::max)(56.0f, clear_text_w + 16.0f);
        clear_btn_rect_ = RectF::FromXYWH(
            right_cursor - clear_w,
            btn_top,
            clear_w,
            kHeaderBtnHeightDip);

        const bool clear_hovered = (hovered_zone_ == HitZone::ClearAllButton);
        const bool clear_pressed = (pressed_zone_ == HitZone::ClearAllButton);
        if (clear_pressed || clear_hovered) {
            if (auto* fb = brushes->GetOrCreateSolidBrush(clear_pressed ? press_fill : hover_fill)) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            clear_btn_rect_.left,
                            clear_btn_rect_.top,
                            clear_btn_rect_.right,
                            clear_btn_rect_.bottom),
                        6.0f,
                        6.0f),
                    fb);
            }
        }
        if (clear_fmt != nullptr) {
            if (auto* tb = (clear_hovered || clear_pressed) ? primary_br : secondary_br) {
                if (auto layout = brushes->GetOrCreateTextLayout(
                        clear_text, clear_fmt, clear_w, kHeaderBtnHeightDip, true)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(clear_btn_rect_.left, clear_btn_rect_.top),
                        layout.Get(),
                        tb);
                }
            }
        }
    }

    // 3. Body: Full-card centered empty state OR clipped scrollable notification list
    if (items_.empty()) {
        const float empty_top = (size_dip.height >= 120.0f) ? 0.0f : kTopActionHeightDip;
        const float empty_h = size_dip.height - empty_top;
        if (subtle_text_br != nullptr && empty_h >= 18.0f) {
            const std::wstring empty_str(Tr(
                do_not_disturb_
                    ? StringId::NotificationCenterEmptyDnd
                    : StringId::NotificationCenterEmpty));
            IDWriteTextFormat* empty_fmt = brushes->GetOrCreateTextFormat(
                L"",
                12.5f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_CENTER,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            if (empty_fmt != nullptr) {
                if (auto layout = brushes->GetOrCreateTextLayout(
                        empty_str, empty_fmt, size_dip.width - 24.0f, empty_h, true)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(12.0f, empty_top),
                        layout.Get(),
                        subtle_text_br);
                }
            }
        }
    } else {
        const RectF list_clip = RectF::FromXYWH(
            0.0f,
            kTopActionHeightDip,
            size_dip.width,
            (std::max)(0.0f, size_dip.height - kTopActionHeightDip));
        core::PushPixelSnappedClip(dc, list_clip, surface_.GetScaleFactor());

        const ColorRgba card_base_bg = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
            : ColorRgba{1.0f, 1.0f, 1.0f, 0.62f};
        const ColorRgba card_hover_bg = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.095f}
            : ColorRgba{1.0f, 1.0f, 1.0f, 0.84f};
        const ColorRgba card_border_col = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.08f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.07f};

        IDWriteTextFormat* card_title_fmt = GetCardTitleFormat(brushes);
        IDWriteTextFormat* card_body_fmt = GetCardBodyFormat(brushes);

        const float card_w = size_dip.width - kOuterPadXDip * 2.0f;
        for (size_t i = 0; i < items_.size(); ++i) {
            HistoryItem& item = items_[i];
            const float card_y = kTopActionHeightDip + item.y_content_dip - scroll_offset_dip_;
            const float card_h = item.height_dip;
            item.card_rect = RectF::FromXYWH(kOuterPadXDip, card_y, card_w, card_h);

            const bool is_update_completed =
                (item.data.source == NotificationToastSource::InternalAction &&
                 item.data.activationType == L"liteshell:open-settings-updates" &&
                 item.data.launchArgs.empty());
            const float meta_top = card_y + kCardPadTopDip;
            const float close_x = item.card_rect.right - 8.0f - kActionBtnSizeDip;
            const float action_y = meta_top + (kMetaRowHeightDip - kActionBtnSizeDip) * 0.5f;
            const float mute_x = close_x - kActionBtnGapDip - kActionBtnSizeDip;
            item.close_btn_rect = RectF::FromXYWH(close_x, action_y, kActionBtnSizeDip, kActionBtnSizeDip);
            item.mute_btn_rect = is_update_completed
                ? RectF{}
                : RectF::FromXYWH(mute_x, action_y, kActionBtnSizeDip, kActionBtnSizeDip);

            if (card_y + card_h < list_clip.top || card_y > list_clip.bottom) {
                continue;
            }

            const bool is_card_hovered = (hovered_item_index_ == static_cast<int32_t>(i));
            const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
                D2D1::RectF(item.card_rect.left, item.card_rect.top, item.card_rect.right, item.card_rect.bottom),
                kCardRadiusDip,
                kCardRadiusDip);

            if (auto* cb = brushes->GetOrCreateSolidBrush(is_card_hovered ? card_hover_bg : card_base_bg)) {
                dc->FillRoundedRectangle(card_rr, cb);
            }
            if (auto* bb = brushes->GetOrCreateSolidBrush(card_border_col)) {
                dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            item.card_rect.left + 0.5f,
                            item.card_rect.top + 0.5f,
                            item.card_rect.right - 0.5f,
                            item.card_rect.bottom - 0.5f),
                        kCardRadiusDip,
                        kCardRadiusDip),
                    bb,
                    1.0f);
            }

            // Row 1: 18x18 app icon + app name + relative time / hover action buttons
            const uint32_t dpi = (GetDpi() >= 96) ? GetDpi() : 96;
            const float icon_x = item.card_rect.left + kCardPadXDip;
            const float icon_y = meta_top + (kMetaRowHeightDip - kIconBoxDip) * 0.5f;
            const RectF icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                RectF::FromXYWH(icon_x, icon_y, kIconBoxDip, kIconBoxDip), dpi);
            const D2D1_RECT_F icon_dest = D2D1::RectF(
                icon_snap.left, icon_snap.top, icon_snap.right, icon_snap.bottom);

            if (ID2D1Bitmap1* bmp = EnsureItemIconBitmap(item)) {
                const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
                const uint32_t dest_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(kIconBoxDip, dpi)));
                const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                dc->DrawBitmap(
                    bmp,
                    icon_dest,
                    1.0f,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                ColorRgba badge_bg = accent_subtle;
                ThemeBrushRole glyph_role = ThemeBrushRole::AccentTextFill;
                FluentIconGlyph glyph = FluentIconGlyph::Ringer;
                if (item.data.source == NotificationToastSource::TrayBalloon) {
                    const uint32_t icon_mask = item.data.infoFlags & NIIF_ICON_MASK;
                    if (icon_mask == NIIF_WARNING) {
                        glyph = FluentIconGlyph::Warning;
                        glyph_role = ThemeBrushRole::Warning;
                    } else if (icon_mask == NIIF_ERROR) {
                        glyph = FluentIconGlyph::ErrorBadge;
                        glyph_role = ThemeBrushRole::Danger;
                    }
                } else if (item.data.source == NotificationToastSource::InternalAction) {
                    glyph = is_update_completed ? FluentIconGlyph::CheckMark : FluentIconGlyph::Download;
                }
                if (auto* fb = brushes->GetOrCreateSolidBrush(badge_bg)) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(icon_dest, kIconBoxDip * 0.5f, kIconBoxDip * 0.5f),
                        fb);
                }
                if (auto* gb = brushes->GetBrush(glyph_role)) {
                    brushes->DrawIconGlyph(
                        dc,
                        glyph,
                        RectF::FromXYWH(icon_x, icon_y, kIconBoxDip, kIconBoxDip),
                        gb,
                        10.5f);
                }
            }

            // Action buttons (close always gently visible; mute shown on hover)
            auto draw_item_btn = [&](const RectF& rc, HitZone zone, FluentIconGlyph glyph, float rest_alpha) {
                const bool part_hovered = (is_card_hovered && hovered_zone_ == zone);
                const bool part_pressed = (pressed_item_index_ == static_cast<int32_t>(i) && pressed_zone_ == zone);
                if (part_pressed || part_hovered) {
                    if (auto* fb = brushes->GetOrCreateSolidBrush(part_pressed ? press_fill : hover_fill)) {
                        dc->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 5.0f, 5.0f),
                            fb);
                    }
                }
                ColorRgba ic = brushes->GetBrushColor(
                    part_hovered ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary);
                ic.a *= is_card_hovered ? 1.0f : rest_alpha;
                if (auto* ib = brushes->GetOrCreateSolidBrush(ic)) {
                    brushes->DrawIconGlyph(dc, glyph, rc, ib, 10.0f);
                }
            };

            draw_item_btn(item.close_btn_rect, HitZone::ItemCloseButton, FluentIconGlyph::Cancel, 0.42f);
            if (is_card_hovered && !is_update_completed) {
                draw_item_btn(item.mute_btn_rect, HitZone::ItemMuteButton, FluentIconGlyph::RingerSilent, 0.0f);
            }

            // Relative timestamp (right-aligned before close button when not hovered)
            const float meta_text_x = icon_x + kIconBoxDip + kIconRightGapDip;
            float meta_right_x = (is_card_hovered && !is_update_completed) ? (mute_x - 6.0f) : (close_x - 6.0f);
            if (!is_card_hovered && subtle_text_br != nullptr) {
                const std::wstring time_str = FormatRelativeTime(item.created_filetime);
                if (!time_str.empty()) {
                    if (auto tlayout = brushes->GetOrCreateTextLayout(
                            time_str, TextFormatRole::Caption, 76.0f, kMetaRowHeightDip, true)) {
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(tlayout->GetMetrics(&tm))) {
                            const float tw = std::ceil(tm.widthIncludingTrailingWhitespace);
                            const float tx = (std::max)(meta_text_x + 48.0f, close_x - 6.0f - tw);
                            dc->DrawTextLayout(
                                D2D1::Point2F(tx, meta_top),
                                tlayout.Get(),
                                subtle_text_br);
                            meta_right_x = tx - 8.0f;
                        }
                    }
                }
            }

            // App name (centered vertically in meta row to match icon & timestamp)
            const std::wstring app_label = !item.data.appName.empty()
                ? item.data.appName
                : std::wstring(Tr(StringId::NotificationDefaultApp));
            const float app_w = (std::max)(40.0f, meta_right_x - meta_text_x);
            if (secondary_br != nullptr) {
                if (auto layout = brushes->GetOrCreateTextLayout(
                        app_label, TextFormatRole::Caption, app_w, kMetaRowHeightDip, true)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(meta_text_x, meta_top),
                        layout.Get(),
                        secondary_br);
                }
            }

            // Row 2 & 3: Title + Wrapped Body
            const float text_x = item.card_rect.left + kCardPadXDip;
            const float text_w = card_w - kCardPadXDip * 2.0f;
            float cursor_y = meta_top + kMetaRowHeightDip + 4.0f;

            if (!item.data.title.empty() && primary_br != nullptr && card_title_fmt != nullptr) {
                if (auto layout = brushes->GetOrCreateTextLayout(
                        item.data.title, card_title_fmt, text_w, 22.0f, true)) {
                    DWRITE_TEXT_METRICS m{};
                    float lh = 20.0f;
                    if (SUCCEEDED(layout->GetMetrics(&m))) {
                        lh = std::clamp(std::ceil(m.height), 18.0f, 22.0f);
                    }
                    dc->DrawTextLayout(D2D1::Point2F(text_x, cursor_y), layout.Get(), primary_br);
                    cursor_y += lh + 2.0f;
                }
            }

            if (!item.data.body.empty() && secondary_br != nullptr && card_body_fmt != nullptr) {
                const float rem_h = (std::max)(16.0f, (card_y + card_h - kCardPadBottomDip) - cursor_y);
                if (auto layout = brushes->GetOrCreateTextLayout(
                        item.data.body, card_body_fmt, text_w, rem_h, true)) {
                    dc->PushAxisAlignedClip(
                        D2D1::RectF(text_x, cursor_y, text_x + text_w, cursor_y + rem_h + 1.0f),
                        D2D1_ANTIALIAS_MODE_ALIASED);
                    dc->DrawTextLayout(D2D1::Point2F(text_x, cursor_y), layout.Get(), secondary_br);
                    dc->PopAxisAlignedClip();
                }
            }
        }

        dc->PopAxisAlignedClip();

        // Unified Modern Interactive Scrollbar (matches SettingsDialog / WifiSubView / ThumbnailPeekFlyout)
        if (HasScrollbar()) {
            ui::PaintContext paint_ctx{};
            paint_ctx.dc = dc;
            paint_ctx.brushes = brushes;
            paint_ctx.engine = ctx_.renderEngine;
            paint_ctx.dpi = (surface_.GetDpi() > 0) ? surface_.GetDpi() : active_dpi_;
            paint_ctx.scale_factor = static_cast<float>(paint_ctx.dpi) / 96.0f;
            paint_ctx.accumulated_opacity = 1.0f;

            const RectF sb_track = GetScrollbarTrackRect(size_dip.width, size_dip.height);
            scrollbar_.Paint(
                paint_ctx,
                sb_track,
                total_content_height_dip_,
                viewport_height_dip_,
                scroll_offset_dip_,
                size_dip.width,
                ui::ScrollbarStyle::kFlyoutRightInsetDip,
                ui::ScrollbarStyle::kMinThumbLengthDip);
        }
    }

    // Floating hover tooltip (matches TooltipOverlay visual language)
    if (tooltip_visible_ && !tooltip_text_.empty()) {
        PaintHoverTooltip(dc, brushes, size_dip);
    }

    // Outer 1 DIP frame border
    if (border_br != nullptr) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(0.5f, 0.5f, size_dip.width - 0.5f, size_dip.height - 0.5f),
                corner_radius_dip_,
                corner_radius_dip_),
            border_br,
            1.0f);
    }

    surface_.EndDrawAndPresent();
}

std::pair<NotificationCenterWindow::HitZone, int32_t>
NotificationCenterWindow::HitTestDip(PointF dip_pt) const noexcept {
    if (!dnd_btn_rect_.IsEmpty() && dnd_btn_rect_.Contains(dip_pt)) {
        return {HitZone::DndButton, -1};
    }
    if (!clear_btn_rect_.IsEmpty() && clear_btn_rect_.Contains(dip_pt)) {
        return {HitZone::ClearAllButton, -1};
    }
    if (dip_pt.y < kTopActionHeightDip) {
        return {HitZone::None, -1};
    }
    for (size_t i = 0; i < items_.size(); ++i) {
        const auto& item = items_[i];
        if (!item.card_rect.Contains(dip_pt)) {
            continue;
        }
        if (item.close_btn_rect.Contains(dip_pt)) {
            return {HitZone::ItemCloseButton, static_cast<int32_t>(i)};
        }
        if (item.mute_btn_rect.Contains(dip_pt)) {
            return {HitZone::ItemMuteButton, static_cast<int32_t>(i)};
        }
        return {HitZone::ItemBody, static_cast<int32_t>(i)};
    }
    return {HitZone::None, -1};
}

void NotificationCenterWindow::DismissTooltip() noexcept {
    if (tooltip_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kTooltipTimerId);
    }
    tooltip_timer_armed_ = false;
    tooltip_visible_ = false;
    tooltip_zone_ = HitZone::None;
    tooltip_item_index_ = -1;
    tooltip_text_.clear();
    tooltip_anchor_rect_ = {};
}

void NotificationCenterWindow::UpdateTooltipForHover() noexcept {
    std::wstring next_text;
    RectF next_anchor{};
    if (hovered_zone_ == HitZone::DndButton && !dnd_btn_rect_.IsEmpty()) {
        next_text = std::wstring(Tr(
            do_not_disturb_
                ? StringId::NotificationCenterDndTooltipOn
                : StringId::NotificationCenterDndTooltipOff));
        next_anchor = dnd_btn_rect_;
    } else if (hovered_zone_ == HitZone::ItemMuteButton &&
               hovered_item_index_ >= 0 &&
               static_cast<size_t>(hovered_item_index_) < items_.size()) {
        next_text = std::wstring(Tr(StringId::NotificationCenterBlockAppTooltip));
        next_anchor = items_[static_cast<size_t>(hovered_item_index_)].mute_btn_rect;
    }

    if (next_text.empty()) {
        tooltip_suppressed_zone_ = HitZone::None;
        tooltip_suppressed_item_index_ = -1;
        DismissTooltip();
        return;
    }

    if (tooltip_suppressed_zone_ != HitZone::None) {
        if (hovered_zone_ == tooltip_suppressed_zone_ &&
            hovered_item_index_ == tooltip_suppressed_item_index_) {
            return;
        }
        tooltip_suppressed_zone_ = HitZone::None;
        tooltip_suppressed_item_index_ = -1;
    }

    if (tooltip_zone_ == hovered_zone_ &&
        tooltip_item_index_ == hovered_item_index_ &&
        tooltip_text_ == next_text) {
        tooltip_anchor_rect_ = next_anchor;
        return;
    }

    DismissTooltip();
    tooltip_zone_ = hovered_zone_;
    tooltip_item_index_ = hovered_item_index_;
    tooltip_text_ = std::move(next_text);
    tooltip_anchor_rect_ = next_anchor;
    if (IsValid() && is_visible_) {
        if (::SetTimer(GetHwnd(), kTooltipTimerId, kTooltipDelayMs, nullptr) != 0) {
            tooltip_timer_armed_ = true;
        }
    }
}

void NotificationCenterWindow::PaintHoverTooltip(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const SizeF& size_dip) const {
    if (dc == nullptr || brushes == nullptr || tooltip_text_.empty()) {
        return;
    }

    constexpr float kPadX = 8.0f;
    constexpr float kPadY = 5.0f;
    constexpr float kRadius = 8.0f;

    IDWriteTextFormat* fmt = brushes->GetOrCreateTextFormat(
        L"",
        12.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    if (fmt == nullptr) {
        return;
    }

    const float max_text_w = (std::max)(48.0f, size_dip.width - 16.0f - kPadX * 2.0f);
    auto layout = brushes->GetOrCreateTextLayout(tooltip_text_, fmt, max_text_w, 28.0f, true);
    if (!layout) {
        return;
    }

    float text_w = 72.0f;
    float text_h = 16.0f;
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(layout->GetMetrics(&m))) {
        text_w = (std::min)(max_text_w, std::ceil(m.widthIncludingTrailingWhitespace));
        text_h = std::ceil(m.height);
    }

    const float box_w = text_w + kPadX * 2.0f;
    const float box_h = text_h + kPadY * 2.0f;

    float x = tooltip_anchor_rect_.right - box_w;
    if (x + box_w + 6.0f > size_dip.width) {
        x = size_dip.width - box_w - 6.0f;
    }
    if (x < 6.0f) {
        x = 6.0f;
    }

    float y = tooltip_anchor_rect_.bottom + 5.0f;
    if (y + box_h + 6.0f > size_dip.height) {
        y = (std::max)(6.0f, tooltip_anchor_rect_.top - box_h - 5.0f);
    }

    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(x, y, x + box_w, y + box_h),
        kRadius,
        kRadius);
    const ColorRgba bg_col = brushes->GetBrushColor(ThemeBrushRole::BgElevated).WithAlpha(0.96f);
    const ColorRgba bd_col = brushes->GetBrushColor(ThemeBrushRole::BorderSubtle).WithAlpha(0.85f);
    if (auto* bg_br = brushes->GetOrCreateSolidBrush(bg_col)) {
        dc->FillRoundedRectangle(rr, bg_br);
    }
    if (auto* bd_br = brushes->GetOrCreateSolidBrush(bd_col)) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(x + 0.5f, y + 0.5f, x + box_w - 0.5f, y + box_h - 0.5f),
                kRadius - 0.5f,
                kRadius - 0.5f),
            bd_br,
            1.0f);
    }
    if (auto* txt_br = brushes->GetBrush(ThemeBrushRole::TextPrimary)) {
        dc->DrawTextLayout(D2D1::Point2F(x + kPadX, y + kPadY), layout.Get(), txt_br);
    }
}

void NotificationCenterWindow::UpdateHoverFromDip(PointF dip_pt) {
    const SizeF size_dip = surface_.GetSizeDip();
    const bool has_sb = HasScrollbar();
    const RectF sb_track = has_sb
        ? GetScrollbarTrackRect(size_dip.width, size_dip.height)
        : RectF{};
    const bool sb_hov_changed = scrollbar_.UpdateHover(has_sb, sb_track, dip_pt);

    HitZone zone = HitZone::None;
    int32_t idx = -1;
    if (!scrollbar_.hovered && !scrollbar_.dragging) {
        std::tie(zone, idx) = HitTestDip(dip_pt);
    }

    const bool hover_changed = (zone != hovered_zone_ || idx != hovered_item_index_);
    const bool was_tooltip_visible = tooltip_visible_;
    hovered_zone_ = zone;
    hovered_item_index_ = idx;
    UpdateTooltipForHover();

    if (sb_hov_changed || hover_changed || (was_tooltip_visible != tooltip_visible_)) {
        if (is_visible_) {
            RenderFrame();
        }
    }
}

std::optional<LRESULT> NotificationCenterWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_ACTIVATE:
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_SETCURSOR: {
            if (LOWORD(lparam) == HTCLIENT) {
                const bool interactive =
                    (!scrollbar_.hovered && !scrollbar_.dragging && hovered_zone_ != HitZone::None);
                ::SetCursor(::LoadCursorW(nullptr, interactive ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (!tracking_mouse_leave_ && IsValid()) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = GetHwnd();
                if (::TrackMouseEvent(&tme) != FALSE) {
                    tracking_mouse_leave_ = true;
                }
            }
            const PointF dip_pt = ClientPxToDip(PointI{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            if (scrollbar_.dragging) {
                const SizeF size_dip = surface_.GetSizeDip();
                const RectF sb_track = GetScrollbarTrackRect(size_dip.width, size_dip.height);
                bool sb_changed = false;
                if (scrollbar_.HandleMouseMove(
                        sb_track,
                        total_content_height_dip_,
                        viewport_height_dip_,
                        dip_pt,
                        scroll_offset_dip_,
                        &sb_changed,
                        ui::ScrollbarStyle::kMinThumbLengthDip)) {
                    if (sb_changed && is_visible_) {
                        ClampScrollOffset();
                        smooth_scroll_.Cancel(&anim_host_, scroll_offset_dip_);
                        RenderFrame();
                    }
                    return 0;
                }
            }
            UpdateHoverFromDip(dip_pt);
            return 0;
        }

        case WM_MOUSELEAVE: {
            tracking_mouse_leave_ = false;
            bool need_render = tooltip_visible_;
            tooltip_suppressed_zone_ = HitZone::None;
            tooltip_suppressed_item_index_ = -1;
            DismissTooltip();
            if (!scrollbar_.dragging && scrollbar_.hovered) {
                scrollbar_.hovered = false;
                need_render = true;
            }
            if (hovered_zone_ != HitZone::None || hovered_item_index_ != -1) {
                hovered_zone_ = HitZone::None;
                hovered_item_index_ = -1;
                need_render = true;
            }
            if (need_render && is_visible_) {
                RenderFrame();
            }
            return 0;
        }

        case WM_TIMER: {
            if (wparam == kTooltipTimerId) {
                if (IsValid()) {
                    ::KillTimer(GetHwnd(), kTooltipTimerId);
                }
                tooltip_timer_armed_ = false;
                if (is_visible_ && !tooltip_text_.empty()) {
                    tooltip_visible_ = true;
                    RenderFrame();
                }
                return 0;
            }
            if (auto res = anim_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                res.has_value()) {
                return res;
            }
            break;
        }

        case WM_CAPTURECHANGED: {
            bool need_render = false;
            if (scrollbar_.dragging) {
                scrollbar_.dragging = false;
                need_render = true;
            }
            if (pressed_zone_ != HitZone::None || pressed_item_index_ != -1) {
                pressed_zone_ = HitZone::None;
                pressed_item_index_ = -1;
                need_render = true;
            }
            if (need_render && is_visible_) {
                RenderFrame();
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            DismissTooltip();
            if (HasScrollbar()) {
                const int16_t raw_delta = GET_WHEEL_DELTA_WPARAM(wparam);
                const float notches = static_cast<float>(raw_delta) / static_cast<float>(WHEEL_DELTA);
                const float max_scroll = (std::max)(0.0f, total_content_height_dip_ - viewport_height_dip_);
                const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
                    kScrollWheelStepDip / 3.0f,
                    viewport_height_dip_);
                in_wheel_dispatch_ = true;
                wheel_frame0_changed_ = false;
                smooth_scroll_.HandleWheel(
                    anim_owner_.get(),
                    scroll_offset_dip_,
                    max_scroll,
                    notches,
                    notch_dist,
                    [this](float new_offset_dip) {
                        const float clamped_max =
                            (std::max)(0.0f, total_content_height_dip_ - viewport_height_dip_);
                        const float next_offset = std::clamp(new_offset_dip, 0.0f, clamped_max);
                        if (std::fabs(next_offset - scroll_offset_dip_) > 0.05f) {
                            scroll_offset_dip_ = next_offset;
                            if (in_wheel_dispatch_) {
                                wheel_frame0_changed_ = true;
                            } else if (is_visible_ && IsValid()) {
                                surface_.Invalidate();
                                ::InvalidateRect(GetHwnd(), nullptr, FALSE);
                            }
                        }
                    },
                    raw_delta);
                in_wheel_dispatch_ = false;
                if (wheel_frame0_changed_ && is_visible_) {
                    RenderFrame();
                    UpdateHoverFromCursor();
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            tooltip_suppressed_zone_ = hovered_zone_;
            tooltip_suppressed_item_index_ = hovered_item_index_;
            DismissTooltip();
            const PointF dip_pt = ClientPxToDip(PointI{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            if (HasScrollbar()) {
                const SizeF size_dip = surface_.GetSizeDip();
                const RectF sb_track = GetScrollbarTrackRect(size_dip.width, size_dip.height);
                if (scrollbar_.HandleMouseDown(
                        sb_track,
                        total_content_height_dip_,
                        viewport_height_dip_,
                        dip_pt,
                        scroll_offset_dip_,
                        ui::ScrollbarStyle::kMinThumbLengthDip)) {
                    ClampScrollOffset();
                    smooth_scroll_.Cancel(&anim_host_, scroll_offset_dip_);
                    hovered_zone_ = HitZone::None;
                    hovered_item_index_ = -1;
                    pressed_zone_ = HitZone::None;
                    pressed_item_index_ = -1;
                    ::SetCapture(GetHwnd());
                    if (is_visible_) {
                        RenderFrame();
                    }
                    return 0;
                }
            }

            UpdateHoverFromDip(dip_pt);
            pressed_zone_ = hovered_zone_;
            pressed_item_index_ = hovered_item_index_;
            if (pressed_zone_ != HitZone::None) {
                ::SetCapture(GetHwnd());
                RenderFrame();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const PointF dip_pt = ClientPxToDip(PointI{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            if (scrollbar_.dragging) {
                const SizeF size_dip = surface_.GetSizeDip();
                const bool has_sb = HasScrollbar();
                const RectF sb_track = has_sb
                    ? GetScrollbarTrackRect(size_dip.width, size_dip.height)
                    : RectF{};
                scrollbar_.HandleMouseUp(has_sb, sb_track, dip_pt);
                if (::GetCapture() == GetHwnd()) {
                    ::ReleaseCapture();
                }
                UpdateHoverFromDip(dip_pt);
                if (is_visible_) {
                    RenderFrame();
                }
                return 0;
            }

            // Capture pressed target BEFORE ReleaseCapture(), because ReleaseCapture()
            // synchronously dispatches WM_CAPTURECHANGED which resets pressed state.
            const HitZone p_zone = pressed_zone_;
            const int32_t p_idx = pressed_item_index_;
            pressed_zone_ = HitZone::None;
            pressed_item_index_ = -1;
            if (::GetCapture() == GetHwnd()) {
                ::ReleaseCapture();
            }
            UpdateHoverFromDip(dip_pt);

            if (p_zone != HitZone::None && p_zone == hovered_zone_ && p_idx == hovered_item_index_) {
                switch (p_zone) {
                    case HitZone::DndButton:
                        ToggleDoNotDisturb();
                        break;
                    case HitZone::ClearAllButton:
                        ClearAll();
                        break;
                    case HitZone::ItemCloseButton:
                        if (p_idx >= 0) {
                            DismissItem(static_cast<size_t>(p_idx));
                        }
                        break;
                    case HitZone::ItemMuteButton:
                        if (p_idx >= 0) {
                            MuteAppFromItem(static_cast<size_t>(p_idx));
                        }
                        break;
                    case HitZone::ItemBody:
                        if (p_idx >= 0) {
                            ActivateItem(static_cast<size_t>(p_idx));
                        }
                        break;
                    case HitZone::None:
                    default:
                        break;
                }
            } else if (is_visible_) {
                RenderFrame();
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            const PointF dip_pt = ClientPxToDip(PointI{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            UpdateHoverFromDip(dip_pt);
            if (!scrollbar_.hovered && !scrollbar_.dragging &&
                hovered_item_index_ >= 0 &&
                (hovered_zone_ == HitZone::ItemBody ||
                 hovered_zone_ == HitZone::ItemCloseButton ||
                 hovered_zone_ == HitZone::ItemMuteButton)) {
                DismissItem(static_cast<size_t>(hovered_item_index_));
            }
            return 0;
        }

        case WM_TIMECHANGE:
            ReevaluateDoNotDisturbSchedule();
            return 0;

        case WM_CLOSE:
            if (request_close_all_cb_) {
                request_close_all_cb_();
            } else {
                HidePanel();
            }
            return 0;

        default:
            break;
    }
    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void NotificationCenterWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    (void)suggested_rect;
    active_dpi_ = (new_dpi > 0) ? new_dpi : active_dpi_;
    anim_host_.SetDpi(active_dpi_);
    if (is_repositioning_) {
        return;
    }
    if (is_visible_) {
        ApplyDockedGeometry();
        RenderFrame();
    }
}

void NotificationCenterWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_visible_ && surface_.IsValid()) {
        RenderFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
