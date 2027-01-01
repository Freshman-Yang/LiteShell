#include "StatusAreaStripView.h"

#include <msctf.h>
#include "common/I18n.h"
#include "common/ImeCompat.h"
#include "os/input/InputHookThread.h"
#include "os/services/DefenderSecurityService.h"
#include "os/system/UiAccessClient.h"
#include "os/window/Win32Window.h"

namespace liteshell::modules::taskbar {

namespace {

#ifndef IMC_GETCONVERSIONMODE
#define IMC_GETCONVERSIONMODE 0x0001
#endif

#ifndef IMC_SETCONVERSIONMODE
#define IMC_SETCONVERSIONMODE 0x0002
#endif

#ifndef IMC_GETOPENSTATUS
#define IMC_GETOPENSTATUS 0x0005
#endif

#ifndef IMC_SETOPENSTATUS
#define IMC_SETOPENSTATUS 0x0006
#endif

#ifndef TF_SFT_HIDDEN
#define TF_SFT_HIDDEN 0x00000008
#endif

[[nodiscard]] HWND ResolveForegroundFocusWindow(DWORD* out_thread_id) noexcept {
    const HWND fg_hwnd = ::GetForegroundWindow();
    const DWORD fg_tid = fg_hwnd ? ::GetWindowThreadProcessId(fg_hwnd, nullptr) : 0;

    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (::GetGUIThreadInfo(fg_tid, &gti)) {
        if (gti.hwndFocus != nullptr && ::IsWindow(gti.hwndFocus)) {
            if (out_thread_id) {
                *out_thread_id = ::GetWindowThreadProcessId(gti.hwndFocus, nullptr);
            }
            return gti.hwndFocus;
        }
        if (gti.hwndActive != nullptr && ::IsWindow(gti.hwndActive)) {
            if (out_thread_id) {
                *out_thread_id = ::GetWindowThreadProcessId(gti.hwndActive, nullptr);
            }
            return gti.hwndActive;
        }
    }

    if (out_thread_id) {
        *out_thread_id = fg_tid;
    }
    return fg_hwnd;
}

// Legacy IMM32 Chinese IMEs always carry device handle prefix 0xE0xx.
[[nodiscard]] bool IsLegacyChineseImmHkl(HKL hkl) noexcept {
    if (hkl == nullptr) {
        return false;
    }
    const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(hkl);
    const WORD lang_id = LOWORD(raw);
    const WORD device_id = HIWORD(raw);
    return PRIMARYLANGID(lang_id) == LANG_CHINESE &&
           (device_id & 0xF000u) == 0xE000u;
}

[[nodiscard]] bool IsLegacyImmHkl(HKL hkl) noexcept {
    if (hkl == nullptr) {
        return false;
    }
    const WORD device_id = HIWORD(reinterpret_cast<ULONG_PTR>(hkl));
    return (device_id & 0xF000u) == 0xE000u;
}

// Scoped strictly to Chinese IMEs (zh-CN / zh-TW), excluding pure US keyboard attached under zh profile.
[[nodiscard]] bool IsChineseImeHkl(HKL hkl) noexcept {
    if (hkl == nullptr) {
        return false;
    }
    const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(hkl);
    const WORD lang_id = LOWORD(raw);
    const WORD device_id = HIWORD(raw);
    if (PRIMARYLANGID(lang_id) != LANG_CHINESE) {
        return false;
    }
    if (device_id == 0u || (device_id & 0xF000u) == 0xE000u) {
        return true;
    }
    if ((device_id & 0xF000u) != 0u) {
        return false;
    }
    return PRIMARYLANGID(device_id) == LANG_CHINESE;
}

struct TsfKeyboardProfileSummary {
    bool valid{false};
    bool has_active{false};
    TF_INPUTPROCESSORPROFILE active{};
    int enabled_profile_count{0};
    bool has_enabled_chinese_tip_for_hkl_lang{false};
    std::array<HKL, 16> enabled_hkls{};
    size_t enabled_hkl_count{0};
    std::array<LANGID, 16> enabled_langs{};
    size_t enabled_lang_count{0};

    [[nodiscard]] bool HasEnabledHkl(HKL hkl) const noexcept {
        for (size_t i = 0; i < enabled_hkl_count; ++i) {
            if (enabled_hkls[i] == hkl) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool HasEnabledLang(LANGID lang_id) const noexcept {
        for (size_t i = 0; i < enabled_lang_count; ++i) {
            if (enabled_langs[i] == lang_id) {
                return true;
            }
        }
        return false;
    }
};

// Queries enabled keyboard profiles and the active TSF profile without heap allocation.
// Distinguishes Chinese TSF TIPs (e.g. Microsoft Pinyin) from pure 0x08040804 US keyboard layouts
// (including layouts injected into English VMs by RDP / Hyper-V Enhanced Session).
[[nodiscard]] TsfKeyboardProfileSummary QueryTsfKeyboardProfileSummary(LANGID hkl_lang) noexcept {
    TsfKeyboardProfileSummary summary{};
    Microsoft::WRL::ComPtr<ITfInputProcessorProfileMgr> mgr;
    if (FAILED(::CoCreateInstance(
            CLSID_TF_InputProcessorProfiles,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&mgr))) ||
        !mgr) {
        return summary;
    }

    TF_INPUTPROCESSORPROFILE active{};
    if (SUCCEEDED(mgr->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &active)) &&
        (active.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR ||
         active.dwProfileType == TF_PROFILETYPE_KEYBOARDLAYOUT)) {
        summary.has_active = true;
        summary.active = active;
    }

    Microsoft::WRL::ComPtr<IEnumTfInputProcessorProfiles> enumerator;
    if (FAILED(mgr->EnumProfiles(0, &enumerator)) || !enumerator) {
        return summary;
    }

    TF_INPUTPROCESSORPROFILE prof{};
    ULONG fetched = 0;
    while (enumerator->Next(1, &prof, &fetched) == S_OK && fetched == 1) {
        if ((prof.dwFlags & TF_IPP_FLAG_ENABLED) == 0u ||
            (prof.dwFlags & TF_IPP_FLAG_SUBSTITUTEDBYINPUTPROCESSOR) != 0u) {
            continue;
        }
        if (prof.dwProfileType != TF_PROFILETYPE_INPUTPROCESSOR &&
            prof.dwProfileType != TF_PROFILETYPE_KEYBOARDLAYOUT) {
            continue;
        }
        if (prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR &&
            !::IsEqualGUID(prof.catid, GUID_TFCAT_TIP_KEYBOARD)) {
            continue;
        }

        ++summary.enabled_profile_count;

        if (prof.langid != 0u &&
            !summary.HasEnabledLang(prof.langid) &&
            summary.enabled_lang_count < summary.enabled_langs.size()) {
            summary.enabled_langs[summary.enabled_lang_count++] = prof.langid;
        }
        if (prof.hkl != nullptr &&
            !summary.HasEnabledHkl(prof.hkl) &&
            summary.enabled_hkl_count < summary.enabled_hkls.size()) {
            summary.enabled_hkls[summary.enabled_hkl_count++] = prof.hkl;
        }
        if (prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR &&
            PRIMARYLANGID(prof.langid) == LANG_CHINESE &&
            hkl_lang != 0u &&
            prof.langid == hkl_lang) {
            summary.has_enabled_chinese_tip_for_hkl_lang = true;
        }
    }

    summary.valid = true;
    return summary;
}

[[nodiscard]] bool ResolveIsChineseIme(HKL hkl, const TsfKeyboardProfileSummary& tsf) noexcept {
    if (hkl == nullptr) {
        return false;
    }
    if (IsLegacyChineseImmHkl(hkl)) {
        return true;
    }
    if (!IsChineseImeHkl(hkl)) {
        return false;
    }
    if (!tsf.valid) {
        return true;
    }
    const LANGID hkl_lang = LOWORD(reinterpret_cast<ULONG_PTR>(hkl));
    if (tsf.has_active && tsf.active.langid == hkl_lang) {
        if (tsf.active.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR) {
            return PRIMARYLANGID(tsf.active.langid) == LANG_CHINESE;
        }
        if (tsf.active.dwProfileType == TF_PROFILETYPE_KEYBOARDLAYOUT) {
            return false;
        }
    }
    return tsf.has_enabled_chinese_tip_for_hkl_lang;
}

[[nodiscard]] std::wstring TrimTooltipWhitespace(std::wstring_view raw) {
    while (!raw.empty() &&
           (raw.front() == L' ' || raw.front() == L'\t' ||
            raw.front() == L'\r' || raw.front() == L'\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() &&
           (raw.back() == L' ' || raw.back() == L'\t' ||
            raw.back() == L'\r' || raw.back() == L'\n')) {
        raw.remove_suffix(1);
    }
    return std::wstring(raw);
}

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = str[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] os::TrayIconEntry CloneTrayEntrySnapshot(const os::TrayIconEntry& src) {
    os::TrayIconEntry copy{};
    copy.key = src.key;
    copy.hwnd = src.hwnd;
    copy.uid = src.uid;
    copy.callback_message = src.callback_message;
    copy.version = src.version;
    copy.state = src.state;
    copy.guid = src.guid;
    copy.has_guid = src.has_guid;
    copy.exe_path = src.exe_path;
    copy.tooltip = src.tooltip;
    copy.icon_bitmap = src.icon_bitmap;
    copy.last_update_tick_ms = src.last_update_tick_ms;
    return copy;
}

[[nodiscard]] bool IsNativePopupMenuActive() noexcept {
    if (HWND menu_hwnd = ::FindWindowW(L"#32768", nullptr);
        menu_hwnd != nullptr && ::IsWindowVisible(menu_hwnd)) {
        return true;
    }
    const HWND fg = ::GetForegroundWindow();
    if (fg != nullptr) {
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        const DWORD tid = ::GetWindowThreadProcessId(fg, nullptr);
        if (tid != 0 && ::GetGUIThreadInfo(tid, &gti)) {
            if ((gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

// ============================================================================
// StatusAreaStripView Implementation
// ============================================================================

StatusAreaStripView::StatusAreaStripView() {
    SetId("taskbar.status_strip");
    SetClipToBounds(true);
}

void StatusAreaStripView::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker,
    HWND host_hwnd,
    HMONITOR monitor,
    bool is_primary_monitor) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;
    host_hwnd_ = host_hwnd;
    monitor_ = monitor;
    is_primary_monitor_ = is_primary_monitor;

    if (is_primary_monitor_) {
        SuppressSystemFloatingLanguageBar();
        show_touch_keyboard_button_ = ime_compat::IsTabletPosture();
        RefreshStatusSnapshots();
    } else {
        show_touch_keyboard_button_ = false;
    }

    (void)RefreshClockText(false);
    RecalculateSlotRects();
}

void StatusAreaStripView::SetCompactMode(bool compact) noexcept {
    if (is_half_hidden_mode_ == compact) {
        return;
    }
    is_half_hidden_mode_ = compact;
    if (compact) {
        hovered_zone_ = HitZone::None;
        pressed_zone_ = HitZone::None;
        middle_pressed_zone_ = HitZone::None;
        right_pressed_zone_ = HitZone::None;
        hovered_tray_index_.reset();
        pressed_tray_index_.reset();
        middle_pressed_tray_index_.reset();
        right_pressed_tray_index_.reset();
        hovered_pill_sub_ = PillSubZone::None;
    }
    (void)RefreshClockText(false);
    RecalculateSlotRects();
}

void StatusAreaStripView::SetClockDisplayOptions(
    bool show_seconds,
    std::string_view date_format,
    bool date_pad_zero,
    bool notify_width_change) {
    const ClockDateFormat parsed_fmt = ParseClockDateFormat(date_format);
    const bool options_changed =
        (show_clock_seconds_ != show_seconds) ||
        (clock_date_format_ != parsed_fmt) ||
        (clock_date_pad_zero_ != date_pad_zero);
    if (!options_changed) {
        return;
    }

    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();
    show_clock_seconds_ = show_seconds;
    clock_date_format_ = parsed_fmt;
    clock_date_pad_zero_ = date_pad_zero;

    (void)RefreshClockText(false);
    RecomputeClockWidthDip();
    RecalculateSlotRects();

    const float new_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float new_pref_w = GetPreferredWidthDip();
    if (notify_width_change &&
        (std::abs(new_base_w - prev_base_w) > 0.5f || std::abs(new_pref_w - prev_pref_w) > 0.5f) &&
        preferred_width_changed_cb_) {
        preferred_width_changed_cb_();
    }
    Invalidate();
}

bool StatusAreaStripView::ShouldShowUnreadNotificationDot() const noexcept {
    return show_unread_notification_dot_ &&
           !notification_dnd_active_ &&
           (notification_unread_count_ > 0);
}

bool StatusAreaStripView::SetShowUnreadNotificationDot(bool show) noexcept {
    const bool prev_has_dot = ShouldShowUnreadNotificationDot();
    show_unread_notification_dot_ = show;
    const bool new_has_dot = ShouldShowUnreadNotificationDot();
    if (prev_has_dot != new_has_dot) {
        const bool is_compact = is_half_hidden_mode_ || (GetLocalBounds().Height() <= 30.0f);
        InvalidateLocalRect(GetUnreadDotLocalRectDip(is_compact));
        return true;
    }
    return false;
}

StatusAreaStripView::NotificationIndicatorUpdateResult StatusAreaStripView::SetNotificationState(
    bool do_not_disturb,
    uint32_t unread_count,
    uint32_t total_count,
    bool notify_width_change) noexcept {
    NotificationIndicatorUpdateResult res{};
    const bool prev_dnd = notification_dnd_active_;
    const bool prev_has_dot = ShouldShowUnreadNotificationDot();

    notification_dnd_active_ = do_not_disturb;
    notification_unread_count_ = unread_count;
    notification_total_count_ = total_count;

    if (!notification_dnd_active_) {
        if (hovered_zone_ == HitZone::DndIndicator) {
            hovered_zone_ = HitZone::None;
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }
        if (pressed_zone_ == HitZone::DndIndicator) {
            pressed_zone_ = HitZone::None;
            ReleaseCaptureIfNoActivePress();
        }
        if (right_pressed_zone_ == HitZone::DndIndicator) {
            right_pressed_zone_ = HitZone::None;
            ReleaseCaptureIfNoActivePress();
        }
    }

    const bool new_has_dot = ShouldShowUnreadNotificationDot();
    const bool dnd_changed = (prev_dnd != notification_dnd_active_);
    const bool dot_changed = (prev_has_dot != new_has_dot);
    res.width_changed = dnd_changed;
    res.visual_changed = res.width_changed || dot_changed;

    if (res.width_changed) {
        RecalculateSlotRects();
        Invalidate();
        if (notify_width_change && preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
    } else if (dot_changed) {
        const bool is_compact = is_half_hidden_mode_ || (GetLocalBounds().Height() <= 30.0f);
        InvalidateLocalRect(GetUnreadDotLocalRectDip(is_compact));
    }
    return res;
}

float StatusAreaStripView::GetDndSlotWidthDip(bool is_compact) const noexcept {
    if (!notification_dnd_active_) {
        return 0.0f;
    }
    return is_compact ? kCompactDndIndicatorWidthDip : kDndIndicatorWidthDip;
}

bool StatusAreaStripView::SetPrivacyUsageSnapshot(
    const os::PrivacyUsageSnapshot& snapshot,
    bool notify_width_change) noexcept {
    const bool prev_loc = privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Location);
    const bool prev_mic = privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Microphone);
    const bool prev_cam = privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Camera);

    const bool changed = !(privacy_usage_snapshot_ == snapshot);
    if (!changed) {
        return false;
    }

    privacy_usage_snapshot_ = snapshot;

    const bool new_loc = privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Location);
    const bool new_mic = privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Microphone);
    const bool new_cam = privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Camera);

    auto clear_stale_interaction = [&](HitZone z, bool active) {
        if (!active) {
            if (hovered_zone_ == z) {
                hovered_zone_ = HitZone::None;
                if (hover_tooltip_cb_) {
                    hover_tooltip_cb_({});
                }
            }
            if (pressed_zone_ == z) {
                pressed_zone_ = HitZone::None;
                ReleaseCaptureIfNoActivePress();
            }
            if (right_pressed_zone_ == z) {
                right_pressed_zone_ = HitZone::None;
                ReleaseCaptureIfNoActivePress();
            }
        }
    };
    clear_stale_interaction(HitZone::PrivacyLocation, new_loc);
    clear_stale_interaction(HitZone::PrivacyMicrophone, new_mic);
    clear_stale_interaction(HitZone::PrivacyCamera, new_cam);

    const bool width_changed =
        (prev_loc != new_loc || prev_mic != new_mic || prev_cam != new_cam);

    if (width_changed) {
        RecalculateSlotRects();
        Invalidate();
        if (notify_width_change && preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
    } else {
        Invalidate();
    }
    return width_changed;
}

float StatusAreaStripView::GetPrivacyClusterWidthDip(bool is_compact) const noexcept {
    int active_count = 0;
    for (size_t i = 0; i < os::PrivacyUsageSnapshot::kCapCount; ++i) {
        if (!privacy_usage_snapshot_.active_apps[i].empty()) {
            ++active_count;
        }
    }
    if (active_count <= 0) {
        return 0.0f;
    }
    const float cell_w =
        is_compact ? kCompactPrivacyIndicatorCellWidthDip : kPrivacyIndicatorCellWidthDip;
    const float cell_gap =
        is_compact ? kCompactPrivacyIndicatorCellGapDip : kPrivacyIndicatorCellGapDip;
    return static_cast<float>(active_count) * cell_w +
           static_cast<float>(active_count - 1) * cell_gap;
}

StatusAreaStripView::ClockDateFormat StatusAreaStripView::ParseClockDateFormat(
    std::string_view raw) noexcept {
    if (raw == "yyyy-MM-dd" || raw == "yyyy-M-d") return ClockDateFormat::YyyyMmDdDash;
    if (raw == "yyyy.MM.dd" || raw == "yyyy.M.d") return ClockDateFormat::YyyyMmDdDot;
    if (raw == "yy/MM/dd" || raw == "yy/M/d") return ClockDateFormat::YyMmDdSlash;
    if (raw == "MM/dd/yyyy" || raw == "M/d/yyyy") return ClockDateFormat::MmDdYyyySlash;
    if (raw == "MM/dd" || raw == "M/d") return ClockDateFormat::MmDdSlash;
    if (raw == "MM/dd_weekday") return ClockDateFormat::MmDdWeekday;
    return ClockDateFormat::YyyyMmDdSlash;
}

std::wstring StatusAreaStripView::FormatClockDate(
    const SYSTEMTIME& st,
    ClockDateFormat fmt,
    bool pad_zero,
    Language lang) {
    wchar_t buf[64]{};
    const unsigned yy = static_cast<unsigned>(st.wYear % 100u);
    switch (fmt) {
        case ClockDateFormat::YyyyMmDdDash:
            std::swprintf(
                buf,
                std::size(buf),
                pad_zero ? L"%04u-%02u-%02u" : L"%04u-%u-%u",
                st.wYear,
                st.wMonth,
                st.wDay);
            return buf;

        case ClockDateFormat::YyyyMmDdDot:
            std::swprintf(
                buf,
                std::size(buf),
                pad_zero ? L"%04u.%02u.%02u" : L"%04u.%u.%u",
                st.wYear,
                st.wMonth,
                st.wDay);
            return buf;

        case ClockDateFormat::YyMmDdSlash:
            std::swprintf(
                buf,
                std::size(buf),
                pad_zero ? L"%02u/%02u/%02u" : L"%02u/%u/%u",
                yy,
                st.wMonth,
                st.wDay);
            return buf;

        case ClockDateFormat::MmDdYyyySlash:
            std::swprintf(
                buf,
                std::size(buf),
                pad_zero ? L"%02u/%02u/%04u" : L"%u/%u/%04u",
                st.wMonth,
                st.wDay,
                st.wYear);
            return buf;

        case ClockDateFormat::MmDdSlash:
            std::swprintf(
                buf,
                std::size(buf),
                pad_zero ? L"%02u/%02u" : L"%u/%u",
                st.wMonth,
                st.wDay);
            return buf;

        case ClockDateFormat::MmDdWeekday: {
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
            if (lang == Language::EnUS) {
                return std::format(L"{} {}", md, kShortWeekdaysEn[wday_idx]);
            }
            std::wstring formatted = std::format(L"{} {}", md, kShortWeekdaysZh[wday_idx]);
            return (lang == Language::ZhTW)
                ? I18n::ToTraditionalUiString(std::move(formatted))
                : formatted;
        }

        case ClockDateFormat::YyyyMmDdSlash:
        default:
            std::swprintf(
                buf,
                std::size(buf),
                pad_zero ? L"%04u/%02u/%02u" : L"%04u/%u/%u",
                st.wYear,
                st.wMonth,
                st.wDay);
            return buf;
    }
}

void StatusAreaStripView::SetShowTouchKeyboardButton(bool show) noexcept {
    const bool effective_show = is_primary_monitor_ && show;
    if (show_touch_keyboard_button_ == effective_show) {
        return;
    }
    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();
    show_touch_keyboard_button_ = effective_show;
    if (!show_touch_keyboard_button_) {
        if (hovered_zone_ == HitZone::TouchKeyboard) {
            hovered_zone_ = HitZone::None;
        }
        if (pressed_zone_ == HitZone::TouchKeyboard) {
            pressed_zone_ = HitZone::None;
            ReleaseCaptureIfNoActivePress();
        }
    }
    RecalculateSlotRects();
    const float new_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float new_pref_w = GetPreferredWidthDip();
    if ((std::abs(new_base_w - prev_base_w) > 0.5f || std::abs(new_pref_w - prev_pref_w) > 0.5f) &&
        preferred_width_changed_cb_) {
        preferred_width_changed_cb_();
    }
    Invalidate();
}

void StatusAreaStripView::SuppressSystemFloatingLanguageBar() noexcept {
    Microsoft::WRL::ComPtr<ITfLangBarMgr> lang_bar_mgr;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_TF_LangBarMgr,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&lang_bar_mgr))) &&
        lang_bar_mgr != nullptr) {
        (void)lang_bar_mgr->ShowFloating(TF_SFT_HIDDEN);
    }
}

uint32_t StatusAreaStripView::ComputeMsUntilNextMinuteBoundary() noexcept {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const uint32_t elapsed_in_minute_ms =
        static_cast<uint32_t>(st.wSecond) * 1000u + static_cast<uint32_t>(st.wMilliseconds);
    if (elapsed_in_minute_ms >= 60000u) {
        return 1000u;
    }
    return (60000u - elapsed_in_minute_ms) + 50u;
}

uint32_t StatusAreaStripView::ComputeMsUntilNextClockTick(bool per_second) noexcept {
    if (!per_second) {
        return ComputeMsUntilNextMinuteBoundary();
    }
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const uint32_t ms = (st.wMilliseconds < 1000u) ? static_cast<uint32_t>(st.wMilliseconds) : 0u;
    const uint32_t remaining = (1000u - ms) + 20u;
    return std::clamp(remaining, 50u, 1050u);
}

void StatusAreaStripView::SetChevronExpanded(bool expanded) {
    if (chevron_expanded_ != expanded) {
        chevron_expanded_ = expanded;
        if (expanded && hover_tooltip_cb_) {
            hover_tooltip_cb_({});
        }
        InvalidateZone(HitZone::Chevron);
    }
}

void StatusAreaStripView::NotifyFlyoutVisibilityChanged(
    events::FlyoutKind kind,
    bool is_visible) noexcept {
    if (kind == events::FlyoutKind::QuickSettings) {
        if (quick_settings_open_ != is_visible) {
            quick_settings_open_ = is_visible;
            if (is_visible && hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }
    } else if (kind == events::FlyoutKind::Calendar) {
        if (calendar_open_ != is_visible) {
            calendar_open_ = is_visible;
            if (is_visible && hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }
    }
}

void StatusAreaStripView::UpdatePinnedTrayEntries(std::vector<os::TrayIconEntry> entries) {
    const float prev_pref_w = GetPreferredWidthDip();
    pinned_tray_entries_ = std::move(entries);
    PruneStaleIconCache();

    if (hovered_tray_index_.has_value() && *hovered_tray_index_ >= pinned_tray_entries_.size()) {
        hovered_tray_index_.reset();
    }
    if (!is_dragging_pinned_tray_ && pressed_tray_index_.has_value() &&
        *pressed_tray_index_ >= pinned_tray_entries_.size()) {
        pressed_tray_index_.reset();
        if (pressed_zone_ == HitZone::PinnedTrayIcon) {
            pressed_zone_ = HitZone::None;
        }
        ReleaseCaptureIfNoActivePress();
    }
    if (middle_pressed_tray_index_.has_value() &&
        *middle_pressed_tray_index_ >= pinned_tray_entries_.size()) {
        middle_pressed_tray_index_.reset();
        if (middle_pressed_zone_ == HitZone::PinnedTrayIcon) {
            middle_pressed_zone_ = HitZone::None;
        }
        ReleaseCaptureIfNoActivePress();
    }
    if (right_pressed_tray_index_.has_value() &&
        *right_pressed_tray_index_ >= pinned_tray_entries_.size()) {
        right_pressed_tray_index_.reset();
        if (right_pressed_zone_ == HitZone::PinnedTrayIcon) {
            right_pressed_zone_ = HitZone::None;
        }
        ReleaseCaptureIfNoActivePress();
    }

    RecalculateSlotRects();
    const float new_pref_w = GetPreferredWidthDip();
    if (std::abs(new_pref_w - prev_pref_w) > 0.5f && preferred_width_changed_cb_) {
        preferred_width_changed_cb_();
    }
    Invalidate();
}

void StatusAreaStripView::PruneStaleIconCache() noexcept {
    if (tray_icon_cache_.empty()) {
        return;
    }
    for (auto it = tray_icon_cache_.begin(); it != tray_icon_cache_.end();) {
        const uint64_t cached_hash = it->first;
        bool active = false;
        for (const auto& entry : pinned_tray_entries_) {
            if (entry.icon_bitmap.pixel_hash == cached_hash && cached_hash != 0) {
                active = true;
                break;
            }
        }
        if (!active) {
            it = tray_icon_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<RectI> StatusAreaStripView::QueryPinnedTrayIconScreenRect(
    const os::TrayIconEntry& entry) const noexcept {
    if (!is_primary_monitor_ || is_half_hidden_mode_) {
        return std::nullopt;
    }
    for (size_t i = 0; i < pinned_tray_entries_.size() && i < pinned_tray_rects_dip_.size(); ++i) {
        if (pinned_tray_entries_[i].key.Matches(entry.key) ||
            pinned_tray_entries_[i].key.MatchesHwndUid(entry.key)) {
            RectI rc = LocalDipToScreenPx(pinned_tray_rects_dip_[i]);
            if (!rc.IsEmpty()) {
                return rc;
            }
        }
    }
    return std::nullopt;
}

bool StatusAreaStripView::IsEntryDisplayedInline(const os::TrayIconEntry& entry) const noexcept {
    if (!is_primary_monitor_ || is_half_hidden_mode_) {
        return false;
    }
    const size_t visible_n = (std::min)(pinned_tray_entries_.size(), pinned_tray_rects_dip_.size());
    for (size_t i = 0; i < visible_n; ++i) {
        if (pinned_tray_entries_[i].key.Matches(entry.key) ||
            pinned_tray_entries_[i].key.MatchesHwndUid(entry.key)) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Rich Hover Summary Formatters (Network, Volume, Battery, Clock, IME)
// ============================================================================

std::wstring StatusAreaStripView::FormatNetworkTooltip(
    const os::RadioNetworkSnapshot& net,
    Language lang) {
    const bool en = (lang == Language::EnUS);
    const auto zh_tr = [lang](std::wstring_view s) -> std::wstring_view {
        return (lang == Language::ZhTW) ? I18n::InternTraditionalUi(s) : s;
    };

    if (!net.active_connections.empty()) {
        std::wstring result;
        for (const auto& conn : net.active_connections) {
            std::wstring name = TrimTooltipWhitespace(conn.name);
            if (name.empty()) {
                name = en ? L"Network" : std::wstring(zh_tr(L"网络"));
            }
            if (!result.empty()) {
                result.push_back(L'\n');
            }
            if (en) {
                result += std::format(
                    L"{}: {}",
                    name,
                    conn.has_internet ? L"Internet access" : L"No internet access");
            } else {
                result += std::format(
                    L"{}: {}",
                    name,
                    conn.has_internet ? zh_tr(L"Internet 访问") : zh_tr(L"无 Internet 访问"));
            }
        }
        return result;
    }

    if (net.airplane_mode_enabled) {
        return en ? L"Airplane mode" : std::wstring(zh_tr(L"飞行模式"));
    }

    if (net.wlan_supported && !net.wlan_enabled && !net.ethernet_connected) {
        return en ? L"Wi-Fi: Off" : std::wstring(zh_tr(L"WLAN: 已关闭"));
    }

    return en ? L"No internet access" : std::wstring(zh_tr(L"未连接网络"));
}

std::wstring StatusAreaStripView::FormatVolumeTooltip(
    const os::AudioEndpointSnapshot& audio,
    Language lang) {
    const bool en = (lang == Language::EnUS);
    const auto zh_tr = [lang](std::wstring_view s) -> std::wstring_view {
        return (lang == Language::ZhTW) ? I18n::InternTraditionalUi(s) : s;
    };

    if (!audio.has_available_endpoint) {
        return en ? L"No audio output device" : std::wstring(zh_tr(L"未检测到音频输出设备"));
    }

    const int32_t clamped_vol = std::clamp(audio.volume_percent, 0, 100);
    const std::wstring dev = TrimTooltipWhitespace(audio.active_device_name);

    if (audio.is_muted || clamped_vol <= 0) {
        if (!dev.empty()) {
            return en ? std::format(L"Muted (0%) - {}", dev)
                      : std::format(L"{} - {}", zh_tr(L"静音 (0%)"), dev);
        }
        return en ? L"Muted (0%)" : std::wstring(zh_tr(L"静音 (0%)"));
    }

    if (!dev.empty()) {
        const bool already_prefixed =
            StartsWithIgnoreCaseW(dev, L"扬声器") ||
            StartsWithIgnoreCaseW(dev, L"耳机") ||
            StartsWithIgnoreCaseW(dev, L"喇叭") ||
            StartsWithIgnoreCaseW(dev, L"耳機") ||
            StartsWithIgnoreCaseW(dev, L"揚聲器") ||
            StartsWithIgnoreCaseW(dev, L"ヘッドホン") ||
            StartsWithIgnoreCaseW(dev, L"speakers") ||
            StartsWithIgnoreCaseW(dev, L"headphones") ||
            dev.find(L'(') != std::wstring::npos ||
            dev.find(L'（') != std::wstring::npos;
        if (already_prefixed) {
            return std::format(L"{}: {}%", dev, clamped_vol);
        }
        return en ? std::format(L"Speakers ({}): {}%", dev, clamped_vol)
                  : std::format(L"{} ({}): {}%", zh_tr(L"扬声器"), dev, clamped_vol);
    }

    return en ? std::format(L"Speakers: {}%", clamped_vol)
              : std::format(L"{}: {}%", zh_tr(L"扬声器"), clamped_vol);
}

std::wstring StatusAreaStripView::FormatBatteryTooltip(
    const os::BatteryStatusSnapshot& bat,
    Language lang) {
    return os::PowerAndSession::FormatBatteryStatusTooltip(bat, lang);
}

std::wstring StatusAreaStripView::FormatBatteryTooltip(
    bool has_battery,
    uint8_t battery_percent,
    bool battery_charging,
    Language lang) {
    if (!has_battery) {
        return {};
    }
    os::BatteryStatusSnapshot bat{};
    bat.has_battery = true;
    bat.percent = (std::min<uint8_t>)(100u, battery_percent);
    bat.ac_online = battery_charging;
    bat.is_charging = battery_charging;
    bat.is_critical = !battery_charging && (bat.percent <= 10u);
    bat.is_low = !battery_charging && (bat.percent <= 20u);
    if (battery_charging) {
        bat.visual_state = os::BatteryVisualState::Charging;
    } else if (bat.is_critical) {
        bat.visual_state = os::BatteryVisualState::DischargingCritical;
    } else if (bat.is_low) {
        bat.visual_state = os::BatteryVisualState::DischargingLow;
    } else {
        bat.visual_state = os::BatteryVisualState::DischargingNormal;
    }
    return os::PowerAndSession::FormatBatteryStatusTooltip(bat, lang);
}

std::wstring StatusAreaStripView::FormatClockTooltip(
    const SYSTEMTIME& st,
    Language lang) {
    static constexpr std::array<std::wstring_view, 7> kWeekdaysZh = {
        L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"
    };
    static constexpr std::array<std::wstring_view, 7> kWeekdaysEn = {
        L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday"
    };
    const size_t wday_idx = (st.wDayOfWeek < 7) ? st.wDayOfWeek : 0;
    if (lang == Language::EnUS) {
        return std::format(
            L"{}, {:04}-{:02}-{:02}",
            kWeekdaysEn[wday_idx],
            st.wYear,
            st.wMonth,
            st.wDay);
    }
    std::wstring formatted = std::format(
        L"{}年{}月{}日 {}",
        st.wYear,
        st.wMonth,
        st.wDay,
        kWeekdaysZh[wday_idx]);
    return (lang == Language::ZhTW) ? I18n::ToTraditionalUiString(std::move(formatted)) : formatted;
}

std::wstring StatusAreaStripView::FormatDndTooltip() const {
    const Language lang = I18n::GetLanguage();
    if (lang == Language::EnUS) {
        if (notification_total_count_ == 0) {
            return L"Do not disturb on";
        }
        if (notification_total_count_ == 1) {
            return L"Do not disturb on \u00B7 1 notification";
        }
        return std::format(L"Do not disturb on \u00B7 {} notifications", notification_total_count_);
    }
    std::wstring line = (notification_total_count_ == 0)
        ? L"勿扰模式已开启"
        : std::format(L"勿扰模式已开启 \u00B7 {} 条通知", notification_total_count_);
    return (lang == Language::ZhTW) ? I18n::ToTraditionalUiString(std::move(line)) : line;
}

std::wstring StatusAreaStripView::FormatPrivacyTooltip(os::PrivacyCapability cap) const {
    const Language lang = I18n::GetLanguage();
    const auto& apps = privacy_usage_snapshot_.ActiveApps(cap);

    std::wstring app_list;
    const size_t show_n = (std::min)(apps.size(), static_cast<size_t>(3));
    for (size_t i = 0; i < show_n; ++i) {
        if (i > 0) {
            app_list += (lang == Language::EnUS) ? L", " : L"、";
        }
        app_list += apps[i].display_name;
    }
    if (apps.size() > show_n) {
        app_list += (lang == Language::EnUS)
                        ? std::format(L" +{} more", apps.size() - show_n)
                        : std::format(L" 等 {} 个应用", apps.size());
    }

    const bool mic_muted =
        (cap == os::PrivacyCapability::Microphone && audio_snapshot_.has_capture_endpoint &&
         audio_snapshot_.is_mic_muted);

    std::wstring line;
    if (lang == Language::EnUS) {
        const wchar_t* cap_en =
            (cap == os::PrivacyCapability::Microphone)
                ? L"Microphone"
                : ((cap == os::PrivacyCapability::Camera) ? L"Camera" : L"Location");
        if (app_list.empty()) {
            line = std::format(L"{} is in use", cap_en);
        } else {
            line = std::format(L"{} in use by: {}", cap_en, app_list);
        }
        if (mic_muted) {
            line += L" (Muted)";
        }
        return line;
    }

    const wchar_t* cap_zh =
        (cap == os::PrivacyCapability::Microphone)
            ? L"麦克风"
            : ((cap == os::PrivacyCapability::Camera) ? L"摄像头" : L"位置");
    if (app_list.empty()) {
        line = std::format(L"{}正在使用中", cap_zh);
    } else {
        line = std::format(L"{}正在使用：{}", cap_zh, app_list);
    }
    if (mic_muted) {
        line += L"（已静音）";
    }
    return (lang == Language::ZhTW) ? I18n::ToTraditionalUiString(std::move(line)) : line;
}

std::wstring StatusAreaStripView::FormatClockHoverTooltip() const {
    std::wstring out = full_clock_tooltip_;
    const Language lang = I18n::GetLanguage();

    if (notification_dnd_active_) {
        const std::wstring line = FormatDndTooltip();
        if (!out.empty()) {
            out.push_back(L'\n');
        }
        out.append(line);
    } else if (notification_unread_count_ > 0) {
        std::wstring line;
        if (lang == Language::EnUS) {
            line = (notification_unread_count_ == 1)
                ? L"1 unread notification"
                : std::format(L"{} unread notifications", notification_unread_count_);
        } else {
            line = std::format(L"{} 条未读通知", notification_unread_count_);
            if (lang == Language::ZhTW) {
                line = I18n::ToTraditionalUiString(std::move(line));
            }
        }
        if (!out.empty()) {
            out.push_back(L'\n');
        }
        out.append(line);
    }
    return out;
}

std::wstring StatusAreaStripView::FormatImeTooltip(
    bool ime_is_chinese,
    Language lang) {
    if (lang == Language::EnUS) {
        return ime_is_chinese ? L"Chinese Input Mode (Click to switch)"
                              : L"English Input Mode (Click to switch)";
    }
    const std::wstring_view zh = ime_is_chinese ? L"中文输入模式 (点击切换)"
                                                : L"英文输入模式 (点击切换)";
    return std::wstring((lang == Language::ZhTW) ? I18n::InternTraditionalUi(zh) : zh);
}

void StatusAreaStripView::SetSnapshotsForTesting(
    const os::RadioNetworkSnapshot& net,
    const os::AudioEndpointSnapshot& audio,
    bool has_battery,
    uint8_t battery_percent,
    bool battery_charging,
    bool ime_is_chinese) {
    net_snapshot_ = net;
    audio_snapshot_ = audio;
    battery_snapshot_ = {};
    if (has_battery) {
        battery_snapshot_.has_battery = true;
        battery_snapshot_.percent = (std::min<uint8_t>)(100u, battery_percent);
        battery_snapshot_.ac_online = battery_charging;
        battery_snapshot_.is_charging = battery_charging;
        battery_snapshot_.is_critical = !battery_charging && (battery_snapshot_.percent <= 10u);
        battery_snapshot_.is_low = !battery_charging && (battery_snapshot_.percent <= 20u);
        battery_snapshot_.visual_state =
            battery_charging ? os::BatteryVisualState::Charging
            : battery_snapshot_.is_critical ? os::BatteryVisualState::DischargingCritical
            : battery_snapshot_.is_low ? os::BatteryVisualState::DischargingLow
                                       : os::BatteryVisualState::DischargingNormal;
    }
    ime_slot_mode_ = ImeSlotMode::ChineseIme;
    ime_is_chinese_ = ime_is_chinese;
    RefreshClockText();
    RecalculateSlotRects();
}

// ============================================================================
// Hardware & Time Refresh
// ============================================================================

void StatusAreaStripView::RefreshStatusSnapshots() {
    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();
    const auto prev_net_glyph = ResolveNetworkGlyph();
    const auto prev_vol_glyph = ResolveVolumeGlyph();
    const bool prev_mic_muted =
        audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;

    if (ctx_.radioService) {
        net_snapshot_ = ctx_.radioService->GetSnapshot();
    }
    if (ctx_.audioService) {
        audio_snapshot_ = ctx_.audioService->GetSnapshot();
    } else {
        audio_snapshot_.has_available_endpoint = true;
        audio_snapshot_.volume_percent = 50;
        audio_snapshot_.is_muted = false;
    }

    RefreshBatteryState();
    (void)RefreshImeState(false);
    const ClockRefreshResult clock_res = RefreshClockText();
    RecalculateSlotRects();

    const bool width_changed =
        (std::abs(GetBaseWidthWithoutPinnedTrayDip() - prev_base_w) > 0.5f ||
         std::abs(GetPreferredWidthDip() - prev_pref_w) > 0.5f);
    if (width_changed && preferred_width_changed_cb_) {
        preferred_width_changed_cb_();
    }

    const bool cur_mic_muted =
        audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;
    const bool mic_privacy_glyph_changed =
        (cur_mic_muted != prev_mic_muted) &&
        privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Microphone);

    if (width_changed) {
        Invalidate();
        return;
    }

    if (mic_privacy_glyph_changed) {
        InvalidateZone(HitZone::PrivacyMicrophone);
    }
    if (ResolveNetworkGlyph() != prev_net_glyph) {
        InvalidateLocalRect(net_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : net_icon_rect_dip_);
    }
    if (ResolveVolumeGlyph() != prev_vol_glyph) {
        InvalidateLocalRect(vol_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : vol_icon_rect_dip_);
    }
    if (clock_res.text_changed) {
        InvalidateClockRect();
    }
}

void StatusAreaStripView::ApplySystemStatusSnapshots(
    const os::RadioNetworkSnapshot& net,
    const os::AudioEndpointSnapshot& audio,
    const os::BatteryStatusSnapshot* battery,
    bool notify_width_change) {
    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();
    const auto prev_net_glyph = ResolveNetworkGlyph();
    const auto prev_vol_glyph = ResolveVolumeGlyph();
    const bool prev_mic_muted =
        audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;
    const os::BatteryStatusSnapshot prev_bat = battery_snapshot_;

    net_snapshot_ = net;
    audio_snapshot_ = audio;
    if (battery != nullptr) {
        battery_snapshot_ = *battery;
    }

    const bool bat_changed = (battery != nullptr) && (battery_snapshot_ != prev_bat);
    const bool bat_presence_changed =
        (battery != nullptr) && (battery_snapshot_.has_battery != prev_bat.has_battery);
    if (bat_presence_changed) {
        RecalculateSlotRects();
    }

    const bool width_changed =
        bat_presence_changed ||
        (std::abs(GetBaseWidthWithoutPinnedTrayDip() - prev_base_w) > 0.5f ||
         std::abs(GetPreferredWidthDip() - prev_pref_w) > 0.5f);
    if (width_changed) {
        Invalidate();
        if (notify_width_change && preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
        return;
    }

    const bool cur_mic_muted =
        audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;
    if ((cur_mic_muted != prev_mic_muted) &&
        privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Microphone)) {
        InvalidateZone(HitZone::PrivacyMicrophone);
    }
    if (ResolveNetworkGlyph() != prev_net_glyph) {
        InvalidateLocalRect(net_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : net_icon_rect_dip_);
    }
    if (ResolveVolumeGlyph() != prev_vol_glyph) {
        InvalidateLocalRect(vol_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : vol_icon_rect_dip_);
    }
    if (bat_changed) {
        InvalidateLocalRect(bat_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : bat_icon_rect_dip_);
    }
}

void StatusAreaStripView::ApplyAudioSnapshot(const os::AudioEndpointSnapshot& audio) {
    const auto prev_vol_glyph = ResolveVolumeGlyph();
    const bool prev_mic_muted =
        audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;

    audio_snapshot_ = audio;

    const bool cur_mic_muted =
        audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;
    if ((cur_mic_muted != prev_mic_muted) &&
        privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Microphone)) {
        InvalidateZone(HitZone::PrivacyMicrophone);
    }
    if (ResolveVolumeGlyph() != prev_vol_glyph) {
        InvalidateLocalRect(vol_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : vol_icon_rect_dip_);
    }
}

bool StatusAreaStripView::ApplyBatterySnapshot(
    const os::BatteryStatusSnapshot& battery,
    bool notify_width_change) noexcept {
    const os::BatteryStatusSnapshot prev_bat = battery_snapshot_;
    battery_snapshot_ = battery;
    const bool presence_changed = (battery_snapshot_.has_battery != prev_bat.has_battery);
    if (presence_changed) {
        RecalculateSlotRects();
        Invalidate();
        if (notify_width_change && preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
            return true;
        }
        return true;
    }
    if (battery_snapshot_ != prev_bat) {
        InvalidateLocalRect(
            bat_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : bat_icon_rect_dip_);
        return true;
    }
    return false;
}

bool StatusAreaStripView::ApplyImeSnapshot(
    const ImeStateSnapshot& snapshot,
    bool notify_width_change) noexcept {
    const ImeSlotMode prev_mode = ime_slot_mode_;
    const bool prev_state = ime_is_chinese_;
    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();

    ime_slot_mode_ = snapshot.mode;
    ime_is_chinese_ = snapshot.is_chinese;

    const bool mode_changed = (ime_slot_mode_ != prev_mode);
    const bool visual_changed = mode_changed || (ime_is_chinese_ != prev_state);

    if (mode_changed) {
        if (ime_slot_mode_ == ImeSlotMode::Hidden && hovered_zone_ == HitZone::ImeIndicator) {
            hovered_zone_ = HitZone::None;
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }
        RecalculateSlotRects();
        Invalidate();
        if (notify_width_change &&
            (std::abs(GetBaseWidthWithoutPinnedTrayDip() - prev_base_w) > 0.5f ||
             std::abs(GetPreferredWidthDip() - prev_pref_w) > 0.5f) &&
            preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
            return true;
        }
        return true;
    }

    if (visual_changed) {
        if (ime_rect_dip_.IsEmpty()) {
            Invalidate();
        } else {
            InvalidateLocalRect(ime_rect_dip_);
        }
        return true;
    }
    return false;
}

bool StatusAreaStripView::RefreshBatteryState() noexcept {
    if (!is_primary_monitor_) {
        return false;
    }

    const os::BatteryStatusSnapshot next_bat = os::PowerAndSession::QueryBatteryStatus();
    const bool changed = ApplyBatterySnapshot(next_bat, /*notify_width_change=*/true);
    if (changed && battery_state_changed_cb_) {
        battery_state_changed_cb_(battery_snapshot_);
    }
    return changed;
}

bool StatusAreaStripView::RefreshImeState(bool notify_width_change) noexcept {
    if (!is_primary_monitor_) {
        return false;
    }

    const ImeSlotMode prev_mode = ime_slot_mode_;
    const bool prev_state = ime_is_chinese_;
    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();

    DWORD focus_tid = 0;
    const HWND target_hwnd = ResolveForegroundFocusWindow(&focus_tid);
    HKL hkl = ::GetKeyboardLayout(focus_tid);
    if (hkl == nullptr && focus_tid != 0) {
        hkl = ::GetKeyboardLayout(0);
    }

    const LANGID hkl_lang = (hkl != nullptr) ? LOWORD(reinterpret_cast<ULONG_PTR>(hkl)) : 0u;
    const TsfKeyboardProfileSummary tsf = QueryTsfKeyboardProfileSummary(hkl_lang);

    if (!ResolveIsChineseIme(hkl, tsf)) {
        ime_is_chinese_ = false;
        int distinct_layout_count = 0;
        std::array<HKL, 16> hkls{};
        const int raw_count = ::GetKeyboardLayoutList(static_cast<int>(hkls.size()), hkls.data());
        if (tsf.valid) {
            distinct_layout_count = tsf.enabled_profile_count;
            for (int i = 0; i < raw_count; ++i) {
                if (!IsLegacyImmHkl(hkls[i])) {
                    continue;
                }
                bool duplicate = false;
                for (int j = 0; j < i; ++j) {
                    if (hkls[j] == hkls[i]) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate && !tsf.HasEnabledHkl(hkls[i])) {
                    ++distinct_layout_count;
                }
            }
        } else {
            for (int i = 0; i < raw_count; ++i) {
                if (hkls[i] == nullptr) {
                    continue;
                }
                bool duplicate = false;
                for (int j = 0; j < i; ++j) {
                    if (hkls[j] == hkls[i]) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    ++distinct_layout_count;
                }
            }
        }
        ime_slot_mode_ = (distinct_layout_count >= 2)
                             ? ImeSlotMode::EnglishKeyboard
                             : ImeSlotMode::Hidden;
    } else {
        ime_slot_mode_ = ImeSlotMode::ChineseIme;
        const bool fallback_chinese = (prev_mode == ImeSlotMode::ChineseIme) ? prev_state : false;
        bool resolved_chinese = false;

        if ((::GetKeyState(VK_CAPITAL) & 0x0001) != 0) {
            resolved_chinese = false;
        } else if (target_hwnd != nullptr && ::IsWindow(target_hwnd) && !::IsHungAppWindow(target_hwnd)) {
            const HWND ime_hwnd = ::ImmGetDefaultIMEWnd(target_hwnd);
            if (ime_hwnd != nullptr && ::IsWindow(ime_hwnd) && !::IsHungAppWindow(ime_hwnd)) {
                LRESULT open_status = 0;
                LRESULT conv_mode = 0;
                const bool ok_open = os::uiaccess::SendImeControlWithFallback(
                    ime_hwnd,
                    IMC_GETOPENSTATUS,
                    0,
                    40,
                    &open_status);
                const bool ok_conv = os::uiaccess::SendImeControlWithFallback(
                    ime_hwnd,
                    IMC_GETCONVERSIONMODE,
                    0,
                    40,
                    &conv_mode);

                if (ok_open && ok_conv) {
                    resolved_chinese = (open_status != 0) && ((conv_mode & IME_CMODE_NATIVE) != 0);
                } else if (ok_open != 0) {
                    resolved_chinese = (open_status != 0);
                } else {
                    resolved_chinese = fallback_chinese;
                }
            } else {
                resolved_chinese = fallback_chinese;
            }
        } else {
            resolved_chinese = fallback_chinese;
        }

        ime_is_chinese_ = resolved_chinese;
    }

    const bool mode_changed = (ime_slot_mode_ != prev_mode);
    const bool visual_changed = mode_changed || (ime_is_chinese_ != prev_state);

    if (mode_changed) {
        if (ime_slot_mode_ == ImeSlotMode::Hidden && hovered_zone_ == HitZone::ImeIndicator) {
            hovered_zone_ = HitZone::None;
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }
        RecalculateSlotRects();
        if (notify_width_change &&
            (std::abs(GetBaseWidthWithoutPinnedTrayDip() - prev_base_w) > 0.5f ||
             std::abs(GetPreferredWidthDip() - prev_pref_w) > 0.5f) &&
            preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
    }

    if (visual_changed) {
        if (mode_changed || ime_rect_dip_.IsEmpty()) {
            Invalidate();
        } else {
            InvalidateLocalRect(ime_rect_dip_);
        }
        if (ime_state_changed_cb_) {
            ime_state_changed_cb_(GetImeSnapshot());
        }
        return true;
    }
    return false;
}

StatusAreaStripView::ClockRefreshResult StatusAreaStripView::RefreshClockText(
    bool notify_width_change) noexcept {
    ClockRefreshResult res{};
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const Language cur_lang = I18n::GetLanguage();
    const bool effective_seconds = IsClockShowingSecondsEffective();

    const bool date_key_changed =
        cached_year_ != st.wYear ||
        cached_month_ != st.wMonth ||
        cached_day_ != st.wDay ||
        cached_clock_lang_ != cur_lang ||
        cached_date_format_ != clock_date_format_ ||
        cached_date_pad_zero_ != clock_date_pad_zero_ ||
        date_text_.empty();
    const bool minute_key_changed =
        date_key_changed ||
        cached_hour_ != st.wHour ||
        cached_minute_ != st.wMinute;
    const bool second_key_changed =
        cached_show_seconds_ != effective_seconds ||
        (effective_seconds && cached_second_ != st.wSecond);

    if (!minute_key_changed && !second_key_changed && !time_text_.empty()) {
        return res;
    }

    res.minute_changed = minute_key_changed;

    cached_year_ = st.wYear;
    cached_month_ = st.wMonth;
    cached_day_ = st.wDay;
    cached_hour_ = st.wHour;
    cached_minute_ = st.wMinute;
    cached_second_ = st.wSecond;
    cached_show_seconds_ = effective_seconds;
    cached_date_format_ = clock_date_format_;
    cached_date_pad_zero_ = clock_date_pad_zero_;
    cached_clock_lang_ = cur_lang;

    wchar_t time_buf[16]{};
    wchar_t sec_buf[8]{};
    if (effective_seconds) {
        std::swprintf(time_buf, std::size(time_buf), L"%02u:%02u:", st.wHour, st.wMinute);
        std::swprintf(sec_buf, std::size(sec_buf), L"%02u", st.wSecond);
    } else {
        std::swprintf(time_buf, std::size(time_buf), L"%02u:%02u", st.wHour, st.wMinute);
    }
    if (time_text_ != time_buf) {
        time_text_ = time_buf;
        res.text_changed = true;
    }
    if (time_seconds_text_ != sec_buf) {
        time_seconds_text_ = sec_buf;
        res.text_changed = true;
    }

    if (date_key_changed) {
        std::wstring new_date = FormatClockDate(st, clock_date_format_, clock_date_pad_zero_, cur_lang);
        if (date_text_ != new_date) {
            date_text_ = std::move(new_date);
            res.text_changed = true;
        }
        full_clock_tooltip_ = FormatClockTooltip(st, cur_lang);

        if (RefreshClockMetrics(notify_width_change)) {
            res.width_changed = true;
        }
    }

    return res;
}

bool StatusAreaStripView::RefreshClockMetrics(bool notify_width_change) noexcept {
    const float prev_base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float prev_pref_w = GetPreferredWidthDip();
    RecomputeClockWidthDip();
    if (std::abs(GetBaseWidthWithoutPinnedTrayDip() - prev_base_w) > 0.5f ||
        std::abs(GetPreferredWidthDip() - prev_pref_w) > 0.5f) {
        RecalculateSlotRects();
        if (notify_width_change && preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
        return true;
    }
    return false;
}

void StatusAreaStripView::InvalidateClockRect() noexcept {
    if (!clock_rect_dip_.IsEmpty()) {
        InvalidateLocalRect(clock_rect_dip_);
    } else {
        Invalidate();
    }
}

RectF StatusAreaStripView::GetHitZoneLocalRectDip(
    HitZone zone,
    std::optional<size_t> tray_idx) const noexcept {
    switch (zone) {
        case HitZone::Chevron:
            return chevron_rect_dip_;
        case HitZone::PinnedTrayIcon:
            if (tray_idx.has_value() && *tray_idx < pinned_tray_rects_dip_.size()) {
                return pinned_tray_rects_dip_[*tray_idx];
            }
            return pinned_tray_strip_rect_dip_;
        case HitZone::PrivacyLocation:
            return privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Location)];
        case HitZone::PrivacyMicrophone:
            return privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Microphone)];
        case HitZone::PrivacyCamera:
            return privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Camera)];
        case HitZone::TouchKeyboard:
            return touch_kbd_rect_dip_;
        case HitZone::DndIndicator:
            return dnd_rect_dip_;
        case HitZone::ImeIndicator:
            return ime_rect_dip_;
        case HitZone::SystemPill:
            return system_pill_rect_dip_;
        case HitZone::ClockBox:
            return clock_rect_dip_;
        case HitZone::ShowDesktopSlice:
            return show_desktop_rect_dip_;
        case HitZone::None:
        default:
            return {};
    }
}

void StatusAreaStripView::InvalidateZone(
    HitZone zone,
    std::optional<size_t> tray_idx) noexcept {
    const RectF rc = GetHitZoneLocalRectDip(zone, tray_idx);
    if (!rc.IsEmpty()) {
        InvalidateLocalRect(rc);
    }
}

RectF StatusAreaStripView::GetUnreadDotLocalRectDip(bool is_compact) const noexcept {
    const RectF local = GetLocalBounds();
    if (local.Width() < 8.0f || local.Height() < 10.0f) {
        return {};
    }
    const float r = is_compact
        ? kCompactNotificationUnreadDotRadiusDip
        : kNotificationUnreadDotRadiusDip;
    const float cx = local.right - 5.25f;
    const float cy = is_compact ? 6.5f : 9.0f;
    const float pad = r + 2.0f;
    return RectF{cx - pad, cy - pad, cx + pad, cy + pad};
}

bool StatusAreaStripView::TickTimers(float delta_ms) {
    bool visual_changed = false;

    if (volume_wheel_overlay_timer_ms_ > 0.0f) {
        volume_wheel_overlay_timer_ms_ = (std::max)(0.0f, volume_wheel_overlay_timer_ms_ - delta_ms);
        if (volume_wheel_overlay_timer_ms_ <= 0.0f) {
            InvalidateLocalRect(
                vol_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : vol_icon_rect_dip_);
            visual_changed = true;
        }
    }

    if (hovered_zone_ == HitZone::PinnedTrayIcon &&
        hovered_tray_index_.has_value() &&
        *hovered_tray_index_ < pinned_tray_entries_.size() &&
        !tray_hover_dispatched_) {
        const uint64_t now_ms = ::GetTickCount64();
        const bool popup_menu_active =
            tray_popup_active_query_cb_ ? tray_popup_active_query_cb_() : IsNativePopupMenuActive();
        const bool suppress_tray_hover =
            (last_tray_click_tick_ms_ != 0 && (now_ms - last_tray_click_tick_ms_) < 600) ||
            popup_menu_active;
        if (suppress_tray_hover) {
            tray_hover_elapsed_ms_ = 0.0f;
        } else {
            tray_hover_elapsed_ms_ += delta_ms;
            if (tray_hover_elapsed_ms_ >= kTrayHoverPreviewDebounceMs) {
                tray_hover_dispatched_ = true;
                POINT screen_pt{};
                if (::GetCursorPos(&screen_pt)) {
                    os::TrayProtocolParser::DispatchMouseCallback(
                        pinned_tray_entries_[*hovered_tray_index_],
                        WM_MOUSEMOVE,
                        PointI{screen_pt.x, screen_pt.y});
                }
            }
        }
    }

    const auto clock_res = RefreshClockText(true);
    if (clock_res.text_changed || clock_res.width_changed) {
        if (clock_res.width_changed) {
            Invalidate();
        } else {
            InvalidateClockRect();
        }
        visual_changed = true;
    }

    return visual_changed;
}

// ============================================================================
// Layout & Geometry
// ============================================================================

float StatusAreaStripView::GetImeSlotWidthDip(bool is_compact) const noexcept {
    switch (ime_slot_mode_) {
        case ImeSlotMode::ChineseIme:
            return is_compact ? kCompactImeWidthDip : kImeWidthDip;
        case ImeSlotMode::EnglishKeyboard:
            return is_compact ? kCompactImeLangCodeWidthDip : kImeLangCodeWidthDip;
        case ImeSlotMode::Hidden:
        default:
            return 0.0f;
    }
}

size_t StatusAreaStripView::ComputeMaxInlinePinnedSlots(float avail_width_dip) noexcept {
    constexpr float kFloatPrecisionEpsDip = 0.01f;
    if (avail_width_dip + kFloatPrecisionEpsDip < kPinnedTrayCellWidthDip) {
        return 0;
    }
    const float step = kPinnedTrayCellWidthDip + kPinnedTrayCellGapDip;
    return 1u + static_cast<size_t>(std::floor(
                    (avail_width_dip + kFloatPrecisionEpsDip - kPinnedTrayCellWidthDip) / step));
}

size_t StatusAreaStripView::ComputeAvailableInlineSlotBudget() const noexcept {
    if (!is_primary_monitor_ || is_half_hidden_mode_) {
        return 0;
    }
    if (max_width_budget_dip_ <= 0.0f) {
        return (std::numeric_limits<size_t>::max)();
    }
    const float base_w = GetBaseWidthWithoutPinnedTrayDip();
    const float avail_block_w = (std::max)(0.0f, max_width_budget_dip_ - base_w);
    return ComputeMaxInlinePinnedSlots(avail_block_w - kSlotGapDip);
}

void StatusAreaStripView::SetMaxWidthBudgetDip(float max_width_dip) noexcept {
    const float clamped = (std::max)(0.0f, max_width_dip);
    if (std::abs(clamped - max_width_budget_dip_) > 0.01f) {
        max_width_budget_dip_ = clamped;
        RecalculateSlotRects();
    }
}

float StatusAreaStripView::GetBaseWidthWithoutPinnedTrayDip() const noexcept {
    const bool compact = is_half_hidden_mode_;
    const float leading_pad = compact ? kCompactLeadingMarginDip : kLeadingMarginDip;
    const float gap = compact ? kCompactSlotGapDip : kSlotGapDip;
    const float trailing_pad = compact ? kCompactTrailingMarginDip : kTrailingMarginDip;
    const float clock_w = compact ? kClockWidthCompactDip : full_clock_width_dip_;

    const int icon_count = battery_snapshot_.has_battery ? 3 : 2;
    const float pill_pad_x = compact ? kCompactSystemPillPadXDip : kSystemPillPadXDip;
    const float pill_cell_w = compact ? kCompactSystemPillIconCellDip : kSystemPillIconCellDip;
    const float bat_cell_w =
        compact ? kCompactBatteryIconCellWidthDip : kBatteryIconCellWidthDip;
    const float pill_icon_gap = compact ? kCompactSystemPillIconGapDip : kSystemPillIconGapDip;
    const float ime_w = GetImeSlotWidthDip(compact);
    const float ime_cluster_w = (ime_w > 0.0f) ? (ime_w + gap) : 0.0f;
    const float dnd_w = GetDndSlotWidthDip(compact);
    const float dnd_cluster_w = (dnd_w > 0.0f) ? (dnd_w + gap) : 0.0f;
    const float touch_kbd_w =
        show_touch_keyboard_button_
            ? (compact ? kCompactTouchKeyboardWidthDip : kTouchKeyboardWidthDip)
            : 0.0f;
    const float touch_kbd_cluster_w = (touch_kbd_w > 0.0f) ? (touch_kbd_w + gap) : 0.0f;
    const float privacy_w = GetPrivacyClusterWidthDip(compact);
    const float privacy_cluster_w = (privacy_w > 0.0f) ? (privacy_w + gap) : 0.0f;
    const float pill_w =
        pill_pad_x * 2.0f +
        2.0f * pill_cell_w +
        (battery_snapshot_.has_battery ? bat_cell_w : 0.0f) +
        static_cast<float>(icon_count - 1) * pill_icon_gap;

    // Tray overflow chevron is strictly primary-monitor + full-height only.
    const float chevron_cluster_w =
        (is_primary_monitor_ && !compact) ? (kChevronWidthDip + gap) : 0.0f;

    return leading_pad + chevron_cluster_w +
           privacy_cluster_w + dnd_cluster_w + touch_kbd_cluster_w + ime_cluster_w + pill_w + gap + clock_w + trailing_pad;
}

float StatusAreaStripView::GetPreferredWidthDip() const noexcept {
    const float base_w = GetBaseWidthWithoutPinnedTrayDip();
    if (!is_primary_monitor_ || is_half_hidden_mode_) {
        return base_w;
    }

    const size_t desired_slots =
        pinned_tray_entries_.size() + (external_tray_drag_active_ ? 1u : 0u);
    const size_t max_slots = ComputeAvailableInlineSlotBudget();
    const size_t tray_slots = (std::min)(desired_slots, max_slots);
    const float pinned_tray_w = ComputePinnedTrayWidthForSlotsDip(tray_slots);

    return base_w + pinned_tray_w;
}

void StatusAreaStripView::Arrange(const RectF& final_rect_dip) {
    ui::Widget::Arrange(final_rect_dip);
    RecalculateSlotRects();
}

void StatusAreaStripView::RecalculateSlotRects() noexcept {
    const RectF local = GetLocalBounds();
    const float w = local.Width();
    const float h = local.Height();
    if (w <= 0.0f || h <= 0.0f) {
        return;
    }

    const bool is_compact = is_half_hidden_mode_ || (h <= 30.0f);
    const float gap = is_compact ? kCompactSlotGapDip : kSlotGapDip;
    const float trailing_pad = is_compact ? kCompactTrailingMarginDip : kTrailingMarginDip;
    const float v_margin = is_compact ? 1.5f : kButtonVerticalMarginDip;
    const float btn_top = v_margin;
    const float btn_bottom = (std::max)(btn_top + 1.0f, h - v_margin);

    // 1. Clock box anchored to the right edge with existing trailing padding
    const float clock_w = is_compact ? kClockWidthCompactDip : full_clock_width_dip_;
    const float clock_right = (std::max)(0.0f, w - trailing_pad);
    const float clock_left = (std::max)(0.0f, clock_right - clock_w);
    clock_rect_dip_ = RectF{clock_left, btn_top, clock_right, btn_bottom};

    // 2. Win11-style Show Desktop slice in full-height mode, reusing the right-edge blank margin
    if (!is_compact && w > clock_right) {
        show_desktop_rect_dip_ = RectF{clock_right, 0.0f, w, h};
    } else {
        show_desktop_rect_dip_ = {};
        if (hovered_zone_ == HitZone::ShowDesktopSlice) {
            hovered_zone_ = HitZone::None;
        }
        if (pressed_zone_ == HitZone::ShowDesktopSlice) {
            pressed_zone_ = HitZone::None;
            ReleaseCaptureIfNoActivePress();
        }
    }

    // 3. System Status Pill (Wi-Fi + Volume + optional Battery) — shown on all monitors
    const int icon_count = battery_snapshot_.has_battery ? 3 : 2;
    const float pill_pad_x = is_compact ? kCompactSystemPillPadXDip : kSystemPillPadXDip;
    const float pill_cell_w = is_compact ? kCompactSystemPillIconCellDip : kSystemPillIconCellDip;
    const float bat_cell_w =
        is_compact ? kCompactBatteryIconCellWidthDip : kBatteryIconCellWidthDip;
    const float pill_icon_gap = is_compact ? kCompactSystemPillIconGapDip : kSystemPillIconGapDip;
    const float ime_w = GetImeSlotWidthDip(is_compact);
    const float pill_w =
        pill_pad_x * 2.0f +
        2.0f * pill_cell_w +
        (battery_snapshot_.has_battery ? bat_cell_w : 0.0f) +
        static_cast<float>(icon_count - 1) * pill_icon_gap;
    const float pill_right = (std::max)(0.0f, clock_left - gap);
    const float pill_left = (std::max)(0.0f, pill_right - pill_w);
    system_pill_rect_dip_ = RectF{pill_left, btn_top, pill_right, btn_bottom};

    const float inner_left = system_pill_rect_dip_.left + pill_pad_x;
    net_icon_rect_dip_ = RectF{
        inner_left,
        btn_top,
        inner_left + pill_cell_w,
        btn_bottom,
    };
    vol_icon_rect_dip_ = RectF{
        net_icon_rect_dip_.right + pill_icon_gap,
        btn_top,
        net_icon_rect_dip_.right + pill_icon_gap + pill_cell_w,
        btn_bottom,
    };
    if (battery_snapshot_.has_battery) {
        bat_icon_rect_dip_ = RectF{
            vol_icon_rect_dip_.right + pill_icon_gap,
            btn_top,
            vol_icon_rect_dip_.right + pill_icon_gap + bat_cell_w,
            btn_bottom,
        };
    } else {
        bat_icon_rect_dip_ = {};
    }

    // 4. Win11-aligned IME / Input Indicator ('中'/'英' or 'ENG', hidden on single non-IME layout)
    float tray_right = (std::max)(0.0f, pill_left - gap);
    if (ime_w > 0.0f) {
        const float ime_right = tray_right;
        const float ime_left = (std::max)(0.0f, ime_right - ime_w);
        ime_rect_dip_ = RectF{ime_left, btn_top, ime_right, btn_bottom};
        tray_right = (std::max)(0.0f, ime_left - gap);
    } else {
        ime_rect_dip_ = {};
    }

    // 4b. Touch Keyboard button (kept adjacent to IME; shown automatically when no physical keyboard is attached)
    if (show_touch_keyboard_button_) {
        const float touch_kbd_w =
            is_compact ? kCompactTouchKeyboardWidthDip : kTouchKeyboardWidthDip;
        const float tk_right = tray_right;
        const float tk_left = (std::max)(0.0f, tk_right - touch_kbd_w);
        touch_kbd_rect_dip_ = RectF{tk_left, btn_top, tk_right, btn_bottom};
        tray_right = (std::max)(0.0f, tk_left - gap);
    } else {
        touch_kbd_rect_dip_ = {};
    }

    // 4c. Do Not Disturb moon indicator (shown only when DND is active; sits left of [TouchKbd?][IME?])
    const float dnd_w = GetDndSlotWidthDip(is_compact);
    if (dnd_w > 0.0f) {
        const float dnd_right = tray_right;
        const float dnd_left = (std::max)(0.0f, dnd_right - dnd_w);
        dnd_rect_dip_ = RectF{dnd_left, btn_top, dnd_right, btn_bottom};
        tray_right = (std::max)(0.0f, dnd_left - gap);
    } else {
        dnd_rect_dip_ = {};
    }

    // 4d. Real-time Privacy Usage Indicators (Location / Camera / Microphone — width 0 when idle)
    privacy_rects_dip_.fill({});
    const float priv_cell_w =
        is_compact ? kCompactPrivacyIndicatorCellWidthDip : kPrivacyIndicatorCellWidthDip;
    const float priv_cell_gap =
        is_compact ? kCompactPrivacyIndicatorCellGapDip : kPrivacyIndicatorCellGapDip;
    const std::array<os::PrivacyCapability, 3> kOrderRightToLeft = {
        os::PrivacyCapability::Microphone,
        os::PrivacyCapability::Camera,
        os::PrivacyCapability::Location,
    };
    bool any_privacy_placed = false;
    for (const os::PrivacyCapability cap : kOrderRightToLeft) {
        if (!privacy_usage_snapshot_.IsActive(cap)) {
            continue;
        }
        const float cell_right = any_privacy_placed
                                     ? (std::max)(0.0f, tray_right - priv_cell_gap)
                                     : tray_right;
        const float cell_left = (std::max)(0.0f, cell_right - priv_cell_w);
        privacy_rects_dip_[static_cast<size_t>(cap)] =
            RectF{cell_left, btn_top, cell_right, btn_bottom};
        tray_right = cell_left;
        any_privacy_placed = true;
    }
    if (any_privacy_placed) {
        tray_right = (std::max)(0.0f, tray_right - gap);
    }

    // 5. Inline Pinned Tray Icons & 6. Tray Overflow Chevron ('^') — primary monitor + full-height only
    pinned_tray_rects_dip_.clear();
    if (!is_primary_monitor_ || is_compact) {
        pinned_tray_strip_rect_dip_ = {};
        chevron_rect_dip_ = {};
        chevron_anchor_rect_dip_ = {};
        return;
    }

    // Reserve chevron space on the left before allocating inline pinned tray slots
    // so excess pinned icons never overwrite right-side controls or collapse the '^' chevron.
    const float min_strip_left = kLeadingMarginDip + kChevronWidthDip + gap;
    const float avail_tray_w = (std::max)(0.0f, tray_right - min_strip_left);
    const size_t max_inline_slots = ComputeMaxInlinePinnedSlots(avail_tray_w);
    const size_t n = pinned_tray_entries_.size();
    const bool show_drop_slot = external_tray_drag_active_ && (max_inline_slots > 0);
    const size_t max_visible_entries =
        show_drop_slot ? (max_inline_slots - 1u) : max_inline_slots;
    const size_t visible_n = (std::min)(n, max_visible_entries);
    const size_t total_slots = visible_n + (show_drop_slot ? 1u : 0u);

    if (show_drop_slot && external_drop_insert_index_ > visible_n) {
        external_drop_insert_index_ = visible_n;
    }

    if (total_slots > 0) {
        const float strip_w =
            static_cast<float>(total_slots) * kPinnedTrayCellWidthDip +
            static_cast<float>(total_slots - 1u) * kPinnedTrayCellGapDip;
        const float strip_left = (std::max)(min_strip_left, tray_right - strip_w);
        pinned_tray_strip_rect_dip_ = RectF{strip_left, btn_top, tray_right, btn_bottom};

        pinned_tray_rects_dip_.reserve(visible_n);
        size_t visual_slot = 0;
        for (size_t i = 0; i < visible_n; ++i) {
            if (show_drop_slot && visual_slot == external_drop_insert_index_) {
                ++visual_slot; // Leave visual gap for the incoming dragged icon
            }
            const float cx =
                strip_left +
                static_cast<float>(visual_slot) * (kPinnedTrayCellWidthDip + kPinnedTrayCellGapDip);
            pinned_tray_rects_dip_.push_back(
                RectF::FromXYWH(cx, btn_top, kPinnedTrayCellWidthDip, btn_bottom - btn_top));
            ++visual_slot;
        }
        tray_right = (std::max)(0.0f, strip_left - gap);
    } else {
        pinned_tray_strip_rect_dip_ = RectF{tray_right, btn_top, tray_right, btn_bottom};
    }

    if (hovered_tray_index_.has_value() && *hovered_tray_index_ >= pinned_tray_rects_dip_.size()) {
        hovered_tray_index_.reset();
        if (hovered_zone_ == HitZone::PinnedTrayIcon) {
            hovered_zone_ = HitZone::None;
        }
    }
    if (!is_dragging_pinned_tray_ && pressed_tray_index_.has_value() &&
        *pressed_tray_index_ >= pinned_tray_rects_dip_.size()) {
        pressed_tray_index_.reset();
        if (pressed_zone_ == HitZone::PinnedTrayIcon) {
            pressed_zone_ = HitZone::None;
        }
        ReleaseCaptureIfNoActivePress();
    }
    if (middle_pressed_tray_index_.has_value() &&
        *middle_pressed_tray_index_ >= pinned_tray_rects_dip_.size()) {
        middle_pressed_tray_index_.reset();
        if (middle_pressed_zone_ == HitZone::PinnedTrayIcon) {
            middle_pressed_zone_ = HitZone::None;
        }
        ReleaseCaptureIfNoActivePress();
    }
    if (right_pressed_tray_index_.has_value() &&
        *right_pressed_tray_index_ >= pinned_tray_rects_dip_.size()) {
        right_pressed_tray_index_.reset();
        if (right_pressed_zone_ == HitZone::PinnedTrayIcon) {
            right_pressed_zone_ = HitZone::None;
        }
        ReleaseCaptureIfNoActivePress();
    }

    // 6. Tray Overflow Chevron ('^') — visible in full (48 DIP) mode only
    const float chev_right = tray_right;
    const float chev_left = (std::max)(0.0f, chev_right - kChevronWidthDip);
    chevron_anchor_rect_dip_ = RectF{chev_left, btn_top, chev_right, btn_bottom};
    chevron_rect_dip_ = chevron_anchor_rect_dip_;
}

RectI StatusAreaStripView::LocalDipToScreenPx(const RectF& local_rc_dip) const noexcept {
    const uint32_t dpi = GetHost() ? GetHost()->GetDpi()
                                   : os::Win32Window::GetDpiForWindowSafe(host_hwnd_);
    const PointF win_tl = LocalToWindow(PointF{local_rc_dip.left, local_rc_dip.top});
    const PointF win_br = LocalToWindow(PointF{local_rc_dip.right, local_rc_dip.bottom});

    POINT pt_tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT pt_br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};

    if (host_hwnd_ && ::IsWindow(host_hwnd_)) {
        ::ClientToScreen(host_hwnd_, &pt_tl);
        ::ClientToScreen(host_hwnd_, &pt_br);
    }
    return RectI{pt_tl.x, pt_tl.y, pt_br.x, pt_br.y};
}

RectI StatusAreaStripView::GetChevronScreenRect() const noexcept {
    const RectF& src = !chevron_rect_dip_.IsEmpty() ? chevron_rect_dip_ : chevron_anchor_rect_dip_;
    RectI rc = LocalDipToScreenPx(src);
    if (rc.Height() < 16) {
        rc.top = rc.bottom - (std::max)(24, rc.Width());
    }
    return rc;
}

RectI StatusAreaStripView::GetSystemPillScreenRect() const noexcept {
    return LocalDipToScreenPx(system_pill_rect_dip_);
}

RectI StatusAreaStripView::GetClockScreenRect() const noexcept {
    return LocalDipToScreenPx(clock_rect_dip_);
}

void StatusAreaStripView::CollectUiaControls(
    std::vector<TaskbarUiaControlInfo>& out,
    uint32_t id_base) const {
    if (!IsVisible() || !host_hwnd_ || !::IsWindowVisible(host_hwnd_)) {
        return;
    }

    auto append_local = [&](uint32_t offset,
                            std::wstring name,
                            std::wstring automation_id,
                            const RectF& local_rc_dip) {
        if (local_rc_dip.IsEmpty()) {
            return;
        }
        const RectI screen_rc = LocalDipToScreenPx(local_rc_dip);
        if (screen_rc.IsEmpty()) {
            return;
        }
        TaskbarUiaControlInfo info{};
        info.runtime_id = id_base + offset;
        info.name = std::move(name);
        info.automation_id = std::move(automation_id);
        info.screen_rect_px = screen_rc;
        out.push_back(std::move(info));
    };

    if (is_primary_monitor_ && !is_half_hidden_mode_) {
        if (!chevron_rect_dip_.IsEmpty()) {
            append_local(0u, L"Show Hidden Icons", L"TrayOverflowChevron", chevron_rect_dip_);
        }
        const size_t visible_n = (std::min)(pinned_tray_entries_.size(), pinned_tray_rects_dip_.size());
        for (size_t i = 0; i < visible_n; ++i) {
            std::wstring tip = pinned_tray_entries_[i].tooltip;
            if (tip.empty()) {
                tip = L"System Tray Icon";
            }
            append_local(
                100u + static_cast<uint32_t>(i),
                std::move(tip),
                L"PinnedTrayIcon_" + std::to_wstring(i),
                pinned_tray_rects_dip_[i]);
        }
    }

    static constexpr const wchar_t* kPrivacyNames[os::PrivacyUsageSnapshot::kCapCount] = {
        L"Location",
        L"Camera",
        L"Microphone",
    };
    for (size_t i = 0; i < os::PrivacyUsageSnapshot::kCapCount; ++i) {
        const auto cap = static_cast<os::PrivacyCapability>(i);
        if (privacy_usage_snapshot_.IsActive(cap) && !privacy_rects_dip_[i].IsEmpty()) {
            append_local(
                10u + static_cast<uint32_t>(i),
                kPrivacyNames[i],
                L"PrivacyIndicator_" + std::to_wstring(i),
                privacy_rects_dip_[i]);
        }
    }

    if (show_touch_keyboard_button_ && !touch_kbd_rect_dip_.IsEmpty()) {
        append_local(20u, L"Touch Keyboard", L"TouchKeyboardButton", touch_kbd_rect_dip_);
    }
    if (notification_dnd_active_ && !dnd_rect_dip_.IsEmpty()) {
        append_local(21u, L"Do Not Disturb", L"DndIndicator", dnd_rect_dip_);
    }
    if (ime_slot_mode_ != ImeSlotMode::Hidden && !ime_rect_dip_.IsEmpty()) {
        append_local(22u, L"Input Indicator", L"ImeIndicator", ime_rect_dip_);
    }
    if (!system_pill_rect_dip_.IsEmpty()) {
        append_local(23u, L"System Status", L"SystemStatusPill", system_pill_rect_dip_);
    }
    if (!clock_rect_dip_.IsEmpty()) {
        append_local(24u, L"Clock", L"ClockButton", clock_rect_dip_);
    }
    if (!show_desktop_rect_dip_.IsEmpty()) {
        append_local(25u, L"Show Desktop", L"ShowDesktopButton", show_desktop_rect_dip_);
    }
}

StatusAreaStripView::HitZone StatusAreaStripView::HitTestZone(
    PointF local_pos_dip,
    std::optional<size_t>* out_tray_index,
    PillSubZone* out_pill_sub) const noexcept {
    if (out_tray_index) {
        out_tray_index->reset();
    }
    if (out_pill_sub) {
        *out_pill_sub = PillSubZone::None;
    }

    const RectF local = GetLocalBounds();
    if (local_pos_dip.y < 0.0f || local_pos_dip.y > local.Height()) {
        return HitZone::None;
    }

    if (!show_desktop_rect_dip_.IsEmpty() &&
        local_pos_dip.x >= show_desktop_rect_dip_.left &&
        local_pos_dip.x <= local.Width()) {
        return HitZone::ShowDesktopSlice;
    }
    if (!clock_rect_dip_.IsEmpty() &&
        local_pos_dip.x >= clock_rect_dip_.left &&
        local_pos_dip.x <= (show_desktop_rect_dip_.IsEmpty() ? local.Width() : clock_rect_dip_.right)) {
        return HitZone::ClockBox;
    }
    if (!system_pill_rect_dip_.IsEmpty() &&
        local_pos_dip.x >= system_pill_rect_dip_.left &&
        local_pos_dip.x <= system_pill_rect_dip_.right) {
        if (out_pill_sub) {
            const float mid_net_vol =
                (net_icon_rect_dip_.right + vol_icon_rect_dip_.left) * 0.5f;
            if (local_pos_dip.x <= mid_net_vol) {
                *out_pill_sub = PillSubZone::Network;
            } else if (battery_snapshot_.has_battery && !bat_icon_rect_dip_.IsEmpty()) {
                const float mid_vol_bat =
                    (vol_icon_rect_dip_.right + bat_icon_rect_dip_.left) * 0.5f;
                *out_pill_sub = (local_pos_dip.x <= mid_vol_bat)
                                    ? PillSubZone::Volume
                                    : PillSubZone::Battery;
            } else {
                *out_pill_sub = PillSubZone::Volume;
            }
        }
        return HitZone::SystemPill;
    }
    if (!ime_rect_dip_.IsEmpty() &&
        local_pos_dip.x >= ime_rect_dip_.left &&
        local_pos_dip.x <= ime_rect_dip_.right) {
        return HitZone::ImeIndicator;
    }
    if (!dnd_rect_dip_.IsEmpty() &&
        local_pos_dip.x >= dnd_rect_dip_.left &&
        local_pos_dip.x <= dnd_rect_dip_.right) {
        return HitZone::DndIndicator;
    }
    if (!touch_kbd_rect_dip_.IsEmpty() &&
        local_pos_dip.x >= touch_kbd_rect_dip_.left &&
        local_pos_dip.x <= touch_kbd_rect_dip_.right) {
        return HitZone::TouchKeyboard;
    }
    if (const auto& r = privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Microphone)];
        !r.IsEmpty() && local_pos_dip.x >= r.left && local_pos_dip.x <= r.right) {
        return HitZone::PrivacyMicrophone;
    }
    if (const auto& r = privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Camera)];
        !r.IsEmpty() && local_pos_dip.x >= r.left && local_pos_dip.x <= r.right) {
        return HitZone::PrivacyCamera;
    }
    if (const auto& r = privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Location)];
        !r.IsEmpty() && local_pos_dip.x >= r.left && local_pos_dip.x <= r.right) {
        return HitZone::PrivacyLocation;
    }
    const bool is_compact = is_half_hidden_mode_ || (local.Height() <= 30.0f);
    if (is_primary_monitor_ && !is_compact) {
        for (size_t i = 0; i < pinned_tray_rects_dip_.size(); ++i) {
            if (local_pos_dip.x >= pinned_tray_rects_dip_[i].left &&
                local_pos_dip.x <= pinned_tray_rects_dip_[i].right) {
                if (out_tray_index) {
                    *out_tray_index = i;
                }
                return HitZone::PinnedTrayIcon;
            }
        }
        if (!chevron_rect_dip_.IsEmpty() &&
            local_pos_dip.x >= chevron_rect_dip_.left &&
            local_pos_dip.x <= chevron_rect_dip_.right) {
            return HitZone::Chevron;
        }
    }
    return HitZone::None;
}

size_t StatusAreaStripView::ComputeTrayPinInsertIndex(float local_x_dip) const noexcept {
    const size_t max_slots = ComputeAvailableInlineSlotBudget();
    const size_t max_insert = (max_slots > 0)
                                  ? (std::min)(pinned_tray_entries_.size(), max_slots - 1u)
                                  : 0u;
    if (max_insert == 0) {
        return 0;
    }
    const float strip_left = !pinned_tray_strip_rect_dip_.IsEmpty()
                                 ? pinned_tray_strip_rect_dip_.left
                                 : chevron_anchor_rect_dip_.right + kSlotGapDip;
    const float rel_x = local_x_dip - strip_left;
    if (rel_x <= 0.0f) {
        return 0;
    }
    const float step = kPinnedTrayCellWidthDip + kPinnedTrayCellGapDip;
    const size_t idx = static_cast<size_t>(std::floor((rel_x + step * 0.5f) / step));
    return (std::min)(idx, max_insert);
}

// ============================================================================
// External Drag-to-Pin from TrayOverflowFlyout
// ============================================================================

bool StatusAreaStripView::OnExternalTrayDragOver(
    const os::TrayIconEntry& /*entry*/,
    PointI screen_pt) {
    if (!is_primary_monitor_ || is_half_hidden_mode_ || !host_hwnd_ || !::IsWindow(host_hwnd_) ||
        ComputeAvailableInlineSlotBudget() == 0) {
        OnExternalTrayDragLeave();
        return false;
    }

    RECT host_rc{};
    if (!::GetWindowRect(host_hwnd_, &host_rc)) {
        OnExternalTrayDragLeave();
        return false;
    }

    // Accept drops anywhere along the taskbar vertical band near the right status strip
    const RectI taskbar_band{
        host_rc.left,
        host_rc.top - 10,
        host_rc.right,
        host_rc.bottom + 10,
    };
    if (!taskbar_band.Contains(screen_pt)) {
        OnExternalTrayDragLeave();
        return false;
    }

    const uint32_t dpi = GetHost() ? GetHost()->GetDpi()
                                   : os::Win32Window::GetDpiForWindowSafe(host_hwnd_);
    POINT client_pt{screen_pt.x, screen_pt.y};
    ::ScreenToClient(host_hwnd_, &client_pt);
    const PointF win_dip{PhysicalToDip(client_pt.x, dpi), PhysicalToDip(client_pt.y, dpi)};
    const PointF local_dip = WindowToLocal(win_dip);

    // Accept drop if cursor is within the status strip (with generous 48 DIP left magnetic margin)
    if (local_dip.x < -48.0f || local_dip.x > GetLocalBounds().Width() + 8.0f) {
        OnExternalTrayDragLeave();
        return false;
    }

    const bool was_active = external_tray_drag_active_;
    const size_t prev_idx = external_drop_insert_index_;
    external_tray_drag_active_ = true;
    external_drop_insert_index_ = ComputeTrayPinInsertIndex(local_dip.x);

    if (!was_active || prev_idx != external_drop_insert_index_) {
        RecalculateSlotRects();
        if (!was_active && preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
        Invalidate();
    }
    return true;
}

std::optional<size_t> StatusAreaStripView::OnExternalTrayDragDrop(
    const os::TrayIconEntry& entry,
    PointI screen_pt) {
    const bool over = OnExternalTrayDragOver(entry, screen_pt);
    if (!over) {
        OnExternalTrayDragLeave();
        return std::nullopt;
    }
    const size_t insert_idx = external_drop_insert_index_;
    OnExternalTrayDragLeave();
    return insert_idx;
}

void StatusAreaStripView::OnExternalTrayDragLeave() noexcept {
    if (external_tray_drag_active_) {
        external_tray_drag_active_ = false;
        external_drop_insert_index_ = 0;
        RecalculateSlotRects();
        if (preferred_width_changed_cb_) {
            preferred_width_changed_cb_();
        }
        Invalidate();
    }
}

// ============================================================================
// Painting
// ============================================================================

ID2D1Bitmap1* StatusAreaStripView::ResolvePinnedTrayBitmap(const os::TrayIconEntry& entry) {
    if (!entry.icon_bitmap.IsValid() || !ctx_.renderEngine) {
        return nullptr;
    }

    const uint64_t hash = entry.icon_bitmap.pixel_hash;
    if (hash != 0) {
        auto it = tray_icon_cache_.find(hash);
        if (it != tray_icon_cache_.end() && it->second != nullptr) {
            return it->second.Get();
        }
    }

    auto bmp_res = ctx_.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(entry.icon_bitmap.width),
        static_cast<uint32_t>(entry.icon_bitmap.height),
        static_cast<uint32_t>(entry.icon_bitmap.width) * 4u,
        entry.icon_bitmap.premultiplied_bgra.data());
    if (!bmp_res.IsOk() || !bmp_res.Value()) {
        return nullptr;
    }

    ID2D1Bitmap1* raw_ptr = bmp_res.Value().Get();
    if (hash != 0) {
        if (tray_icon_cache_.size() > 64) {
            tray_icon_cache_.clear();
        }
        tray_icon_cache_[hash] = std::move(bmp_res.Value());
    }
    return raw_ptr;
}

core::FluentIconGlyph StatusAreaStripView::ResolveNetworkGlyph() const noexcept {
    const bool eth_inet =
        net_snapshot_.ethernet_connected && net_snapshot_.ethernet_has_internet;
    const bool wlan_online =
        net_snapshot_.wlan_supported &&
        net_snapshot_.wlan_enabled &&
        net_snapshot_.wlan_connected;
    const bool wlan_inet = wlan_online && net_snapshot_.wlan_has_internet;

    // Windows 11 native taskbar network icon priority:
    // 1. Wired Ethernet with Internet access
    if (eth_inet) {
        return core::FluentIconGlyph::NetworkEthernet;
    }
    // 2. Wi-Fi with Internet access (signal strength bars)
    if (wlan_inet) {
        return core::ResolveWifiSignalGlyph(net_snapshot_.wlan_signal_quality);
    }
    // 3. Connected to a network without Internet access -> Win11 offline globe
    if (net_snapshot_.ethernet_connected || wlan_online) {
        return core::FluentIconGlyph::NetworkOffline;
    }
    // 4. Airplane mode enabled (and no active connection) -> Airplane icon
    if (net_snapshot_.airplane_mode_enabled) {
        return core::FluentIconGlyph::AirplaneMode;
    }
    // 5. Not connected (Wi-Fi on/unconnected, Wi-Fi off, or no cable) -> Win11 offline globe
    return core::FluentIconGlyph::NetworkOffline;
}

core::FluentIconGlyph StatusAreaStripView::ResolveVolumeGlyph() const noexcept {
    if (!audio_snapshot_.has_available_endpoint || audio_snapshot_.is_muted ||
        audio_snapshot_.volume_percent <= 0) {
        return core::FluentIconGlyph::VolumeMute;
    }
    if (audio_snapshot_.volume_percent < 33) {
        return core::FluentIconGlyph::Volume1;
    }
    if (audio_snapshot_.volume_percent < 67) {
        return core::FluentIconGlyph::Volume2;
    }
    return core::FluentIconGlyph::Volume3;
}

core::FluentIconGlyph StatusAreaStripView::ResolveBatteryGlyph() const noexcept {
    return core::ResolveBatteryIconGlyph(battery_snapshot_);
}

core::ThemeBrushRole StatusAreaStripView::ResolveBatteryColorRole() const noexcept {
    return core::ResolveBatteryBrushRole(battery_snapshot_);
}

void StatusAreaStripView::ApplyClockColonSpacing(
    IDWriteTextLayout* layout,
    std::wstring_view text,
    float colon_spacing_dip) {
    if (layout == nullptr || text.empty()) {
        return;
    }

    Microsoft::WRL::ComPtr<IDWriteTextLayout1> layout1;
    if (SUCCEEDED(layout->QueryInterface(IID_PPV_ARGS(&layout1))) && layout1) {
        for (size_t pos = text.find(L':'); pos != std::wstring_view::npos;
             pos = text.find(L':', pos + 1u)) {
            (void)layout1->SetCharacterSpacing(
                colon_spacing_dip,
                colon_spacing_dip,
                0.0f,
                DWRITE_TEXT_RANGE{static_cast<UINT32>(pos), 1u});
        }
    }
}

void StatusAreaStripView::RecomputeClockWidthDip() noexcept {
    if (ctx_.brushFontCache == nullptr) {
        full_clock_width_dip_ = kClockWidthPrimaryDip;
        seconds_slot_width_dip_ = 15.0f;
        return;
    }

    IDWriteTextFormat* clock_fmt = ctx_.brushFontCache->GetOrCreateTextFormat(
        L"",
        12.5f,
        DWRITE_FONT_WEIGHT_REGULAR,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    if (clock_fmt == nullptr) {
        full_clock_width_dip_ = kClockWidthPrimaryDip;
        seconds_slot_width_dip_ = 15.0f;
        return;
    }

    auto measure_colon_time_width = [this, clock_fmt](std::wstring_view sample) -> float {
        auto layout = ctx_.brushFontCache->CreateTextLayout(
            sample,
            clock_fmt,
            240.0f,
            32.0f,
            false);
        if (!layout) {
            return 0.0f;
        }
        ApplyClockColonSpacing(layout.Get(), sample, 0.35f);
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics))) {
            return 0.0f;
        }
        return metrics.widthIncludingTrailingWhitespace;
    };

    // Anchor the two-digit seconds slot to the widest proportional two-digit pair ("88")
    // so ticking seconds never push HH:mm: left or right.
    const float raw_sec_w = ctx_.brushFontCache->MeasureSingleLineWidthDip(L"88", clock_fmt, 240.0f);
    seconds_slot_width_dip_ = (raw_sec_w > 1.0f) ? (std::ceil(raw_sec_w) + 0.5f) : 15.0f;

    const float time_w = show_clock_seconds_
        ? (measure_colon_time_width(L"88:88:") + seconds_slot_width_dip_)
        : measure_colon_time_width(L"88:88");

    std::wstring date_sample = date_text_;
    if (date_sample.empty()) {
        SYSTEMTIME st{};
        ::GetLocalTime(&st);
        date_sample = FormatClockDate(
            st,
            clock_date_format_,
            clock_date_pad_zero_,
            I18n::GetLanguage());
    }
    const float date_w = ctx_.brushFontCache->MeasureSingleLineWidthDip(date_sample, clock_fmt, 240.0f);

    const float content_w = (std::max)(time_w, date_w);
    if (content_w <= 0.5f) {
        full_clock_width_dip_ = kClockWidthPrimaryDip;
        return;
    }
    full_clock_width_dip_ = std::clamp(
        std::ceil(content_w) + kClockHorizontalPadDip,
        kClockMinWidthFullDip,
        kClockMaxWidthFullDip);
}

void StatusAreaStripView::EnsureClockTextLayouts(
    core::BrushAndFontCache* brushes,
    bool is_compact) {
    if (brushes == nullptr || clock_rect_dip_.IsEmpty() || time_text_.empty()) {
        return;
    }

    const float box_w = clock_rect_dip_.Width();
    const float box_h = clock_rect_dip_.Height();

    if (is_compact) {
        IDWriteTextFormat* time_fmt = brushes->GetOrCreateTextFormat(
            L"",
            kCompactClockFontSizeDip,
            DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);
        if (time_fmt == nullptr) {
            return;
        }

        const bool need_rebuild =
            !cached_time_layout_ ||
            !layout_is_compact_ ||
            layout_time_fmt_ != time_fmt ||
            layout_time_key_ != time_text_ ||
            std::fabs(layout_clock_w_ - box_w) > 0.1f ||
            std::fabs(layout_clock_h_ - box_h) > 0.1f;
        if (!need_rebuild) {
            return;
        }

        cached_time_layout_ = brushes->CreateTextLayout(
            time_text_,
            time_fmt,
            box_w,
            box_h,
            false);
        cached_seconds_layout_.Reset();
        cached_date_layout_.Reset();

        if (cached_time_layout_) {
            ApplyClockColonSpacing(cached_time_layout_.Get(), time_text_, 0.30f);
        }

        layout_is_compact_ = true;
        layout_time_fmt_ = time_fmt;
        layout_seconds_fmt_ = nullptr;
        layout_date_fmt_ = nullptr;
        layout_time_key_ = time_text_;
        layout_seconds_key_.clear();
        layout_date_key_.clear();
        layout_clock_w_ = box_w;
        layout_clock_h_ = box_h;
        layout_seconds_slot_w_ = 0.0f;
        return;
    }

    IDWriteTextFormat* clock_fmt = brushes->GetOrCreateTextFormat(
        L"",
        12.5f,
        DWRITE_FONT_WEIGHT_REGULAR,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_TRAILING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    if (clock_fmt == nullptr) {
        return;
    }

    const bool has_seconds = !time_seconds_text_.empty();
    IDWriteTextFormat* sec_fmt = has_seconds
        ? brushes->GetOrCreateTextFormat(
              L"",
              12.5f,
              DWRITE_FONT_WEIGHT_REGULAR,
              DWRITE_FONT_STYLE_NORMAL,
              DWRITE_TEXT_ALIGNMENT_LEADING,
              DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
              DWRITE_WORD_WRAPPING_NO_WRAP)
        : nullptr;

    const float line_w = (std::max)(1.0f, box_w - 10.0f);
    const float sec_slot_w = has_seconds ? (std::min)(seconds_slot_width_dip_, line_w * 0.45f) : 0.0f;
    const float time_line_w = (std::max)(1.0f, line_w - sec_slot_w);
    const float half_h = box_h * 0.5f;
    const float top_line_h = (std::max)(1.0f, half_h - 1.0f);
    const float bot_line_h = (std::max)(1.0f, (box_h - 2.0f) - (half_h - 1.0f));

    const bool geom_changed =
        layout_is_compact_ ||
        layout_time_fmt_ != clock_fmt ||
        layout_seconds_fmt_ != sec_fmt ||
        layout_date_fmt_ != clock_fmt ||
        std::fabs(layout_clock_w_ - box_w) > 0.1f ||
        std::fabs(layout_clock_h_ - box_h) > 0.1f ||
        std::fabs(layout_seconds_slot_w_ - sec_slot_w) > 0.1f;

    if (!cached_time_layout_ || geom_changed || layout_time_key_ != time_text_) {
        cached_time_layout_ = brushes->CreateTextLayout(
            time_text_,
            clock_fmt,
            time_line_w,
            top_line_h,
            false);
        if (cached_time_layout_) {
            ApplyClockColonSpacing(cached_time_layout_.Get(), time_text_, 0.35f);
        }
        layout_time_key_ = time_text_;
    }

    if (has_seconds && sec_fmt != nullptr) {
        if (!cached_seconds_layout_ || geom_changed || layout_seconds_key_ != time_seconds_text_) {
            cached_seconds_layout_ = brushes->CreateTextLayout(
                time_seconds_text_,
                sec_fmt,
                (std::max)(1.0f, sec_slot_w),
                top_line_h,
                false);
            layout_seconds_key_ = time_seconds_text_;
        }
    } else {
        cached_seconds_layout_.Reset();
        layout_seconds_key_.clear();
    }

    if (!cached_date_layout_ || geom_changed || layout_date_key_ != date_text_) {
        cached_date_layout_ = brushes->CreateTextLayout(
            date_text_,
            clock_fmt,
            line_w,
            bot_line_h,
            false);
        layout_date_key_ = date_text_;
    }

    layout_is_compact_ = false;
    layout_time_fmt_ = clock_fmt;
    layout_seconds_fmt_ = sec_fmt;
    layout_date_fmt_ = clock_fmt;
    layout_clock_w_ = box_w;
    layout_clock_h_ = box_h;
    layout_seconds_slot_w_ = sec_slot_w;
}

void StatusAreaStripView::PaintTaskbarUnreadIndicator(
    const ui::PaintContext& ctx,
    const RectF& local_bounds_dip,
    bool is_compact) const {
    if (!ctx.IsValid() || !ctx.dc || !ctx.brushes || !ShouldShowUnreadNotificationDot()) {
        return;
    }
    if (local_bounds_dip.Width() < 8.0f || local_bounds_dip.Height() < 10.0f) {
        return;
    }

    ColorRgba dot_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentTextFill);
    if (dot_col.a < 0.01f) {
        dot_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
    }
    auto* dot_br = ctx.brushes->GetOrCreateSolidBrush(dot_col);
    if (dot_br == nullptr) {
        return;
    }

    // Place in the taskbar's outer top-right trailing margin (8 DIP wide), decoupled from ClockBox.
    // Inset slightly down-left from the extreme screen corner so it pairs with the clock without crowding it.
    const float r = is_compact
        ? kCompactNotificationUnreadDotRadiusDip
        : kNotificationUnreadDotRadiusDip;
    const float cx = local_bounds_dip.right - 5.25f;
    const float cy = is_compact ? 6.5f : 9.0f;
    ctx.dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), dot_br);
}

void StatusAreaStripView::DrawVolumeIconWithWaves(
    const ui::PaintContext& ctx,
    const RectF& bounds_dip,
    int32_t volume_percent,
    bool is_muted,
    bool has_endpoint,
    float icon_font_size) {
    if (!ctx.IsValid() || bounds_dip.IsEmpty() || !ctx.dc || !ctx.brushes) {
        return;
    }

    if (!has_endpoint || is_muted || volume_percent <= 0) {
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            core::FluentIconGlyph::VolumeMute,
            bounds_dip,
            core::ThemeBrushRole::TextPrimary,
            icon_font_size);
        return;
    }

    // 1. Underlay: translucent full 3-wave glyph (Volume3 / 0xE995) when volume < 67%
    if (volume_percent < 67) {
        ColorRgba underlay_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
        underlay_col.a *= 0.30f;
        if (auto* underlay_br = ctx.brushes->GetOrCreateSolidBrush(underlay_col)) {
            auto draw_underlay = [&](auto* b) {
                if constexpr (requires {
                                  b->DrawIconGlyph(
                                      ctx.dc,
                                      core::FluentIconGlyph::Volume3,
                                      bounds_dip,
                                      underlay_br,
                                      icon_font_size);
                              }) {
                    b->DrawIconGlyph(
                        ctx.dc,
                        core::FluentIconGlyph::Volume3,
                        bounds_dip,
                        underlay_br,
                        icon_font_size);
                } else {
                    const wchar_t ch = static_cast<wchar_t>(core::FluentIconGlyph::Volume3);
                    if (auto* fmt = b->GetOrCreateTextFormat(
                            L"Segoe Fluent Icons",
                            icon_font_size,
                            DWRITE_FONT_WEIGHT_NORMAL,
                            DWRITE_FONT_STYLE_NORMAL,
                            DWRITE_TEXT_ALIGNMENT_CENTER,
                            DWRITE_PARAGRAPH_ALIGNMENT_CENTER)) {
                        ctx.dc->DrawText(
                            &ch,
                            1,
                            fmt,
                            D2D1::RectF(
                                bounds_dip.left,
                                bounds_dip.top,
                                bounds_dip.right,
                                bounds_dip.bottom),
                            underlay_br,
                            D2D1_DRAW_TEXT_OPTIONS_NONE);
                    }
                }
            };
            draw_underlay(ctx.brushes);
        }
    }

    // 2. Top layer: solid foreground glyph for active volume tier (Volume1 / Volume2 / Volume3)
    const core::FluentIconGlyph fg_glyph =
        (volume_percent < 33) ? core::FluentIconGlyph::Volume1
        : (volume_percent < 67) ? core::FluentIconGlyph::Volume2
                                : core::FluentIconGlyph::Volume3;
    ctx.brushes->DrawIconGlyph(
        ctx.dc,
        fg_glyph,
        bounds_dip,
        core::ThemeBrushRole::TextPrimary,
        icon_font_size);
}

void StatusAreaStripView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    const bool is_compact = is_half_hidden_mode_ || (local.Height() <= 30.0f);
    // Keep status icons at 15.5 DIP in both full-height (48 DIP) and half-hidden (24 DIP) modes
    // for consistent optical weight and smooth expand/collapse continuity.
    constexpr float icon_font_size = kStatusIconFontSizeDip;

    const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
    RectF local_clip{};
    if (has_clip) {
        const PointF tl = WindowToLocal(ctx.clip_rect_dip.TopLeft());
        const PointF br = WindowToLocal(PointF{ctx.clip_rect_dip.right, ctx.clip_rect_dip.bottom});
        local_clip = RectF{tl.x, tl.y, br.x, br.y};
    }
    auto intersects_clip = [&](const RectF& rc) noexcept -> bool {
        return !has_clip || rc.Intersects(local_clip);
    };

    auto draw_hover_plate = [&](const RectF& rc, HitZone zone, bool force_active = false) {
        if (rc.IsEmpty()) {
            return;
        }
        const bool pressed = (pressed_zone_ == zone && zone != HitZone::PinnedTrayIcon);
        const bool hovered = (hovered_zone_ == zone && zone != HitZone::PinnedTrayIcon) || force_active;
        if (!pressed && !hovered) {
            return;
        }
        auto* brush = ctx.brushes->GetBrush(
            pressed ? core::ThemeBrushRole::PressedOverlay
                    : core::ThemeBrushRole::HoverOverlay);
        if (brush) {
            const RectF snapped = ui::LayoutEngine::SnapRectToPixels(rc, ctx.dpi);
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(snapped.left, snapped.top, snapped.right, snapped.bottom),
                kButtonCornerRadiusDip,
                kButtonCornerRadiusDip);
            ctx.dc->FillRoundedRectangle(rr, brush);
        }
    };

    // 1. Tray Overflow Chevron ('^') & 2. Inline Pinned System Tray Icons — primary monitor + full-height only
    if (is_primary_monitor_ && !is_compact) {
        if (!chevron_rect_dip_.IsEmpty() && intersects_clip(chevron_rect_dip_)) {
                draw_hover_plate(
                    chevron_rect_dip_,
                    HitZone::Chevron,
                    chevron_expanded_ || (is_dragging_pinned_tray_ && drag_outside_to_unpin_));
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    chevron_expanded_ ? core::FluentIconGlyph::ChevronDown
                                      : core::FluentIconGlyph::ChevronUp,
                    chevron_rect_dip_,
                    core::ThemeBrushRole::TextPrimary,
                    12.0f);
            }

            const bool has_pinned_strip = !pinned_tray_strip_rect_dip_.IsEmpty();
            if (has_pinned_strip && intersects_clip(pinned_tray_strip_rect_dip_)) {
                core::PushPixelSnappedClip(
                    ctx.dc,
                    RectF{
                        pinned_tray_strip_rect_dip_.left,
                        0.0f,
                        pinned_tray_strip_rect_dip_.right,
                        local.Height(),
                    },
                    ctx.scale_factor);

                if (external_tray_drag_active_) {
                    const float drop_x =
                        pinned_tray_strip_rect_dip_.left +
                        static_cast<float>(external_drop_insert_index_) * (kPinnedTrayCellWidthDip + kPinnedTrayCellGapDip);
                    const RectF drop_rc = ui::LayoutEngine::SnapRectToPixels(
                        RectF::FromXYWH(
                            drop_x + 2.0f,
                            pinned_tray_strip_rect_dip_.top + 4.0f,
                            kPinnedTrayCellWidthDip - 4.0f,
                            pinned_tray_strip_rect_dip_.Height() - 8.0f),
                        ctx.dpi);
                    ColorRgba fill_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
                    fill_col.a = 0.22f;
                    if (auto* fill_br = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
                        ctx.dc->FillRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(drop_rc.left, drop_rc.top, drop_rc.right, drop_rc.bottom),
                                5.0f,
                                5.0f),
                            fill_br);
                    }
                    if (auto* acc_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
                        ctx.dc->DrawRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(drop_rc.left, drop_rc.top, drop_rc.right, drop_rc.bottom),
                                5.0f,
                                5.0f),
                            acc_br,
                            1.25f);
                    }
                }

                for (size_t i = 0; i < pinned_tray_entries_.size() && i < pinned_tray_rects_dip_.size(); ++i) {
                    if (!intersects_clip(pinned_tray_rects_dip_[i])) {
                        continue;
                    }
                    const RectF cell_rc = ui::LayoutEngine::SnapRectToPixels(pinned_tray_rects_dip_[i], ctx.dpi);
                    const bool cell_hovered =
                        (hovered_zone_ == HitZone::PinnedTrayIcon &&
                         hovered_tray_index_.has_value() && *hovered_tray_index_ == i);
                    const bool cell_pressed =
                        (pressed_zone_ == HitZone::PinnedTrayIcon &&
                         pressed_tray_index_.has_value() && *pressed_tray_index_ == i);
                    const bool being_dragged = (is_dragging_pinned_tray_ && drag_current_tray_index_ == i);

                    if ((cell_hovered || cell_pressed) && !being_dragged) {
                        if (auto* plate_br = ctx.brushes->GetBrush(
                                cell_pressed ? core::ThemeBrushRole::PressedOverlay
                                             : core::ThemeBrushRole::HoverOverlay)) {
                            ctx.dc->FillRoundedRectangle(
                                D2D1::RoundedRect(
                                    D2D1::RectF(cell_rc.left, cell_rc.top, cell_rc.right, cell_rc.bottom),
                                    kButtonCornerRadiusDip,
                                    kButtonCornerRadiusDip),
                                plate_br);
                        }
                    }

                    const RectF icon_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                        RectF::FromXYWH(
                            cell_rc.Center().x - kPinnedTrayIconSizeDip * 0.5f,
                            cell_rc.Center().y - kPinnedTrayIconSizeDip * 0.5f,
                            kPinnedTrayIconSizeDip,
                            kPinnedTrayIconSizeDip),
                        ctx.dpi);
                    const float icon_alpha =
                        being_dragged ? (drag_outside_to_unpin_ ? 0.25f : 0.45f) : 1.0f;

                    if (ID2D1Bitmap1* bmp = ResolvePinnedTrayBitmap(pinned_tray_entries_[i])) {
                        const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
                        const uint32_t dest_w_px =
                            static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_rc.Width(), ctx.dpi)));
                        const uint32_t dest_h_px =
                            static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_rc.Height(), ctx.dpi)));
                        const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
                        ctx.dc->DrawBitmap(
                            bmp,
                            D2D1::RectF(icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom),
                            icon_alpha,
                            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    } else {
                        ctx.brushes->DrawIconGlyph(
                            ctx.dc,
                            core::FluentIconGlyph::AppWindow,
                            icon_rc,
                            core::ThemeBrushRole::TextSecondary,
                            15.5f);
                    }
                }

                ctx.dc->PopAxisAlignedClip();
            }
        }

        // 2a. Real-time Privacy Usage Indicators (Location / Camera / Microphone — clean monochrome icons)
        auto draw_privacy_slot = [&](os::PrivacyCapability cap,
                                     HitZone hz,
                                     core::FluentIconGlyph glyph,
                                     core::ThemeBrushRole icon_role) {
            const RectF& rc = privacy_rects_dip_[static_cast<size_t>(cap)];
            if (rc.IsEmpty() || !privacy_usage_snapshot_.IsActive(cap) || !intersects_clip(rc)) {
                return;
            }
            draw_hover_plate(rc, hz);
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                glyph,
                rc,
                icon_role,
                icon_font_size);
        };

        draw_privacy_slot(
            os::PrivacyCapability::Location,
            HitZone::PrivacyLocation,
            core::FluentIconGlyph::Location,
            core::ThemeBrushRole::TextPrimary);
        draw_privacy_slot(
            os::PrivacyCapability::Camera,
            HitZone::PrivacyCamera,
            core::FluentIconGlyph::Camera,
            core::ThemeBrushRole::TextPrimary);
        {
            const bool mic_muted =
                audio_snapshot_.has_capture_endpoint && audio_snapshot_.is_mic_muted;
            draw_privacy_slot(
                os::PrivacyCapability::Microphone,
                HitZone::PrivacyMicrophone,
                mic_muted ? core::FluentIconGlyph::MicOff : core::FluentIconGlyph::Microphone,
                mic_muted ? core::ThemeBrushRole::TextSecondary : core::ThemeBrushRole::TextPrimary);
        }

        // 2b. Touch Keyboard button (tablet / no physical keyboard only)
        if (!touch_kbd_rect_dip_.IsEmpty() && show_touch_keyboard_button_ &&
            intersects_clip(touch_kbd_rect_dip_)) {
            draw_hover_plate(touch_kbd_rect_dip_, HitZone::TouchKeyboard);
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                core::FluentIconGlyph::Keyboard,
                touch_kbd_rect_dip_,
                core::ThemeBrushRole::TextPrimary,
                icon_font_size);
        }

        // 2c. Do Not Disturb moon indicator (shown only when DND is active; normal taskbar icon size)
        if (!dnd_rect_dip_.IsEmpty() && notification_dnd_active_ && intersects_clip(dnd_rect_dip_)) {
            draw_hover_plate(dnd_rect_dip_, HitZone::DndIndicator);
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                core::FluentIconGlyph::Sleep,
                dnd_rect_dip_,
                core::ThemeBrushRole::TextPrimary,
                icon_font_size);
        }

        // 3. Win11-aligned Chinese / English Indicator ('中'/'英' @ 15.0f DIP, or 'ENG' @ 12.5f DIP)
        if (!ime_rect_dip_.IsEmpty() && ime_slot_mode_ != ImeSlotMode::Hidden &&
            intersects_clip(ime_rect_dip_)) {
            draw_hover_plate(ime_rect_dip_, HitZone::ImeIndicator);
            const bool is_eng_kbd = (ime_slot_mode_ == ImeSlotMode::EnglishKeyboard);
            const std::wstring_view ime_label =
                is_eng_kbd ? L"ENG" : (ime_is_chinese_ ? L"中" : L"英");
            if (auto* ime_fmt = ctx.brushes->GetOrCreateTextFormat(
                    L"",
                    is_eng_kbd ? kImeLangCodeFontSizeDip : kImeCharFontSizeDip,
                    DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                    DWRITE_WORD_WRAPPING_NO_WRAP)) {
                if (auto* text_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                    ctx.dc->DrawText(
                        ime_label.data(),
                        static_cast<UINT32>(ime_label.size()),
                        ime_fmt,
                        D2D1::RectF(
                            ime_rect_dip_.left,
                            ime_rect_dip_.top,
                            ime_rect_dip_.right,
                            ime_rect_dip_.bottom),
                        text_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
        }

        // 4. Network / Volume / Battery Status Pill Group
        if (!system_pill_rect_dip_.IsEmpty() && intersects_clip(system_pill_rect_dip_)) {
            draw_hover_plate(system_pill_rect_dip_, HitZone::SystemPill);
            if (!net_icon_rect_dip_.IsEmpty() && intersects_clip(net_icon_rect_dip_)) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    ResolveNetworkGlyph(),
                    net_icon_rect_dip_,
                    core::ThemeBrushRole::TextPrimary,
                    icon_font_size);
            }

            if (!vol_icon_rect_dip_.IsEmpty() && intersects_clip(vol_icon_rect_dip_)) {
                DrawVolumeIconWithWaves(
                    ctx,
                    vol_icon_rect_dip_,
                    audio_snapshot_.volume_percent,
                    audio_snapshot_.is_muted,
                    audio_snapshot_.has_available_endpoint,
                    icon_font_size);
            }

            if (battery_snapshot_.has_battery && !bat_icon_rect_dip_.IsEmpty() &&
                intersects_clip(bat_icon_rect_dip_)) {
                ctx.brushes->DrawModernBatteryIcon(
                    ctx.dc,
                    bat_icon_rect_dip_,
                    battery_snapshot_,
                    ctx.dpi);
            }
        }

    // 5. Clock & Date (Cached TextLayouts; unified inline rendering with dirty-rect partial redraw)
    if (!clock_rect_dip_.IsEmpty() && intersects_clip(clock_rect_dip_)) {
        draw_hover_plate(clock_rect_dip_, HitZone::ClockBox);
        EnsureClockTextLayouts(ctx.brushes, is_compact);

        if (auto* text_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
            if (is_compact) {
                if (cached_time_layout_) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(
                            clock_rect_dip_.left,
                            clock_rect_dip_.top + kCompactClockOpticalOffsetYDip),
                        cached_time_layout_.Get(),
                        text_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            } else {
                const float line_w = (std::max)(1.0f, clock_rect_dip_.Width() - 10.0f);
                const float time_line_w = (std::max)(1.0f, line_w - layout_seconds_slot_w_);
                const float half_h = clock_rect_dip_.Height() * 0.5f;
                if (cached_time_layout_) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(
                            clock_rect_dip_.left + 4.0f,
                            clock_rect_dip_.top + 2.0f),
                        cached_time_layout_.Get(),
                        text_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
                if (cached_seconds_layout_) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(
                            clock_rect_dip_.left + 4.0f + time_line_w,
                            clock_rect_dip_.top + 2.0f),
                        cached_seconds_layout_.Get(),
                        text_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
                if (cached_date_layout_) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(
                            clock_rect_dip_.left + 4.0f,
                            clock_rect_dip_.top + half_h - 1.0f),
                        cached_date_layout_.Get(),
                        text_br,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
        }
    }

    // 6. Win11-style Show Desktop vertical indicator line (hidden normally, shown on hover/press)
    if (!is_compact && !show_desktop_rect_dip_.IsEmpty() && intersects_clip(show_desktop_rect_dip_)) {
        const bool show_desktop_pressed = (pressed_zone_ == HitZone::ShowDesktopSlice);
        const bool show_desktop_hovered = (hovered_zone_ == HitZone::ShowDesktopSlice);
        if (show_desktop_hovered || show_desktop_pressed) {
            const float scale = (ctx.scale_factor > 0.0f) ? ctx.scale_factor : 1.0f;
            const float line_w = (std::max)(1.0f, std::round(1.0f * scale)) / scale;
            const float line_h = std::clamp(local.Height() * 0.44f, 14.0f, 22.0f);
            const float center_x =
                (show_desktop_rect_dip_.left + show_desktop_rect_dip_.right) * 0.5f;
            const float x_left = std::round((center_x - line_w * 0.5f) * scale) / scale;
            const float x_right = x_left + line_w;
            const float y_top = std::round(((local.Height() - line_h) * 0.5f) * scale) / scale;
            const float y_bottom = y_top + std::round(line_h * scale) / scale;

            ColorRgba line_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
            line_col.a = show_desktop_pressed ? 0.80f : 0.55f;
            if (auto* line_br = ctx.brushes->GetOrCreateSolidBrush(line_col)) {
                const float radius = line_w * 0.5f;
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(x_left, y_top, x_right, y_bottom),
                        radius,
                        radius),
                    line_br);
            }
        }
    }

    // 7. Unread notification dot in taskbar's outer top-right corner
    const RectF unread_dot_rc = GetUnreadDotLocalRectDip(is_compact);
    if (!unread_dot_rc.IsEmpty() && intersects_clip(unread_dot_rc)) {
        PaintTaskbarUnreadIndicator(ctx, local, is_compact);
    }
}

// ============================================================================
// Mouse, Drag, Wheel & IME / Flyout Actions
// ============================================================================

TaskbarHoverTooltipTarget StatusAreaStripView::QueryHoverTooltipTargetAt(PointF local_pos_dip) const {
    TaskbarHoverTooltipTarget out{};
    out.monitor = monitor_;

    std::optional<size_t> tray_idx;
    PillSubZone pill_sub = PillSubZone::None;
    const HitZone zone = HitTestZone(local_pos_dip, &tray_idx, &pill_sub);

    switch (zone) {
        case HitZone::Chevron:
            if (!chevron_expanded_) {
                out.text = std::wstring(Tr(StringId::TaskbarTrayOverflowTooltip));
                out.anchor_screen_rect = GetChevronScreenRect();
            }
            break;

        case HitZone::PinnedTrayIcon:
            if (tray_idx.has_value() && *tray_idx < pinned_tray_entries_.size() &&
                *tray_idx < pinned_tray_rects_dip_.size()) {
                out.text = TrimTooltipWhitespace(pinned_tray_entries_[*tray_idx].tooltip);
                if (out.text.empty() && !pinned_tray_entries_[*tray_idx].exe_path.empty()) {
                    out.text = std::filesystem::path(pinned_tray_entries_[*tray_idx].exe_path)
                                   .stem()
                                   .wstring();
                }
                out.anchor_screen_rect = LocalDipToScreenPx(pinned_tray_rects_dip_[*tray_idx]);
            }
            break;

        case HitZone::PrivacyLocation:
            if (privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Location) &&
                !privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Location)].IsEmpty()) {
                out.text = FormatPrivacyTooltip(os::PrivacyCapability::Location);
                out.anchor_screen_rect = LocalDipToScreenPx(
                    privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Location)]);
            }
            break;

        case HitZone::PrivacyMicrophone:
            if (privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Microphone) &&
                !privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Microphone)].IsEmpty()) {
                out.text = FormatPrivacyTooltip(os::PrivacyCapability::Microphone);
                out.anchor_screen_rect = LocalDipToScreenPx(
                    privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Microphone)]);
            }
            break;

        case HitZone::PrivacyCamera:
            if (privacy_usage_snapshot_.IsActive(os::PrivacyCapability::Camera) &&
                !privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Camera)].IsEmpty()) {
                out.text = FormatPrivacyTooltip(os::PrivacyCapability::Camera);
                out.anchor_screen_rect = LocalDipToScreenPx(
                    privacy_rects_dip_[static_cast<size_t>(os::PrivacyCapability::Camera)]);
            }
            break;

        case HitZone::TouchKeyboard:
            if (show_touch_keyboard_button_ && !touch_kbd_rect_dip_.IsEmpty()) {
                out.text = std::wstring(TrZhEn(L"触摸键盘", L"Touch keyboard"));
                out.anchor_screen_rect = LocalDipToScreenPx(touch_kbd_rect_dip_);
            }
            break;

        case HitZone::DndIndicator:
            if (notification_dnd_active_ && !dnd_rect_dip_.IsEmpty() && !calendar_open_) {
                out.text = FormatDndTooltip();
                out.anchor_screen_rect = LocalDipToScreenPx(dnd_rect_dip_);
            }
            break;

        case HitZone::ImeIndicator:
            if (ime_slot_mode_ == ImeSlotMode::EnglishKeyboard) {
                out.text = std::wstring(
                    TrZhEn(L"英语键盘 (点击切换)", L"English Keyboard (Click to switch)"));
                out.anchor_screen_rect = LocalDipToScreenPx(ime_rect_dip_);
            } else if (ime_slot_mode_ == ImeSlotMode::ChineseIme) {
                out.text = FormatImeTooltip(ime_is_chinese_, I18n::GetLanguage());
                out.anchor_screen_rect = LocalDipToScreenPx(ime_rect_dip_);
            }
            break;

        case HitZone::SystemPill:
            if (quick_settings_open_) {
                break;
            }
            if (pill_sub == PillSubZone::Network) {
                if (ctx_.radioService) {
                    ctx_.radioService->RefreshLightweightIfNeeded();
                    const_cast<StatusAreaStripView*>(this)->net_snapshot_ =
                        ctx_.radioService->GetSnapshot();
                }
                out.text = FormatNetworkTooltip(net_snapshot_, I18n::GetLanguage());
                out.anchor_screen_rect = LocalDipToScreenPx(net_icon_rect_dip_);
            } else if (pill_sub == PillSubZone::Battery && battery_snapshot_.has_battery) {
                const_cast<StatusAreaStripView*>(this)->RefreshBatteryState();
                out.text = FormatBatteryTooltip(battery_snapshot_, I18n::GetLanguage());
                out.anchor_screen_rect = LocalDipToScreenPx(bat_icon_rect_dip_);
            } else {
                out.text = FormatVolumeTooltip(audio_snapshot_, I18n::GetLanguage());
                out.anchor_screen_rect = LocalDipToScreenPx(vol_icon_rect_dip_);
            }
            break;

        case HitZone::ClockBox:
            if (!calendar_open_) {
                out.text = FormatClockHoverTooltip();
                out.anchor_screen_rect = LocalDipToScreenPx(clock_rect_dip_);
            }
            break;

        case HitZone::ShowDesktopSlice:
            out.text = std::wstring(Tr(StringId::TaskbarShowDesktopTooltip));
            out.anchor_screen_rect = LocalDipToScreenPx(show_desktop_rect_dip_);
            break;

        case HitZone::None:
        default:
            break;
    }
    return out;
}

void StatusAreaStripView::OnMouseMove(ui::MouseEvent& event) {
    const PointF pos = event.local_pos_dip;

    // Handle active drag of an inline pinned tray icon (reorder on taskbar or drag off to unpin)
    if (pressed_zone_ == HitZone::PinnedTrayIcon &&
        pressed_tray_index_.has_value() &&
        *pressed_tray_index_ < pinned_tray_entries_.size() &&
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::LeftButton)) {
        const float dx = pos.x - press_down_pos_dip_.x;
        const float dy = pos.y - press_down_pos_dip_.y;
        if (!is_dragging_pinned_tray_ && (std::abs(dx) >= 5.0f || std::abs(dy) >= 5.0f)) {
            is_dragging_pinned_tray_ = true;
            drag_source_tray_index_ = *pressed_tray_index_;
            drag_current_tray_index_ = *pressed_tray_index_;
            drag_outside_to_unpin_ = false;
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
        }

        if (is_dragging_pinned_tray_) {
            POINT cursor_pt{};
            ::GetCursorPos(&cursor_pt);
            const PointI screen_pt{cursor_pt.x, cursor_pt.y};

            bool outside_taskbar = false;
            if (host_hwnd_ && ::IsWindow(host_hwnd_)) {
                RECT host_rc{};
                if (::GetWindowRect(host_hwnd_, &host_rc)) {
                    outside_taskbar =
                        (screen_pt.y < host_rc.top - 12 || screen_pt.y > host_rc.bottom + 12);
                }
            }
            drag_outside_to_unpin_ = outside_taskbar;

            const size_t visible_n =
                (std::min)(pinned_tray_entries_.size(), pinned_tray_rects_dip_.size());
            if (!drag_outside_to_unpin_ && visible_n > 1 &&
                drag_current_tray_index_ < visible_n &&
                !pinned_tray_strip_rect_dip_.IsEmpty()) {
                const float step = kPinnedTrayCellWidthDip + kPinnedTrayCellGapDip;
                const int32_t target_idx = std::clamp(
                    static_cast<int32_t>(std::floor(
                        (pos.x - pinned_tray_strip_rect_dip_.left) / step)),
                    0,
                    static_cast<int32_t>(visible_n) - 1);
                if (static_cast<size_t>(target_idx) != drag_current_tray_index_) {
                    auto moved = std::move(pinned_tray_entries_[drag_current_tray_index_]);
                    pinned_tray_entries_.erase(
                        pinned_tray_entries_.begin() + static_cast<ptrdiff_t>(drag_current_tray_index_));
                    pinned_tray_entries_.insert(
                        pinned_tray_entries_.begin() + target_idx,
                        std::move(moved));
                    drag_current_tray_index_ = static_cast<size_t>(target_idx);
                    pressed_tray_index_ = drag_current_tray_index_;
                }
            }

            if (pinned_tray_drag_move_cb_ && drag_current_tray_index_ < pinned_tray_entries_.size()) {
                pinned_tray_drag_move_cb_(pinned_tray_entries_[drag_current_tray_index_], screen_pt);
            }
            Invalidate();
            event.handled = true;
            return;
        }
    }

    std::optional<size_t> new_tray_idx;
    PillSubZone new_pill_sub = PillSubZone::None;
    const HitZone zone = HitTestZone(pos, &new_tray_idx, &new_pill_sub);

    const uint64_t now_ms = ::GetTickCount64();
    const bool popup_menu_active =
        tray_popup_active_query_cb_ ? tray_popup_active_query_cb_() : IsNativePopupMenuActive();
    const bool suppress_tray_hover =
        (last_tray_click_tick_ms_ != 0 && (now_ms - last_tray_click_tick_ms_) < 600) ||
        popup_menu_active;

    if (zone != hovered_zone_ ||
        new_tray_idx != hovered_tray_index_ ||
        new_pill_sub != hovered_pill_sub_) {
        const HitZone prev_zone = hovered_zone_;
        const auto prev_tray_idx = hovered_tray_index_;
        const bool visual_hover_changed =
            (zone != prev_zone) || (new_tray_idx != prev_tray_idx);
        hovered_zone_ = zone;
        hovered_tray_index_ = new_tray_idx;
        hovered_pill_sub_ = new_pill_sub;
        tray_hover_elapsed_ms_ = 0.0f;
        tray_hover_dispatched_ = false;
        last_hover_move_pos_dip_ = pos;
        if (visual_hover_changed) {
            InvalidateZone(prev_zone, prev_tray_idx);
            InvalidateZone(zone, new_tray_idx);
        }
    } else {
        const float move_dist =
            std::abs(pos.x - last_hover_move_pos_dip_.x) +
            std::abs(pos.y - last_hover_move_pos_dip_.y);
        if (move_dist >= kHoverMovementResetThresholdDip) {
            last_hover_move_pos_dip_ = pos;
            if (!tray_hover_dispatched_) {
                tray_hover_elapsed_ms_ = 0.0f;
            }
        }
    }

    if (!suppress_tray_hover && tray_hover_dispatched_ &&
        zone == HitZone::PinnedTrayIcon && new_tray_idx.has_value() &&
        *new_tray_idx < pinned_tray_entries_.size()) {
        POINT screen_pt{};
        ::GetCursorPos(&screen_pt);
        os::TrayProtocolParser::DispatchMouseCallback(
            pinned_tray_entries_[*new_tray_idx],
            WM_MOUSEMOVE,
            PointI{screen_pt.x, screen_pt.y});
    }

    if (hover_tooltip_cb_ && !is_half_hidden_mode_) {
        if (suppress_tray_hover) {
            hover_tooltip_cb_({});
        } else {
            hover_tooltip_cb_(QueryHoverTooltipTargetAt(pos));
        }
    }

    event.handled = true;
}

void StatusAreaStripView::OnMouseLeave(ui::MouseEvent& event) {
    tray_hover_elapsed_ms_ = 0.0f;
    tray_hover_dispatched_ = false;
    last_hover_move_pos_dip_ = PointF{-10000.0f, -10000.0f};
    if (!is_dragging_pinned_tray_) {
        const bool is_captured = (GetHost() != nullptr && GetHost()->GetCapturedWidget() == this);
        const bool lbutton_down = os::uiaccess::IsAsyncKeyDownWithFallback(VK_LBUTTON);
        if (hovered_zone_ != HitZone::None ||
            (!is_captured && !lbutton_down && pressed_zone_ != HitZone::None) ||
            hovered_tray_index_.has_value()) {
            const HitZone prev_hovered = hovered_zone_;
            const auto prev_hovered_tray = hovered_tray_index_;
            const HitZone prev_pressed = pressed_zone_;
            const auto prev_pressed_tray = pressed_tray_index_;
            hovered_zone_ = HitZone::None;
            hovered_pill_sub_ = PillSubZone::None;
            hovered_tray_index_.reset();
            const bool cleared_press = (!is_captured && !lbutton_down);
            if (cleared_press) {
                pressed_zone_ = HitZone::None;
                pressed_tray_index_.reset();
            }
            InvalidateZone(prev_hovered, prev_hovered_tray);
            if (cleared_press && prev_pressed != HitZone::None) {
                InvalidateZone(prev_pressed, prev_pressed_tray);
            }
        }
        if (hover_tooltip_cb_) {
            hover_tooltip_cb_({});
        }
    }
    event.handled = true;
}

void StatusAreaStripView::OnMouseDown(ui::MouseEvent& event) {
    press_down_pos_dip_ = event.local_pos_dip;
    std::optional<size_t> tray_idx;
    const HitZone zone = HitTestZone(event.local_pos_dip, &tray_idx);

    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }

    if (ctx_.eventBus && zone != HitZone::None) {
        if (event.button == ui::MouseButton::Right ||
            zone == HitZone::PinnedTrayIcon ||
            zone == HitZone::PrivacyLocation ||
            zone == HitZone::PrivacyMicrophone ||
            zone == HitZone::PrivacyCamera ||
            zone == HitZone::TouchKeyboard ||
            zone == HitZone::ImeIndicator ||
            zone == HitZone::ShowDesktopSlice) {
            ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
        } else if (zone == HitZone::SystemPill) {
            ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::QuickSettings});
        } else if (zone == HitZone::ClockBox || zone == HitZone::DndIndicator) {
            ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::Calendar});
        } else if (zone == HitZone::Chevron) {
            ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::TrayOverflow});
        }
    }

    if (event.button == ui::MouseButton::Left && zone != HitZone::None) {
        pressed_zone_ = zone;
        pressed_tray_index_ = tray_idx;
        if (zone == HitZone::PinnedTrayIcon) {
            is_dragging_pinned_tray_ = false;
            drag_outside_to_unpin_ = false;
        }
        CaptureMouse();
        InvalidateZone(zone, tray_idx);
    } else if (event.button == ui::MouseButton::Middle && zone == HitZone::PinnedTrayIcon) {
        middle_pressed_zone_ = zone;
        middle_pressed_tray_index_ = tray_idx;
        CaptureMouse();
        InvalidateZone(zone, tray_idx);
    } else if (event.button == ui::MouseButton::Right && zone == HitZone::PinnedTrayIcon) {
        right_pressed_zone_ = zone;
        right_pressed_tray_index_ = tray_idx;
        CaptureMouse();
        InvalidateZone(zone, tray_idx);
    } else if (event.button == ui::MouseButton::Middle && zone == HitZone::SystemPill) {
        middle_pressed_zone_ = zone;
        middle_pressed_tray_index_.reset();
        CaptureMouse();
    } else if (event.button == ui::MouseButton::Right && status_context_menu_cb_ &&
               (zone == HitZone::SystemPill || zone == HitZone::ClockBox ||
                zone == HitZone::PrivacyLocation || zone == HitZone::PrivacyMicrophone ||
                zone == HitZone::PrivacyCamera ||
                (zone == HitZone::DndIndicator && notification_dnd_active_) ||
                (zone == HitZone::ImeIndicator && ime_slot_mode_ != ImeSlotMode::Hidden))) {
        right_pressed_zone_ = zone;
        right_pressed_tray_index_.reset();
        CaptureMouse();
    }

    if (zone == HitZone::PinnedTrayIcon) {
        last_tray_click_tick_ms_ = ::GetTickCount64();
        if (tray_popup_before_click_cb_) {
            tray_popup_before_click_cb_(last_tray_click_tick_ms_);
        } else if (tray_popup_active_query_cb_ && tray_popup_active_query_cb_()) {
            os::TrayProtocolParser::DismissActiveTrayMenuIfAny();
        }
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Middle) {
        event.handled = true;
    } else if (event.button == ui::MouseButton::Right && status_context_menu_cb_ &&
               (zone == HitZone::SystemPill || zone == HitZone::ClockBox ||
                zone == HitZone::PrivacyLocation || zone == HitZone::PrivacyMicrophone ||
                zone == HitZone::PrivacyCamera ||
                (zone == HitZone::DndIndicator && notification_dnd_active_) ||
                (zone == HitZone::ImeIndicator && ime_slot_mode_ != ImeSlotMode::Hidden))) {
        event.handled = true;
    }
}

void StatusAreaStripView::OnMouseUp(ui::MouseEvent& event) {
    const HitZone down_zone = pressed_zone_;
    const HitZone down_middle_zone = middle_pressed_zone_;
    const HitZone down_right_zone = right_pressed_zone_;
    const auto down_tray = pressed_tray_index_;
    const auto down_middle_tray = middle_pressed_tray_index_;
    const auto down_right_tray = right_pressed_tray_index_;
    const bool was_dragging_tray = is_dragging_pinned_tray_;

    if (event.button == ui::MouseButton::Left) {
        pressed_zone_ = HitZone::None;
        pressed_tray_index_.reset();
        is_dragging_pinned_tray_ = false;
    } else if (event.button == ui::MouseButton::Middle) {
        middle_pressed_zone_ = HitZone::None;
        middle_pressed_tray_index_.reset();
    } else if (event.button == ui::MouseButton::Right) {
        right_pressed_zone_ = HitZone::None;
        right_pressed_tray_index_.reset();
    }

    ReleaseCaptureIfNoActivePress();

    std::optional<size_t> up_tray;
    PillSubZone up_pill_sub = PillSubZone::None;
    const HitZone up_zone = HitTestZone(event.local_pos_dip, &up_tray, &up_pill_sub);

    if (was_dragging_tray) {
        Invalidate();
    } else {
        if (event.button == ui::MouseButton::Left) {
            InvalidateZone(down_zone, down_tray);
        } else if (event.button == ui::MouseButton::Middle) {
            InvalidateZone(down_middle_zone, down_middle_tray);
        } else if (event.button == ui::MouseButton::Right) {
            InvalidateZone(down_right_zone, down_right_tray);
        }
        if (up_zone != HitZone::None) {
            InvalidateZone(up_zone, up_tray);
        }
    }

    if (event.button == ui::MouseButton::Left && was_dragging_tray) {
        POINT cursor_pt{};
        ::GetCursorPos(&cursor_pt);
        const PointI screen_pt{cursor_pt.x, cursor_pt.y};

        if (drag_current_tray_index_ < pinned_tray_entries_.size()) {
            const os::TrayIconEntry dragged_copy =
                CloneTrayEntrySnapshot(pinned_tray_entries_[drag_current_tray_index_]);
            if (drag_outside_to_unpin_) {
                if (pinned_tray_store_) {
                    (void)pinned_tray_store_->UnpinEntry(dragged_copy, true);
                }
                if (pinned_tray_drag_end_cb_) {
                    pinned_tray_drag_end_cb_(dragged_copy, screen_pt, true);
                }
            } else {
                if (pinned_tray_store_ && drag_source_tray_index_ != drag_current_tray_index_) {
                    (void)pinned_tray_store_->Reorder(
                        drag_source_tray_index_, drag_current_tray_index_, true);
                }
                if (pinned_tray_drag_end_cb_) {
                    pinned_tray_drag_end_cb_(dragged_copy, screen_pt, false);
                }
            }
        }
        drag_outside_to_unpin_ = false;
        event.handled = true;
        return;
    }

    // Inline pinned tray icon click forwarding (Left / Right / Middle, matched strictly per button)
    const HitZone btn_down_zone =
        (event.button == ui::MouseButton::Left) ? down_zone
        : (event.button == ui::MouseButton::Middle) ? down_middle_zone
        : (event.button == ui::MouseButton::Right) ? down_right_zone
        : HitZone::None;
    const auto btn_down_tray =
        (event.button == ui::MouseButton::Left) ? down_tray
        : (event.button == ui::MouseButton::Middle) ? down_middle_tray
        : (event.button == ui::MouseButton::Right) ? down_right_tray
        : std::optional<size_t>{};

    if (btn_down_zone == HitZone::PinnedTrayIcon && up_zone == HitZone::PinnedTrayIcon &&
        btn_down_tray.has_value() && up_tray == btn_down_tray &&
        *up_tray < pinned_tray_entries_.size()) {
        last_tray_click_tick_ms_ = ::GetTickCount64();
        if (hover_tooltip_cb_) {
            hover_tooltip_cb_({});
        }
        POINT screen_pt{};
        ::GetCursorPos(&screen_pt);
        const PointI pt{screen_pt.x, screen_pt.y};
        const os::TrayIconEntry target = CloneTrayEntrySnapshot(pinned_tray_entries_[*up_tray]);

        if ((event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Right) &&
            os::IsDefenderAvailable() &&
            os::IsDefenderSystrayWindow(target.hwnd) &&
            !os::IsImmersiveShellRunning()) {
            if (ctx_.eventBus) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::SettingsDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.settingsTab = events::SettingsTargetTab::Security;
                ev.anchorMonitor = monitor_;
                ctx_.eventBus->Publish(ev);
            }
            event.handled = true;
            return;
        }

        if (pinned_tray_invoke_cb_) {
            pinned_tray_invoke_cb_(target, event.button, /*is_double_click=*/false, pt);
        } else if (event.button == ui::MouseButton::Left) {
            os::TrayProtocolParser::DispatchMouseCallback(target, WM_LBUTTONDOWN, pt);
            os::TrayProtocolParser::DispatchMouseCallback(target, WM_LBUTTONUP, pt);
        } else if (event.button == ui::MouseButton::Right) {
            os::TrayProtocolParser::DispatchMouseCallback(target, WM_RBUTTONDOWN, pt);
            os::TrayProtocolParser::DispatchMouseCallback(target, WM_RBUTTONUP, pt);
        } else if (event.button == ui::MouseButton::Middle) {
            os::TrayProtocolParser::DispatchMouseCallback(target, WM_MBUTTONDOWN, pt);
            os::TrayProtocolParser::DispatchMouseCallback(target, WM_MBUTTONUP, pt);
        }
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Left) {
        if (up_zone == down_zone && up_zone != HitZone::None) {
            switch (up_zone) {
                case HitZone::Chevron:
                    if (toggle_overflow_cb_) {
                        toggle_overflow_cb_(GetChevronScreenRect());
                    }
                    break;
                case HitZone::TouchKeyboard:
                    InvokeTouchKeyboardToggle();
                    break;
                case HitZone::PrivacyLocation:
                case HitZone::PrivacyMicrophone:
                case HitZone::PrivacyCamera:
                    InvokePrivacySettings();
                    break;
                case HitZone::ImeIndicator:
                    ToggleForegroundImeMode();
                    break;
                case HitZone::SystemPill:
                    InvokeQuickSettingsFlyout();
                    break;
                case HitZone::DndIndicator:
                case HitZone::ClockBox:
                    InvokeCalendarFlyout();
                    break;
                case HitZone::ShowDesktopSlice:
                    if (window_tracker_) {
                        window_tracker_->ToggleShowDesktop();
                    }
                    break;
                default:
                    break;
            }
        }
    } else if (event.button == ui::MouseButton::Middle) {
        if (down_middle_zone == HitZone::SystemPill && up_zone == HitZone::SystemPill && ctx_.audioService) {
            ctx_.audioService->ToggleMute(true /* suppressOsd */);
            audio_snapshot_ = ctx_.audioService->GetSnapshot();
            last_wheel_volume_percent_ = audio_snapshot_.volume_percent;
            if (ctx_.eventBus) {
                events::ShowMiniOsdEvent osd_ev{};
                osd_ev.kind = (!audio_snapshot_.has_available_endpoint || audio_snapshot_.is_muted)
                                  ? events::MiniOsdKind::Muted
                                  : events::MiniOsdKind::Volume;
                osd_ev.valuePercent = audio_snapshot_.volume_percent;
                ctx_.eventBus->Publish(osd_ev);
            }
            InvalidateLocalRect(
                vol_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : vol_icon_rect_dip_);
            event.handled = true;
        }
    } else if (event.button == ui::MouseButton::Right && status_context_menu_cb_) {
        if (down_right_zone != HitZone::None && down_right_zone == up_zone &&
            (up_zone == HitZone::SystemPill || up_zone == HitZone::ClockBox ||
             up_zone == HitZone::PrivacyLocation || up_zone == HitZone::PrivacyMicrophone ||
             up_zone == HitZone::PrivacyCamera ||
             (up_zone == HitZone::DndIndicator && notification_dnd_active_) ||
             (up_zone == HitZone::ImeIndicator && ime_slot_mode_ != ImeSlotMode::Hidden))) {
            if (hover_tooltip_cb_) {
                hover_tooltip_cb_({});
            }
            POINT cursor_pt{};
            ::GetCursorPos(&cursor_pt);
            const PointI screen_pt{cursor_pt.x, cursor_pt.y};

            StatusContextTarget target = StatusContextTarget::Clock;
            RectI anchor_rect{};
            if (up_zone == HitZone::PrivacyLocation || up_zone == HitZone::PrivacyMicrophone ||
                up_zone == HitZone::PrivacyCamera) {
                const os::PrivacyCapability cap =
                    (up_zone == HitZone::PrivacyMicrophone)
                        ? os::PrivacyCapability::Microphone
                        : ((up_zone == HitZone::PrivacyCamera) ? os::PrivacyCapability::Camera
                                                               : os::PrivacyCapability::Location);
                target = (up_zone == HitZone::PrivacyMicrophone)
                             ? StatusContextTarget::PrivacyMicrophone
                             : ((up_zone == HitZone::PrivacyCamera)
                                    ? StatusContextTarget::PrivacyCamera
                                    : StatusContextTarget::PrivacyLocation);
                const RectF& pr = privacy_rects_dip_[static_cast<size_t>(cap)];
                anchor_rect = !pr.IsEmpty() ? LocalDipToScreenPx(pr)
                                            : RectI::FromXYWH(screen_pt.x, screen_pt.y, 1, 1);
            } else if (up_zone == HitZone::DndIndicator) {
                target = StatusContextTarget::Dnd;
                anchor_rect = !dnd_rect_dip_.IsEmpty()
                                  ? LocalDipToScreenPx(dnd_rect_dip_)
                                  : RectI::FromXYWH(screen_pt.x, screen_pt.y, 1, 1);
            } else if (up_zone == HitZone::ImeIndicator) {
                target = StatusContextTarget::Ime;
                anchor_rect = !ime_rect_dip_.IsEmpty()
                                  ? LocalDipToScreenPx(ime_rect_dip_)
                                  : RectI::FromXYWH(screen_pt.x, screen_pt.y, 1, 1);
            } else if (up_zone == HitZone::SystemPill) {
                if (up_pill_sub == PillSubZone::Network) {
                    target = StatusContextTarget::Network;
                    anchor_rect = !net_icon_rect_dip_.IsEmpty()
                                      ? LocalDipToScreenPx(net_icon_rect_dip_)
                                      : GetSystemPillScreenRect();
                } else if (up_pill_sub == PillSubZone::Battery && battery_snapshot_.has_battery) {
                    target = StatusContextTarget::Battery;
                    anchor_rect = !bat_icon_rect_dip_.IsEmpty()
                                      ? LocalDipToScreenPx(bat_icon_rect_dip_)
                                      : GetSystemPillScreenRect();
                } else {
                    target = StatusContextTarget::Volume;
                    anchor_rect = !vol_icon_rect_dip_.IsEmpty()
                                      ? LocalDipToScreenPx(vol_icon_rect_dip_)
                                      : GetSystemPillScreenRect();
                }
            } else {
                target = StatusContextTarget::Clock;
                anchor_rect = GetClockScreenRect();
            }

            status_context_menu_cb_(target, anchor_rect, screen_pt);
            event.handled = true;
            return;
        }
    }

    if ((event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Middle) &&
        (up_zone != HitZone::None || down_zone != HitZone::None || down_middle_zone != HitZone::None)) {
        event.handled = true;
    } else if (event.button == ui::MouseButton::Right && down_right_zone != HitZone::None) {
        event.handled = true;
    }
}

void StatusAreaStripView::OnMouseCaptureLost() {
    if (pressed_zone_ != HitZone::None || middle_pressed_zone_ != HitZone::None ||
        right_pressed_zone_ != HitZone::None || pressed_tray_index_.has_value() ||
        middle_pressed_tray_index_.has_value() || right_pressed_tray_index_.has_value() ||
        is_dragging_pinned_tray_) {
        const HitZone prev_left = pressed_zone_;
        const auto prev_left_tray = pressed_tray_index_;
        const HitZone prev_mid = middle_pressed_zone_;
        const auto prev_mid_tray = middle_pressed_tray_index_;
        const HitZone prev_right = right_pressed_zone_;
        const auto prev_right_tray = right_pressed_tray_index_;
        const bool was_dragging = is_dragging_pinned_tray_;
        pressed_zone_ = HitZone::None;
        middle_pressed_zone_ = HitZone::None;
        right_pressed_zone_ = HitZone::None;
        pressed_tray_index_.reset();
        middle_pressed_tray_index_.reset();
        right_pressed_tray_index_.reset();
        is_dragging_pinned_tray_ = false;
        drag_outside_to_unpin_ = false;
        if (was_dragging) {
            Invalidate();
        } else {
            InvalidateZone(prev_left, prev_left_tray);
            InvalidateZone(prev_mid, prev_mid_tray);
            InvalidateZone(prev_right, prev_right_tray);
        }
    }
}

void StatusAreaStripView::OnMouseDoubleClick(ui::MouseEvent& event) {
    std::optional<size_t> tray_idx;
    const HitZone zone = HitTestZone(event.local_pos_dip, &tray_idx);
    if (zone == HitZone::PinnedTrayIcon && tray_idx.has_value() &&
        *tray_idx < pinned_tray_entries_.size()) {
        last_tray_click_tick_ms_ = ::GetTickCount64();
        if (hover_tooltip_cb_) {
            hover_tooltip_cb_({});
        }
        const os::TrayIconEntry& dbl_target = pinned_tray_entries_[*tray_idx];
        if (os::IsDefenderAvailable() &&
            os::IsDefenderSystrayWindow(dbl_target.hwnd) &&
            !os::IsImmersiveShellRunning()) {
            if (ctx_.eventBus) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::SettingsDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.settingsTab = events::SettingsTargetTab::Security;
                ev.anchorMonitor = monitor_;
                ctx_.eventBus->Publish(ev);
            }
            event.handled = true;
            return;
        }
        POINT screen_pt{};
        ::GetCursorPos(&screen_pt);
        const PointI pt{screen_pt.x, screen_pt.y};
        if (pinned_tray_invoke_cb_) {
            const os::TrayIconEntry target = CloneTrayEntrySnapshot(dbl_target);
            pinned_tray_invoke_cb_(target, event.button, /*is_double_click=*/true, pt);
        } else {
            const UINT msg = (event.button == ui::MouseButton::Right)
                                 ? WM_RBUTTONDBLCLK
                                 : WM_LBUTTONDBLCLK;
            os::TrayProtocolParser::DispatchMouseCallback(dbl_target, msg, pt);
        }
        event.handled = true;
    }
}

void StatusAreaStripView::OnMouseWheel(ui::MouseEvent& event) {
    if (event.is_horizontal_wheel) {
        return;
    }

    const HitZone zone = HitTestZone(event.local_pos_dip);
    if (zone == HitZone::SystemPill) {
        AdjustVolumeByWheel(event.wheel_delta);
        if (hover_tooltip_cb_ && !is_half_hidden_mode_ && !quick_settings_open_) {
            TaskbarHoverTooltipTarget target{};
            target.monitor = monitor_;
            target.text = FormatVolumeTooltip(audio_snapshot_, I18n::GetLanguage());
            target.anchor_screen_rect = LocalDipToScreenPx(vol_icon_rect_dip_);
            hover_tooltip_cb_(target);
        }
        event.handled = true;
    }
}

void StatusAreaStripView::ToggleForegroundImeMode() noexcept {
    if (ime_slot_mode_ == ImeSlotMode::Hidden) {
        return;
    }

    if (ime_slot_mode_ == ImeSlotMode::ChineseIme &&
        !ime_is_chinese_ &&
        (::GetKeyState(VK_CAPITAL) & 0x0001) != 0) {
        (void)os::uiaccess::ToggleCapsLockWithFallback();
    }

    DWORD focus_tid = 0;
    const HWND target_hwnd = ResolveForegroundFocusWindow(&focus_tid);
    const HKL current_hkl = ::GetKeyboardLayout(focus_tid);
    const LANGID current_lang = (current_hkl != nullptr)
        ? LOWORD(reinterpret_cast<ULONG_PTR>(current_hkl))
        : 0u;
    const TsfKeyboardProfileSummary tsf = QueryTsfKeyboardProfileSummary(current_lang);

    if (target_hwnd != nullptr && ::IsWindow(target_hwnd) && !::IsHungAppWindow(target_hwnd)) {
        if (ResolveIsChineseIme(current_hkl, tsf)) {
            const HWND ime_hwnd = ::ImmGetDefaultIMEWnd(target_hwnd);
            if (ime_hwnd != nullptr && ::IsWindow(ime_hwnd) && !::IsHungAppWindow(ime_hwnd)) {
                const bool target_chinese = !ime_is_chinese_;
                LRESULT open_status = 0;
                (void)os::uiaccess::SendImeControlWithFallback(
                    ime_hwnd,
                    IMC_GETOPENSTATUS,
                    0,
                    50,
                    &open_status);

                if (target_chinese) {
                    if (open_status == 0) {
                        (void)os::uiaccess::SendImeControlWithFallback(
                            ime_hwnd,
                            IMC_SETOPENSTATUS,
                            1,
                            60,
                            nullptr);
                    }
                    LRESULT conv_mode = 0;
                    (void)os::uiaccess::SendImeControlWithFallback(
                        ime_hwnd,
                        IMC_GETCONVERSIONMODE,
                        0,
                        50,
                        &conv_mode);
                    conv_mode |= IME_CMODE_NATIVE;
                    (void)os::uiaccess::SendImeControlWithFallback(
                        ime_hwnd,
                        IMC_SETCONVERSIONMODE,
                        static_cast<LPARAM>(conv_mode),
                        60,
                        nullptr);
                } else {
                    LRESULT conv_mode = 0;
                    if (os::uiaccess::SendImeControlWithFallback(
                            ime_hwnd,
                            IMC_GETCONVERSIONMODE,
                            0,
                            50,
                            &conv_mode) &&
                        (conv_mode & IME_CMODE_NATIVE) != 0) {
                        conv_mode &= ~static_cast<LRESULT>(IME_CMODE_NATIVE);
                        (void)os::uiaccess::SendImeControlWithFallback(
                            ime_hwnd,
                            IMC_SETCONVERSIONMODE,
                            static_cast<LPARAM>(conv_mode),
                            60,
                            nullptr);
                    }
                    (void)os::uiaccess::SendImeControlWithFallback(
                        ime_hwnd,
                        IMC_SETOPENSTATUS,
                        0,
                        60,
                        nullptr);
                }
                if (is_primary_monitor_) {
                    ime_is_chinese_ = target_chinese;
                    InvalidateZone(HitZone::ImeIndicator);
                    if (ime_state_changed_cb_) {
                        ime_state_changed_cb_(GetImeSnapshot());
                    }
                    if (host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
                        ::PostMessageW(
                            host_hwnd_,
                            os::InputHookThread::kDefaultImeToggleCandidateMessage,
                            0,
                            0);
                    }
                } else if (ime_probe_requested_cb_) {
                    ime_probe_requested_cb_(
                        /*immediate=*/false,
                        ImeStateSnapshot{ImeSlotMode::ChineseIme, target_chinese});
                }
                return;
            }
        }

        std::array<HKL, 16> hkls{};
        const int count = ::GetKeyboardLayoutList(static_cast<int>(hkls.size()), hkls.data());
        int start_idx = 0;
        for (int i = 0; i < count; ++i) {
            if (hkls[i] == current_hkl) {
                start_idx = i + 1;
                break;
            }
        }
        for (int step = 0; step < count; ++step) {
            const HKL candidate = hkls[(start_idx + step) % count];
            if (candidate == nullptr || candidate == current_hkl) {
                continue;
            }
            if (tsf.valid &&
                !IsLegacyImmHkl(candidate) &&
                !tsf.HasEnabledHkl(candidate) &&
                !tsf.HasEnabledLang(LOWORD(reinterpret_cast<ULONG_PTR>(candidate)))) {
                continue;
            }
            (void)os::uiaccess::PostMessageWithFallback(
                target_hwnd,
                WM_INPUTLANGCHANGEREQUEST,
                0,
                reinterpret_cast<LPARAM>(candidate));
            if (is_primary_monitor_) {
                if (host_hwnd_ != nullptr && ::IsWindow(host_hwnd_)) {
                    ::PostMessageW(
                        host_hwnd_,
                        os::InputHookThread::kDefaultImeToggleCandidateMessage,
                        0,
                        0);
                }
            } else if (ime_probe_requested_cb_) {
                ime_probe_requested_cb_(/*immediate=*/false, std::nullopt);
            }
            break;
        }
    }
}

void StatusAreaStripView::InvokeTouchKeyboardToggle() noexcept {
    if (ctx_.threadPool) {
        ctx_.threadPool->PostMta([]() noexcept {
            ime_compat::ToggleTouchKeyboard();
        });
    } else {
        ime_compat::ToggleTouchKeyboard();
    }
}

void StatusAreaStripView::InvokePrivacySettings() {
    if (!ctx_.eventBus) {
        return;
    }
    events::RequestToggleFlyoutEvent ev{};
    ev.target = events::FlyoutKind::SettingsDialog;
    ev.mode = events::FlyoutToggleMode::OpenOnly;
    ev.anchorMonitor = monitor_;
    ev.settingsTab = events::SettingsTargetTab::Security;
    ctx_.eventBus->Publish(ev);
}

void StatusAreaStripView::InvokeQuickSettingsFlyout() {
    if (!ctx_.eventBus) {
        return;
    }

    events::RequestToggleFlyoutEvent ev{};
    ev.target = events::FlyoutKind::QuickSettings;
    ev.mode = events::FlyoutToggleMode::Toggle;
    ev.anchorMonitor = monitor_;
    ev.anchorButtonRect = os::Win32Window::ToWin32Rect(GetSystemPillScreenRect());
    ev.fromKeyboard = false;
    ctx_.eventBus->Publish(ev);
}

void StatusAreaStripView::InvokeCalendarFlyout() {
    if (!ctx_.eventBus) {
        return;
    }

    events::RequestToggleFlyoutEvent ev{};
    ev.target = events::FlyoutKind::Calendar;
    ev.mode = events::FlyoutToggleMode::Toggle;
    ev.anchorMonitor = monitor_;
    ev.anchorButtonRect = os::Win32Window::ToWin32Rect(GetClockScreenRect());
    ev.fromKeyboard = false;
    ctx_.eventBus->Publish(ev);
}

void StatusAreaStripView::AdjustVolumeByWheel(float wheel_delta) {
    if (std::abs(wheel_delta) < 0.01f) {
        return;
    }

    const int32_t step = static_cast<int32_t>(std::lround(wheel_delta * 2.0f));
    const int32_t effective_step = (step == 0) ? ((wheel_delta > 0.0f) ? 2 : -2) : step;

    if (ctx_.audioService) {
        const int32_t current_vol = ctx_.audioService->GetVolumePercent();
        const int32_t new_vol = std::clamp(current_vol + effective_step, 0, 100);
        if (new_vol > 0 && ctx_.audioService->IsMuted()) {
            ctx_.audioService->SetMuted(false, true /* suppressOsd = true */);
        }
        ctx_.audioService->SetVolumePercent(new_vol, true /* suppressOsd = true */);
        audio_snapshot_ = ctx_.audioService->GetSnapshot();
        audio_snapshot_.volume_percent = new_vol;
    } else {
        audio_snapshot_.volume_percent =
            std::clamp(audio_snapshot_.volume_percent + effective_step, 0, 100);
        audio_snapshot_.is_muted = (audio_snapshot_.volume_percent == 0);
    }

    last_wheel_volume_percent_ = audio_snapshot_.volume_percent;
    if (ctx_.eventBus) {
        events::ShowMiniOsdEvent osd_ev{};
        osd_ev.kind = (!audio_snapshot_.has_available_endpoint || audio_snapshot_.is_muted)
                          ? events::MiniOsdKind::Muted
                          : events::MiniOsdKind::Volume;
        osd_ev.valuePercent = audio_snapshot_.volume_percent;
        ctx_.eventBus->Publish(osd_ev);
    }
    InvalidateLocalRect(vol_icon_rect_dip_.IsEmpty() ? system_pill_rect_dip_ : vol_icon_rect_dip_);
}

std::wstring StatusAreaStripView::GetTooltipTextAt(PointF local_pos_dip) const {
    return QueryHoverTooltipTargetAt(local_pos_dip).text;
}

} // namespace liteshell::modules::taskbar
