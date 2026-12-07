#include "os/pch.h"
#include "plugins/screen_capture/record/RecordControlWindow.h"

#include "common/I18n.h"
#include "core/config/ThemeManager.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace liteshell::plugins::screen_capture {

namespace {

constexpr wchar_t kControlBarClassName[] = L"LiteShell_RecordControlBarWnd";
constexpr wchar_t kAudioPickerPopupClassName[] = L"LiteShell_RecordAudioPickerPopupWnd";

constexpr UINT_PTR kTimerIdClockTick = 1;
constexpr UINT kClockTickIntervalMs = 100;
constexpr UINT kMsgCloseAudioPopup = WM_APP + 0x61;

constexpr float kBarHeightDip = 46.0f;
constexpr float kPopupWidthDip = 300.0f;
constexpr float kPopupRowHeightDip = 34.0f;
constexpr float kPopupDividerHeightDip = 9.0f;
constexpr float kPopupPadDip = 6.0f;
constexpr size_t kPopupMaxVisibleMicRows = 7;
constexpr size_t kPopupMaxVisibleAppRows = 6;

[[nodiscard]] RectI ClampRectToMonitorWorkArea(const RectI& desired, HMONITOR mon) noexcept {
    if (mon == nullptr) {
        const RECT rc = os::Win32Window::ToWin32Rect(desired);
        mon = ::MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon == nullptr || ::GetMonitorInfoW(mon, &mi) == FALSE) {
        return desired;
    }
    const RectI wa = os::Win32Window::FromWin32Rect(mi.rcWork);
    const int32_t w = desired.Width();
    const int32_t h = desired.Height();
    const int32_t max_x = (std::max)(wa.left, wa.right - w);
    const int32_t max_y = (std::max)(wa.top, wa.bottom - h);
    const int32_t x = std::clamp(desired.left, wa.left, max_x);
    const int32_t y = std::clamp(desired.top, wa.top, max_y);
    return RectI::FromXYWH(x, y, w, h);
}

struct BarLayoutMetrics {
    float mic_toggle_w{82.0f};
    float desk_toggle_w{102.0f};
    float cancel_w{68.0f};
    float pause_w{80.0f};
    float ready_bar_w{522.0f};
    float active_bar_w{568.0f};
    float ready_right_divider_x{433.5f};
    float active_mid_divider_x{305.5f};
};

[[nodiscard]] BarLayoutMetrics ComputeBarLayoutMetrics() noexcept {
    BarLayoutMetrics m{};
    if (I18n::IsEnglish()) {
        m.mic_toggle_w = 110.0f;
        m.desk_toggle_w = 118.0f;
        m.cancel_w = 80.0f;
        m.pause_w = 92.0f;
    }
    const float mic_total = m.mic_toggle_w + 26.0f;
    const float desk_total = m.desk_toggle_w + 26.0f;

    const float ready_after_audio = 183.0f + mic_total + 6.0f + desk_total;
    m.ready_right_divider_x = ready_after_audio + 8.5f;
    m.ready_bar_w = ready_after_audio + 17.0f + m.cancel_w + 12.0f;

    const float active_after_stop = 131.0f + m.pause_w + 6.0f + 80.0f;
    m.active_mid_divider_x = active_after_stop + 8.5f;
    m.active_bar_w = active_after_stop + 17.0f + mic_total + 6.0f + desk_total + 12.0f;
    return m;
}

[[nodiscard]] D2D1_RECT_F ToD2DRect(const RectF& r) noexcept {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

[[nodiscard]] std::wstring FormatDurationText(uint64_t total_seconds) {
    const uint64_t hours = total_seconds / 3600ULL;
    const uint64_t minutes = (total_seconds % 3600ULL) / 60ULL;
    const uint64_t seconds = total_seconds % 60ULL;
    if (hours > 0) {
        return std::format(L"{:02}:{:02}:{:02}", hours, minutes, seconds);
    }
    return std::format(L"{:02}:{:02}", minutes, seconds);
}

[[nodiscard]] bool IsProcessStillAlive(uint32_t pid) noexcept {
    if (pid == 0) {
        return false;
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return false;
    }
    DWORD exit_code = 0;
    const bool alive = (::GetExitCodeProcess(proc, &exit_code) != FALSE && exit_code == STILL_ACTIVE);
    ::CloseHandle(proc);
    return alive;
}

void ApplySurfaceAppearance(const ShellHostContext& ctx, os::Win32Window& wnd) noexcept {
    if (ctx.themeManager != nullptr) {
        (void)ctx.themeManager->ApplyWindowMaterial(wnd.GetHwnd(), core::ShellSurfaceKind::Plugin, true);
    } else {
        (void)wnd.SetDarkModeAttribute(true);
        (void)wnd.SetCornerPreference(os::WindowCornerMode::Round);
        (void)wnd.ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
    }
}

[[nodiscard]] ColorRgba ResolveCardFillColor(const ShellHostContext& ctx) noexcept {
    if (ctx.themeManager != nullptr) {
        const auto theme = ctx.themeManager->GetResolvedTheme();
        return core::ThemeManager::ResolveWindowSurfaceTint(
            theme, core::ShellSurfaceKind::Plugin, true, true);
    }
    return ColorRgba{0.12f, 0.12f, 0.14f, 0.88f};
}

void DrawAlignedText(
    ID2D1RenderTarget* rt,
    core::BrushAndFontCache* cache,
    std::wstring_view text,
    core::TextFormatRole role,
    const RectF& bounds,
    ID2D1Brush* brush,
    DWRITE_TEXT_ALIGNMENT h_align = DWRITE_TEXT_ALIGNMENT_CENTER,
    bool ellipsis = true) {
    if (rt == nullptr || cache == nullptr || brush == nullptr || text.empty() || bounds.IsEmpty()) {
        return;
    }
    auto layout = cache->CreateTextLayout(text, role, bounds.Width(), bounds.Height(), ellipsis);
    if (layout == nullptr) {
        return;
    }
    (void)layout->SetTextAlignment(h_align);
    (void)layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    rt->DrawTextLayout(D2D1::Point2F(bounds.left, bounds.top), layout.Get(), brush);
}

// ============================================================================
// Unified Audio Source Picker Popup (Microphone Endpoint OR System/App Scope)
// ============================================================================

enum class AudioPopupKind : uint8_t {
    None = 0,
    Microphone = 1,
    DesktopAudio = 2,
};

class AudioSourcePickerPopup final : public os::Win32Window {
public:
    using SelectMicCallback = std::function<void(const std::wstring& device_id)>;
    using SelectSystemAllCallback = std::function<void()>;
    using ToggleAppCallback = std::function<void(const AudioAppCandidate& app)>;

    AudioSourcePickerPopup() = default;
    ~AudioSourcePickerPopup() noexcept override {
        ClosePopup();
    }

    [[nodiscard]] AudioPopupKind GetKind() const noexcept {
        return IsValid() ? kind_ : AudioPopupKind::None;
    }

    [[nodiscard]] bool OpenMicrophonePopup(
        const ShellHostContext& ctx,
        HWND owner_bar_hwnd,
        const RectI& anchor_screen_rect,
        std::vector<AudioMicCandidate> candidates,
        const std::wstring& selected_device_id,
        SelectMicCallback on_select_mic) {
        ClosePopup();

        ctx_ = ctx;
        owner_bar_hwnd_ = owner_bar_hwnd;
        kind_ = AudioPopupKind::Microphone;
        mic_candidates_ = std::move(candidates);
        selected_mic_id_ = selected_device_id;
        on_select_mic_ = std::move(on_select_mic);

        // If saved device was unplugged, highlight default entry
        const bool found = std::any_of(
            mic_candidates_.begin(),
            mic_candidates_.end(),
            [&](const AudioMicCandidate& c) { return c.device_id == selected_mic_id_; });
        if (!found) {
            selected_mic_id_.clear();
        }

        const size_t visible_rows = mic_candidates_.empty()
                                        ? 1u
                                        : (std::min)(mic_candidates_.size(), kPopupMaxVisibleMicRows);
        const float height_dip =
            kPopupPadDip * 2.0f + static_cast<float>(visible_rows) * kPopupRowHeightDip;
        return CreateAndShowPopupWindow(anchor_screen_rect, height_dip);
    }

    [[nodiscard]] bool OpenDesktopAudioPopup(
        const ShellHostContext& ctx,
        HWND owner_bar_hwnd,
        const RectI& anchor_screen_rect,
        std::vector<AudioAppCandidate> app_candidates,
        DesktopAudioScope current_scope,
        const std::vector<AudioAppCandidate>& checked_apps,
        SelectSystemAllCallback on_select_system_all,
        ToggleAppCallback on_toggle_app) {
        ClosePopup();

        ctx_ = ctx;
        owner_bar_hwnd_ = owner_bar_hwnd;
        kind_ = AudioPopupKind::DesktopAudio;
        app_candidates_ = std::move(app_candidates);
        on_select_system_all_ = std::move(on_select_system_all);
        on_toggle_app_ = std::move(on_toggle_app);
        SyncDesktopSelection(current_scope, checked_apps, /*repaint=*/false);

        const size_t visible_app_rows =
            app_candidates_.empty()
                ? 1u
                : (std::min)(app_candidates_.size(), kPopupMaxVisibleAppRows);
        const float height_dip =
            kPopupPadDip * 2.0f +
            kPopupRowHeightDip +
            kPopupDividerHeightDip +
            static_cast<float>(visible_app_rows) * kPopupRowHeightDip;
        return CreateAndShowPopupWindow(anchor_screen_rect, height_dip);
    }

    void SyncDesktopSelection(
        DesktopAudioScope scope,
        const std::vector<AudioAppCandidate>& checked_apps,
        bool repaint = true) {
        desktop_scope_ = scope;
        checked_pids_.clear();
        if (scope == DesktopAudioScope::SelectedApps) {
            for (const auto& app : checked_apps) {
                checked_pids_.insert(app.pid);
            }
        }
        if (repaint && IsValid()) {
            surface_.Invalidate();
            RenderPopup();
        }
    }

    void ClosePopup() noexcept {
        surface_.Shutdown();
        if (IsValid()) {
            Destroy();
        }
        kind_ = AudioPopupKind::None;
        mic_candidates_.clear();
        mic_candidates_.shrink_to_fit();
        selected_mic_id_.clear();
        app_candidates_.clear();
        app_candidates_.shrink_to_fit();
        checked_pids_.clear();
        on_select_mic_ = {};
        on_select_system_all_ = {};
        on_toggle_app_ = {};
        hover_row_ = kHitNone;
        scroll_offset_dip_ = 0.0f;
        tracking_leave_ = false;
    }

    void OnDeviceLostRecovered() {
        if (IsValid()) {
            (void)surface_.RecreateSurfaceResources();
            surface_.Invalidate();
            RenderPopup();
        }
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        switch (msg) {
            case WM_ACTIVATE: {
                if (LOWORD(wparam) == WA_INACTIVE) {
                    const HWND newly_active = reinterpret_cast<HWND>(lparam);
                    if (newly_active != owner_bar_hwnd_ && owner_bar_hwnd_ != nullptr) {
                        ::PostMessageW(owner_bar_hwnd_, kMsgCloseAudioPopup, 0, 0);
                    }
                }
                return 0;
            }

            case WM_CLOSE: {
                if (owner_bar_hwnd_ != nullptr) {
                    ::PostMessageW(owner_bar_hwnd_, kMsgCloseAudioPopup, 0, 0);
                }
                return 0;
            }

            case WM_SYSKEYDOWN: {
                if (wparam == VK_F4 && owner_bar_hwnd_ != nullptr) {
                    ::PostMessageW(owner_bar_hwnd_, kMsgCloseAudioPopup, 0, 0);
                    return 0;
                }
                break;
            }

            case WM_KEYDOWN: {
                if (wparam == VK_ESCAPE && owner_bar_hwnd_ != nullptr) {
                    ::PostMessageW(owner_bar_hwnd_, kMsgCloseAudioPopup, 0, 0);
                    return 0;
                }
                break;
            }

            case WM_MOUSEMOVE: {
                if (!tracking_leave_) {
                    TRACKMOUSEEVENT tme{};
                    tme.cbSize = sizeof(tme);
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = GetHwnd();
                    tracking_leave_ = (::TrackMouseEvent(&tme) != FALSE);
                }
                const PointF pt_dip{
                    PxToDip(GET_X_LPARAM(lparam)),
                    PxToDip(GET_Y_LPARAM(lparam)),
                };
                const int new_hover = HitTestRow(pt_dip);
                if (new_hover != hover_row_) {
                    hover_row_ = new_hover;
                    surface_.Invalidate();
                    RenderPopup();
                }
                return 0;
            }

            case WM_MOUSELEAVE: {
                tracking_leave_ = false;
                if (hover_row_ != kHitNone) {
                    hover_row_ = kHitNone;
                    surface_.Invalidate();
                    RenderPopup();
                }
                return 0;
            }

            case WM_MOUSEWHEEL: {
                const float max_scroll = ComputeMaxScrollDip();
                if (max_scroll > 0.0f) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
                    scroll_offset_dip_ = std::clamp(
                        scroll_offset_dip_ -
                            (static_cast<float>(delta) / 120.0f) * kPopupRowHeightDip,
                        0.0f,
                        max_scroll);
                    surface_.Invalidate();
                    RenderPopup();
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const PointF pt_dip{
                    PxToDip(GET_X_LPARAM(lparam)),
                    PxToDip(GET_Y_LPARAM(lparam)),
                };
                const int hit = HitTestRow(pt_dip);
                if (kind_ == AudioPopupKind::Microphone) {
                    if (hit >= 0 && static_cast<size_t>(hit) < mic_candidates_.size()) {
                        selected_mic_id_ = mic_candidates_[static_cast<size_t>(hit)].device_id;
                        if (on_select_mic_) {
                            const std::wstring chosen = selected_mic_id_;
                            on_select_mic_(chosen);
                        }
                        if (owner_bar_hwnd_ != nullptr) {
                            ::PostMessageW(owner_bar_hwnd_, kMsgCloseAudioPopup, 0, 0);
                        }
                    }
                } else if (kind_ == AudioPopupKind::DesktopAudio) {
                    if (hit == kHitSystemAllRow) {
                        if (on_select_system_all_) {
                            on_select_system_all_();
                        }
                    } else if (hit >= 0 && static_cast<size_t>(hit) < app_candidates_.size()) {
                        if (on_toggle_app_) {
                            const AudioAppCandidate clicked =
                                app_candidates_[static_cast<size_t>(hit)];
                            on_toggle_app_(clicked);
                        }
                    }
                }
                return 0;
            }

            case WM_SETCURSOR: {
                if (LOWORD(lparam) == HTCLIENT) {
                    ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                    return TRUE;
                }
                break;
            }

            case WM_ERASEBKGND:
                return 1;

            default:
                break;
        }
        return Win32Window::HandleMessage(msg, wparam, lparam);
    }

    void OnPaint() override {
        PAINTSTRUCT ps{};
        ::BeginPaint(GetHwnd(), &ps);
        ::EndPaint(GetHwnd(), &ps);
        surface_.Invalidate();
        RenderPopup();
    }

private:
    static constexpr int kHitNone = -1;
    static constexpr int kHitSystemAllRow = -2;

    [[nodiscard]] bool CreateAndShowPopupWindow(
        const RectI& anchor_screen_rect,
        float height_dip) {
        const RECT anchor_rc = ToWin32Rect(anchor_screen_rect);
        HMONITOR mon = ::MonitorFromRect(&anchor_rc, MONITOR_DEFAULTTONEAREST);
        const uint32_t target_dpi = GetDpiForMonitorSafe(mon);

        const int32_t w_px = DipToPhysical(kPopupWidthDip, target_dpi);
        const int32_t h_px = DipToPhysical(height_dip, target_dpi);

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RectI work_area = RectI::FromXYWH(0, 0, 1920, 1080);
        if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
            work_area = FromWin32Rect(mi.rcWork);
        }

        const int32_t gap_px = DipToPhysical(6.0f, target_dpi);
        int32_t x_px = anchor_screen_rect.left;
        if (x_px + w_px > work_area.right) {
            x_px = work_area.right - w_px;
        }
        if (x_px < work_area.left) {
            x_px = work_area.left;
        }

        const int32_t avail_below = work_area.bottom - (anchor_screen_rect.bottom + gap_px);
        const int32_t avail_above = (anchor_screen_rect.top - gap_px) - work_area.top;
        const int32_t min_usable_h_px = DipToPhysical(
            kPopupPadDip * 2.0f + kPopupRowHeightDip * 2.0f +
                (kind_ == AudioPopupKind::DesktopAudio ? kPopupDividerHeightDip : 0.0f),
            target_dpi);

        int32_t final_h_px = (std::min)(h_px, (std::max)(1, work_area.Height()));
        int32_t y_px = anchor_screen_rect.bottom + gap_px;
        if (y_px + final_h_px > work_area.bottom) {
            if (avail_above >= final_h_px) {
                y_px = anchor_screen_rect.top - gap_px - final_h_px;
            } else if (avail_above > avail_below) {
                if (avail_above >= min_usable_h_px) {
                    final_h_px = (std::min)(final_h_px, avail_above);
                    y_px = anchor_screen_rect.top - gap_px - final_h_px;
                } else {
                    y_px = work_area.top;
                }
            } else {
                if (avail_below >= min_usable_h_px) {
                    final_h_px = (std::min)(final_h_px, avail_below);
                    y_px = anchor_screen_rect.bottom + gap_px;
                } else {
                    y_px = work_area.bottom - final_h_px;
                }
            }
        }
        if (y_px + final_h_px > work_area.bottom) {
            y_px = work_area.bottom - final_h_px;
        }
        if (y_px < work_area.top) {
            y_px = work_area.top;
        }

        os::WindowCreateParams params{};
        params.class_name = kAudioPickerPopupClassName;
        params.window_name = L"";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        params.bounds = RectI::FromXYWH(x_px, y_px, w_px, final_h_px);
        params.cursor = ::LoadCursorW(nullptr, IDC_ARROW);

        if (!Create(params)) {
            return false;
        }

        (void)::SetWindowDisplayAffinity(GetHwnd(), WDA_EXCLUDEFROMCAPTURE);
        ApplySurfaceAppearance(ctx_, *this);

        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), w_px, final_h_px, GetDpi())) {
            Destroy();
            return false;
        }

        surface_.Invalidate();
        Show(SW_SHOW);
        (void)ForceActivateWindow();
        RenderPopup();
        return true;
    }

    [[nodiscard]] float ComputeMaxScrollDip() const noexcept {
        const SizeF sz = GetClientSizeDip();
        if (kind_ == AudioPopupKind::Microphone) {
            const float viewport_h = (sz.height > 0.0f)
                ? (std::max)(0.0f, sz.height - kPopupPadDip * 2.0f)
                : static_cast<float>(kPopupMaxVisibleMicRows) * kPopupRowHeightDip;
            const float content_h = static_cast<float>(mic_candidates_.size()) * kPopupRowHeightDip;
            return (std::max)(0.0f, content_h - viewport_h);
        }
        if (kind_ == AudioPopupKind::DesktopAudio) {
            const float header_h = kPopupPadDip * 2.0f + kPopupRowHeightDip + kPopupDividerHeightDip;
            const float viewport_h = (sz.height > 0.0f)
                ? (std::max)(0.0f, sz.height - header_h)
                : static_cast<float>(kPopupMaxVisibleAppRows) * kPopupRowHeightDip;
            const float content_h = static_cast<float>(app_candidates_.size()) * kPopupRowHeightDip;
            return (std::max)(0.0f, content_h - viewport_h);
        }
        return 0.0f;
    }

    [[nodiscard]] int HitTestRow(PointF pt_dip) const noexcept {
        const SizeF sz = GetClientSizeDip();
        const RectF content{
            kPopupPadDip,
            kPopupPadDip,
            sz.width - kPopupPadDip,
            sz.height - kPopupPadDip,
        };
        if (!content.Contains(pt_dip)) {
            return kHitNone;
        }

        if (kind_ == AudioPopupKind::Microphone) {
            if (mic_candidates_.empty()) {
                return kHitNone;
            }
            const float rel_y = (pt_dip.y - content.top) + scroll_offset_dip_;
            if (rel_y < 0.0f) {
                return kHitNone;
            }
            const size_t idx = static_cast<size_t>(rel_y / kPopupRowHeightDip);
            return idx < mic_candidates_.size() ? static_cast<int>(idx) : kHitNone;
        }

        if (kind_ == AudioPopupKind::DesktopAudio) {
            const float sys_bottom = content.top + kPopupRowHeightDip;
            if (pt_dip.y < sys_bottom) {
                return kHitSystemAllRow;
            }
            const float apps_top = sys_bottom + kPopupDividerHeightDip;
            if (pt_dip.y < apps_top || app_candidates_.empty()) {
                return kHitNone;
            }
            const float rel_y = (pt_dip.y - apps_top) + scroll_offset_dip_;
            if (rel_y < 0.0f) {
                return kHitNone;
            }
            const size_t idx = static_cast<size_t>(rel_y / kPopupRowHeightDip);
            return idx < app_candidates_.size() ? static_cast<int>(idx) : kHitNone;
        }

        return kHitNone;
    }

    void DrawCheckBadge(
        ID2D1DeviceContext* dc,
        core::BrushAndFontCache* cache,
        const RectF& box_rect,
        bool checked,
        bool circular) {
        ID2D1SolidColorBrush* border_brush = cache->GetBrush(core::ThemeBrushRole::BorderSubtle);
        if (circular) {
            const D2D1_ELLIPSE el = D2D1::Ellipse(
                D2D1::Point2F(box_rect.Center().x, box_rect.Center().y),
                box_rect.Width() * 0.5f,
                box_rect.Height() * 0.5f);
            if (checked) {
                if (auto* acc = cache->GetBrush(core::ThemeBrushRole::Accent)) {
                    dc->FillEllipse(el, acc);
                }
                if (auto* dot = cache->GetBrush(core::ThemeBrushRole::AccentText)) {
                    dc->FillEllipse(
                        D2D1::Ellipse(
                            D2D1::Point2F(box_rect.Center().x, box_rect.Center().y),
                            3.5f,
                            3.5f),
                        dot);
                }
            } else if (border_brush != nullptr) {
                dc->DrawEllipse(el, border_brush, 1.0f);
            }
        } else {
            if (checked) {
                if (auto* acc = cache->GetBrush(core::ThemeBrushRole::Accent)) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(ToD2DRect(box_rect), 4.0f, 4.0f), acc);
                }
                cache->DrawIconGlyph(
                    dc,
                    core::FluentIconGlyph::CheckMark,
                    box_rect,
                    core::ThemeBrushRole::AccentText,
                    11.0f);
            } else if (border_brush != nullptr) {
                dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(ToD2DRect(box_rect), 4.0f, 4.0f),
                    border_brush,
                    1.0f);
            }
        }
    }

    void RenderPopup() {
        if (!IsValid() || ctx_.brushFontCache == nullptr) {
            return;
        }
        if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
            return;
        }

        ID2D1DeviceContext* dc = surface_.GetDeviceContext();
        auto* cache = ctx_.brushFontCache;
        const SizeF sz = surface_.GetSizeDip();
        const RectF full_rect{0.0f, 0.0f, sz.width, sz.height};

        ID2D1SolidColorBrush* bg_brush = cache->GetOrCreateSolidBrush(ResolveCardFillColor(ctx_));
        ID2D1SolidColorBrush* border_brush = cache->GetBrush(core::ThemeBrushRole::BorderSubtle);
        if (bg_brush != nullptr) {
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(ToD2DRect(full_rect.Deflate(ThicknessF{0.5f})), 8.0f, 8.0f),
                bg_brush);
        }
        if (border_brush != nullptr) {
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(ToD2DRect(full_rect.Deflate(ThicknessF{0.5f})), 8.0f, 8.0f),
                border_brush,
                1.0f);
        }

        const RectF content{
            kPopupPadDip,
            kPopupPadDip,
            sz.width - kPopupPadDip,
            sz.height - kPopupPadDip,
        };

        if (kind_ == AudioPopupKind::Microphone) {
            core::PushPixelSnappedClip(dc, content);
            if (mic_candidates_.empty()) {
                DrawAlignedText(
                    dc,
                    cache,
                    TrZhEn(L"未检测到可用麦克风", L"No microphone detected"),
                    core::TextFormatRole::Caption,
                    content,
                    cache->GetBrush(core::ThemeBrushRole::TextSecondary),
                    DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                for (size_t i = 0; i < mic_candidates_.size(); ++i) {
                    const float row_top =
                        content.top + static_cast<float>(i) * kPopupRowHeightDip - scroll_offset_dip_;
                    const RectF row_rect =
                        RectF::FromXYWH(content.left, row_top, content.Width(), kPopupRowHeightDip);
                    if (row_rect.bottom <= content.top || row_rect.top >= content.bottom) {
                        continue;
                    }

                    if (static_cast<int>(i) == hover_row_) {
                        if (auto* hover_b = cache->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
                            dc->FillRoundedRectangle(
                                D2D1::RoundedRect(
                                    ToD2DRect(row_rect.Deflate(ThicknessF{2.0f, 1.0f})), 5.0f, 5.0f),
                                hover_b);
                        }
                    }

                    const auto& mic = mic_candidates_[i];
                    const bool selected = (mic.device_id == selected_mic_id_);
                    const RectF badge_rect = RectF::FromXYWH(
                        row_rect.left + 8.0f,
                        row_rect.top + (kPopupRowHeightDip - 16.0f) * 0.5f,
                        16.0f,
                        16.0f);
                    DrawCheckBadge(dc, cache, badge_rect, selected, /*circular=*/true);

                    const RectF text_rect{
                        badge_rect.right + 8.0f,
                        row_rect.top,
                        row_rect.right - 8.0f,
                        row_rect.bottom,
                    };
                    DrawAlignedText(
                        dc,
                        cache,
                        mic.display_name,
                        core::TextFormatRole::Body,
                        text_rect,
                        cache->GetBrush(core::ThemeBrushRole::TextPrimary),
                        DWRITE_TEXT_ALIGNMENT_LEADING,
                        true);
                }
            }
            dc->PopAxisAlignedClip();
        } else if (kind_ == AudioPopupKind::DesktopAudio) {
            // 1. Pinned Top Row: "全部系统音频"
            const RectF sys_row =
                RectF::FromXYWH(content.left, content.top, content.Width(), kPopupRowHeightDip);
            if (hover_row_ == kHitSystemAllRow) {
                if (auto* hover_b = cache->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            ToD2DRect(sys_row.Deflate(ThicknessF{2.0f, 1.0f})), 5.0f, 5.0f),
                        hover_b);
                }
            }

            const bool sys_checked =
                (desktop_scope_ == DesktopAudioScope::SystemAll || checked_pids_.empty());
            const RectF sys_badge = RectF::FromXYWH(
                sys_row.left + 8.0f,
                sys_row.top + (kPopupRowHeightDip - 16.0f) * 0.5f,
                16.0f,
                16.0f);
            DrawCheckBadge(dc, cache, sys_badge, sys_checked, /*circular=*/true);

            const RectF sys_text{
                sys_badge.right + 8.0f,
                sys_row.top,
                sys_row.right - 8.0f,
                sys_row.bottom,
            };
            DrawAlignedText(
                dc,
                cache,
                TrZhEn(L"全部系统音频", L"All system audio"),
                core::TextFormatRole::Body,
                sys_text,
                cache->GetBrush(core::ThemeBrushRole::TextPrimary),
                DWRITE_TEXT_ALIGNMENT_LEADING,
                true);

            // 2. Horizontal Divider
            const float div_y = std::floor(sys_row.bottom + kPopupDividerHeightDip * 0.5f) + 0.5f;
            if (border_brush != nullptr) {
                dc->DrawLine(
                    D2D1::Point2F(content.left + 6.0f, div_y),
                    D2D1::Point2F(content.right - 6.0f, div_y),
                    border_brush,
                    1.0f);
            }

            // 3. Scrollable Per-Application Multi-Select List
            const RectF apps_clip{
                content.left,
                sys_row.bottom + kPopupDividerHeightDip,
                content.right,
                content.bottom,
            };
            core::PushPixelSnappedClip(dc, apps_clip);

            if (app_candidates_.empty()) {
                DrawAlignedText(
                    dc,
                    cache,
                    TrZhEn(L"当前无活跃音频应用", L"No active audio apps"),
                    core::TextFormatRole::Caption,
                    apps_clip,
                    cache->GetBrush(core::ThemeBrushRole::TextSecondary),
                    DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                for (size_t i = 0; i < app_candidates_.size(); ++i) {
                    const float row_top =
                        apps_clip.top + static_cast<float>(i) * kPopupRowHeightDip -
                        scroll_offset_dip_;
                    const RectF row_rect =
                        RectF::FromXYWH(apps_clip.left, row_top, apps_clip.Width(), kPopupRowHeightDip);
                    if (row_rect.bottom <= apps_clip.top || row_rect.top >= apps_clip.bottom) {
                        continue;
                    }

                    if (static_cast<int>(i) == hover_row_) {
                        if (auto* hover_b = cache->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
                            dc->FillRoundedRectangle(
                                D2D1::RoundedRect(
                                    ToD2DRect(row_rect.Deflate(ThicknessF{2.0f, 1.0f})), 5.0f, 5.0f),
                                hover_b);
                        }
                    }

                    const auto& app = app_candidates_[i];
                    const bool checked =
                        (desktop_scope_ == DesktopAudioScope::SelectedApps) &&
                        checked_pids_.contains(app.pid);

                    const RectF box_rect = RectF::FromXYWH(
                        row_rect.left + 8.0f,
                        row_rect.top + (kPopupRowHeightDip - 16.0f) * 0.5f,
                        16.0f,
                        16.0f);
                    DrawCheckBadge(dc, cache, box_rect, checked, /*circular=*/false);

                    if (app.is_active_now) {
                        if (auto* ok_b = cache->GetBrush(core::ThemeBrushRole::Success)) {
                            dc->FillEllipse(
                                D2D1::Ellipse(
                                    D2D1::Point2F(row_rect.right - 10.0f, row_rect.Center().y),
                                    3.0f,
                                    3.0f),
                                ok_b);
                        }
                    }

                    std::wstring row_label = app.display_name;
                    if (!app.window_title.empty() && app.window_title != app.display_name) {
                        row_label += L"  —  ";
                        row_label += app.window_title;
                    }

                    const RectF text_rect{
                        box_rect.right + 8.0f,
                        row_rect.top,
                        row_rect.right - (app.is_active_now ? 20.0f : 8.0f),
                        row_rect.bottom,
                    };
                    DrawAlignedText(
                        dc,
                        cache,
                        row_label,
                        core::TextFormatRole::Body,
                        text_rect,
                        cache->GetBrush(core::ThemeBrushRole::TextPrimary),
                        DWRITE_TEXT_ALIGNMENT_LEADING,
                        true);
                }
            }
            dc->PopAxisAlignedClip();
        }

        (void)surface_.EndDrawAndPresent(false);
    }

    ShellHostContext ctx_{};
    HWND owner_bar_hwnd_{nullptr};
    core::SwapChainSurface surface_;
    AudioPopupKind kind_{AudioPopupKind::None};

    std::vector<AudioMicCandidate> mic_candidates_;
    std::wstring selected_mic_id_;
    SelectMicCallback on_select_mic_;

    std::vector<AudioAppCandidate> app_candidates_;
    DesktopAudioScope desktop_scope_{DesktopAudioScope::SystemAll};
    std::unordered_set<uint32_t> checked_pids_;
    SelectSystemAllCallback on_select_system_all_;
    ToggleAppCallback on_toggle_app_;

    int hover_row_{kHitNone};
    float scroll_offset_dip_{0.0f};
    bool tracking_leave_{false};
};

// ============================================================================
// Control Bar Hit Targets & States
// ============================================================================

enum class BarPhase : uint8_t {
    Ready = 0,
    Recording = 1,
    Paused = 2,
};

enum class ControlId : uint8_t {
    None = 0,
    StartBtn,
    MicToggle,
    MicDropdown,
    DesktopAudioToggle,
    DesktopAudioDropdown,
    CancelBtn,
    PauseResumeBtn,
    StopBtn,
};

struct ControlSlot {
    ControlId id{ControlId::None};
    RectF rect_dip{};
    bool enabled{true};
};

} // namespace

struct RecordControlWindow::Impl {
    ShellHostContext ctx_{};
    SelectionResult selection_{};
    std::shared_ptr<const CaptureClock> clock_;
    RecordControlCallbacks callbacks_{};
    core::SwapChainSurface surface_;

    BarPhase phase_{BarPhase::Ready};
    bool mic_enabled_{false};          // Default OFF
    std::wstring mic_device_id_;       // Empty = System Default Microphone
    bool desktop_audio_enabled_{true}; // Default ON (master mute/unmute, preserves scope!)
    DesktopAudioScope desktop_scope_{DesktopAudioScope::SystemAll};
    std::vector<AudioAppCandidate> selected_apps_;

    uint64_t displayed_seconds_{0};
    ControlId hovered_control_{ControlId::None};
    ControlId pressed_control_{ControlId::None};
    bool tracking_mouse_leave_{false};

    bool dragging_window_{false};
    POINT drag_start_screen_pt_{};
    RectI drag_start_window_bounds_{};

    std::vector<ControlSlot> slots_;
    std::unique_ptr<AudioSourcePickerPopup> picker_popup_;

    [[nodiscard]] bool IsAudioOnlyMode() const noexcept {
        return selection_.shape == SelectionShape::AudioOnly;
    }

    [[nodiscard]] AudioCaptureConfig BuildAudioConfig() const {
        AudioCaptureConfig cfg{};
        cfg.enable_microphone = mic_enabled_;
        cfg.microphone_device_id = mic_device_id_;
        cfg.enable_desktop_audio = desktop_audio_enabled_;
        if (desktop_scope_ == DesktopAudioScope::SelectedApps && !selected_apps_.empty()) {
            cfg.desktop_scope = DesktopAudioScope::SelectedApps;
            cfg.selected_apps = selected_apps_;
        } else {
            cfg.desktop_scope = DesktopAudioScope::SystemAll;
        }
        return cfg;
    }

    [[nodiscard]] bool CanStartCapture() const noexcept {
        if (IsAudioOnlyMode()) {
            const bool has_desk =
                desktop_audio_enabled_ &&
                (desktop_scope_ == DesktopAudioScope::SystemAll || !selected_apps_.empty());
            return mic_enabled_ || has_desk;
        }
        return true;
    }

    [[nodiscard]] float GetCurrentBarWidthDip() const noexcept {
        const BarLayoutMetrics m = ComputeBarLayoutMetrics();
        return phase_ == BarPhase::Ready ? m.ready_bar_w : m.active_bar_w;
    }

    void PruneDeadSelectedApps() {
        std::erase_if(selected_apps_, [](const AudioAppCandidate& app) {
            return !IsProcessStillAlive(app.pid);
        });
        if (desktop_scope_ == DesktopAudioScope::SelectedApps && selected_apps_.empty()) {
            desktop_scope_ = DesktopAudioScope::SystemAll;
        }
    }

    void NotifyLiveAudioConfigChangedIfActive() const {
        if (phase_ != BarPhase::Ready && callbacks_.on_audio_config_changed) {
            callbacks_.on_audio_config_changed(BuildAudioConfig());
        }
    }

    void RebuildControlSlots() {
        slots_.clear();
        const BarLayoutMetrics m = ComputeBarLayoutMetrics();
        const float top = 7.0f;
        const float h = kBarHeightDip - 14.0f; // 32 DIP

        if (phase_ == BarPhase::Ready) {
            float x = 28.0f;
            slots_.push_back(ControlSlot{
                ControlId::StartBtn, RectF::FromXYWH(x, top, 76.0f, h), CanStartCapture()});
            x += 76.0f + 8.0f + 54.0f + 17.0f; // x = 183

            slots_.push_back(ControlSlot{
                ControlId::MicToggle, RectF::FromXYWH(x, top, m.mic_toggle_w, h), true});
            slots_.push_back(ControlSlot{
                ControlId::MicDropdown, RectF::FromXYWH(x + m.mic_toggle_w, top, 26.0f, h), true});
            x += (m.mic_toggle_w + 26.0f) + 6.0f;

            slots_.push_back(ControlSlot{
                ControlId::DesktopAudioToggle, RectF::FromXYWH(x, top, m.desk_toggle_w, h), true});
            slots_.push_back(ControlSlot{
                ControlId::DesktopAudioDropdown, RectF::FromXYWH(x + m.desk_toggle_w, top, 26.0f, h), true});
            x += (m.desk_toggle_w + 26.0f) + 17.0f;

            slots_.push_back(ControlSlot{
                ControlId::CancelBtn, RectF::FromXYWH(x, top, m.cancel_w, h), true});
        } else {
            float x = 28.0f + 86.0f + 17.0f; // x = 131
            slots_.push_back(ControlSlot{
                ControlId::PauseResumeBtn, RectF::FromXYWH(x, top, m.pause_w, h), true});
            x += m.pause_w + 6.0f;
            slots_.push_back(ControlSlot{
                ControlId::StopBtn, RectF::FromXYWH(x, top, 80.0f, h), true});
            x += 80.0f + 17.0f;

            slots_.push_back(ControlSlot{
                ControlId::MicToggle, RectF::FromXYWH(x, top, m.mic_toggle_w, h), true});
            slots_.push_back(ControlSlot{
                ControlId::MicDropdown, RectF::FromXYWH(x + m.mic_toggle_w, top, 26.0f, h), true});
            x += (m.mic_toggle_w + 26.0f) + 6.0f;

            slots_.push_back(ControlSlot{
                ControlId::DesktopAudioToggle, RectF::FromXYWH(x, top, m.desk_toggle_w, h), true});
            slots_.push_back(ControlSlot{
                ControlId::DesktopAudioDropdown, RectF::FromXYWH(x + m.desk_toggle_w, top, 26.0f, h), true});
        }
    }

    [[nodiscard]] const ControlSlot* FindSlot(ControlId id) const noexcept {
        for (const auto& s : slots_) {
            if (s.id == id) {
                return &s;
            }
        }
        return nullptr;
    }

    [[nodiscard]] ControlId HitTest(PointF pt_dip) const noexcept {
        for (const auto& s : slots_) {
            if (s.rect_dip.Contains(pt_dip)) {
                return s.enabled ? s.id : ControlId::None;
            }
        }
        return ControlId::None;
    }

    [[nodiscard]] bool IsInsideAnySlot(PointF pt_dip) const noexcept {
        for (const auto& s : slots_) {
            if (s.rect_dip.Contains(pt_dip)) {
                return true;
            }
        }
        return false;
    }
};

RecordControlWindow::RecordControlWindow() : impl_(std::make_unique<Impl>()) {}

RecordControlWindow::~RecordControlWindow() noexcept {
    CloseControlBar();
}

bool RecordControlWindow::ShowReadyBar(
    const ShellHostContext& ctx,
    const SelectionResult& selection,
    std::shared_ptr<const CaptureClock> clock,
    RecordControlCallbacks callbacks) {
    CloseControlBar();

    if (ctx.renderEngine == nullptr || ctx.brushFontCache == nullptr) {
        return false;
    }

    impl_->ctx_ = ctx;
    impl_->selection_ = selection;
    impl_->clock_ = std::move(clock);
    impl_->callbacks_ = std::move(callbacks);
    impl_->phase_ = BarPhase::Ready;
    impl_->mic_enabled_ = false;
    impl_->mic_device_id_.clear();
    impl_->desktop_audio_enabled_ = true;
    impl_->desktop_scope_ = DesktopAudioScope::SystemAll;
    impl_->selected_apps_.clear();
    impl_->displayed_seconds_ = 0;
    impl_->hovered_control_ = ControlId::None;
    impl_->pressed_control_ = ControlId::None;
    impl_->dragging_window_ = false;
    impl_->RebuildControlSlots();

    HMONITOR target_mon = selection.target_monitor;
    if (target_mon == nullptr &&
        selection.target_window != nullptr &&
        ::IsWindow(selection.target_window) != FALSE) {
        target_mon = ::MonitorFromWindow(selection.target_window, MONITOR_DEFAULTTONEAREST);
    }
    if (target_mon == nullptr && !selection.rect_px.IsEmpty()) {
        RECT sel_rc = ToWin32Rect(selection.rect_px);
        target_mon = ::MonitorFromRect(&sel_rc, MONITOR_DEFAULTTONEAREST);
    }
    if (target_mon == nullptr) {
        target_mon = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }

    const uint32_t mon_dpi = GetDpiForMonitorSafe(target_mon);
    const int32_t w_px = DipToPhysical(impl_->GetCurrentBarWidthDip(), mon_dpi);
    const int32_t h_px = DipToPhysical(kBarHeightDip, mon_dpi);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RectI work_area = RectI::FromXYWH(0, 0, 1920, 1080);
    if (target_mon != nullptr && ::GetMonitorInfoW(target_mon, &mi) != FALSE) {
        work_area = FromWin32Rect(mi.rcWork);
    }

    const int32_t top_margin_px = DipToPhysical(18.0f, mon_dpi);
    const int32_t x_px = work_area.left + (work_area.Width() - w_px) / 2;
    const int32_t y_px = work_area.top + top_margin_px;
    const RectI initial_bounds = ClampRectToMonitorWorkArea(
        RectI::FromXYWH(x_px, y_px, w_px, h_px),
        target_mon);

    os::WindowCreateParams params{};
    params.class_name = kControlBarClassName;
    params.window_name = TrZhEnC(L"LiteShell 屏幕录制", L"LiteShell Screen Recorder");
    params.style = WS_POPUP;
    params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    params.bounds = initial_bounds;
    params.cursor = ::LoadCursorW(nullptr, IDC_ARROW);

    if (!Create(params)) {
        return false;
    }

    // Critical: never capture the floating recording control bar in recorded video!
    (void)::SetWindowDisplayAffinity(GetHwnd(), WDA_EXCLUDEFROMCAPTURE);
    ApplySurfaceAppearance(ctx, *this);

    if (!impl_->surface_.Initialize(ctx.renderEngine, GetHwnd(), w_px, h_px, GetDpi())) {
        Destroy();
        return false;
    }

    impl_->surface_.Invalidate();
    Show(SW_SHOW);
    (void)ForceActivateWindow();
    OnPaint();
    return true;
}

void RecordControlWindow::CloseControlBar() noexcept {
    if (!impl_) {
        return;
    }

    if (impl_->picker_popup_ != nullptr) {
        impl_->picker_popup_->ClosePopup();
        impl_->picker_popup_.reset();
    }

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdClockTick);
    }

    impl_->surface_.Shutdown();
    if (IsValid()) {
        Destroy();
    }
    impl_->ctx_ = {};
    impl_->selection_ = {};
    impl_->clock_.reset();
    impl_->callbacks_ = {};
    impl_->mic_device_id_.clear();
    impl_->mic_device_id_.shrink_to_fit();
    impl_->selected_apps_.clear();
    impl_->selected_apps_.shrink_to_fit();
    impl_->slots_.clear();
    impl_->slots_.shrink_to_fit();
    impl_->dragging_window_ = false;
    impl_->hovered_control_ = ControlId::None;
    impl_->pressed_control_ = ControlId::None;
    impl_->tracking_mouse_leave_ = false;
}

void RecordControlWindow::FocusBar() noexcept {
    if (IsValid()) {
        SetZOrder(HWND_TOPMOST);
        (void)ForceActivateWindow();
    }
}

void RecordControlWindow::OnDeviceLostRecovered() {
    if (!IsValid()) {
        return;
    }
    (void)impl_->surface_.RecreateSurfaceResources();
    impl_->surface_.Invalidate();
    OnPaint();
    if (impl_->picker_popup_ != nullptr) {
        impl_->picker_popup_->OnDeviceLostRecovered();
    }
}

void RecordControlWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    if (impl_->picker_popup_ != nullptr) {
        impl_->picker_popup_->ClosePopup();
        impl_->picker_popup_.reset();
    }

    const int32_t w_px = DipToPhysical(impl_->GetCurrentBarWidthDip(), new_dpi);
    const int32_t h_px = DipToPhysical(kBarHeightDip, new_dpi);
    const int32_t cx = suggested_rect.Center().x;
    const RectI adjusted = ClampRectToMonitorWorkArea(
        RectI::FromXYWH(cx - w_px / 2, suggested_rect.top, w_px, h_px),
        nullptr);

    Win32Window::OnDpiChanged(new_dpi, adjusted);
    (void)impl_->surface_.Resize(w_px, h_px, new_dpi);
    impl_->surface_.Invalidate();
    OnPaint();
}

std::optional<LRESULT> RecordControlWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case kMsgCloseAudioPopup: {
            if (impl_->picker_popup_ != nullptr) {
                impl_->picker_popup_->ClosePopup();
                impl_->picker_popup_.reset();
                impl_->surface_.Invalidate();
                OnPaint();
            }
            return 0;
        }

        case WM_TIMER: {
            if (wparam == kTimerIdClockTick &&
                impl_->clock_ != nullptr &&
                impl_->phase_ != BarPhase::Ready) {
                const uint64_t secs = impl_->clock_->GetActiveMilliseconds() / 1000ULL;
                if (secs != impl_->displayed_seconds_) {
                    impl_->displayed_seconds_ = secs;
                    impl_->surface_.Invalidate();
                    OnPaint();
                }
            }
            return 0;
        }

        case WM_CLOSE: {
            if (impl_->phase_ == BarPhase::Ready) {
                auto cancel_cb = impl_->callbacks_.on_cancel;
                if (cancel_cb) {
                    cancel_cb();
                }
            } else {
                auto stop_cb = impl_->callbacks_.on_stop;
                if (stop_cb) {
                    stop_cb();
                }
            }
            return 0;
        }

        case WM_SYSKEYDOWN: {
            if (wparam == VK_F4) {
                ::PostMessageW(GetHwnd(), WM_CLOSE, 0, 0);
                return 0;
            }
            break;
        }

        case WM_KEYDOWN: {
            if (wparam == VK_ESCAPE) {
                if (impl_->picker_popup_ != nullptr && impl_->picker_popup_->IsValid()) {
                    impl_->picker_popup_->ClosePopup();
                    impl_->picker_popup_.reset();
                    impl_->surface_.Invalidate();
                    OnPaint();
                    return 0;
                }
                if (impl_->phase_ == BarPhase::Ready) {
                    auto cancel_cb = impl_->callbacks_.on_cancel;
                    if (cancel_cb) {
                        cancel_cb();
                    }
                    return 0;
                }
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (!impl_->tracking_mouse_leave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = GetHwnd();
                impl_->tracking_mouse_leave_ = (::TrackMouseEvent(&tme) != FALSE);
            }

            if (impl_->dragging_window_) {
                POINT cur_pt{};
                if (::GetCursorPos(&cur_pt) != FALSE) {
                    const int32_t dx = cur_pt.x - impl_->drag_start_screen_pt_.x;
                    const int32_t dy = cur_pt.y - impl_->drag_start_screen_pt_.y;
                    const RectI cur_bounds = GetWindowBounds();
                    const RectI desired = RectI::FromXYWH(
                        impl_->drag_start_window_bounds_.left + dx,
                        impl_->drag_start_window_bounds_.top + dy,
                        cur_bounds.Width(),
                        cur_bounds.Height());
                    HMONITOR mon = ::MonitorFromPoint(cur_pt, MONITOR_DEFAULTTONEAREST);
                    const RectI clamped = ClampRectToMonitorWorkArea(desired, mon);
                    SetBounds(clamped, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
                return 0;
            }

            const PointF pt_dip{
                PxToDip(GET_X_LPARAM(lparam)),
                PxToDip(GET_Y_LPARAM(lparam)),
            };
            const ControlId hit = impl_->HitTest(pt_dip);
            if (hit != impl_->hovered_control_) {
                impl_->hovered_control_ = hit;
                impl_->surface_.Invalidate();
                OnPaint();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            impl_->tracking_mouse_leave_ = false;
            if (impl_->hovered_control_ != ControlId::None) {
                impl_->hovered_control_ = ControlId::None;
                impl_->surface_.Invalidate();
                OnPaint();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            const PointF pt_dip{
                PxToDip(GET_X_LPARAM(lparam)),
                PxToDip(GET_Y_LPARAM(lparam)),
            };

            const ControlId hit = impl_->HitTest(pt_dip);
            if (impl_->picker_popup_ != nullptr &&
                hit != ControlId::MicDropdown &&
                hit != ControlId::DesktopAudioDropdown) {
                impl_->picker_popup_->ClosePopup();
                impl_->picker_popup_.reset();
            }

            if (hit != ControlId::None) {
                impl_->pressed_control_ = hit;
                ::SetCapture(GetHwnd());
                impl_->surface_.Invalidate();
                OnPaint();
                return 0;
            }

            if (!impl_->IsInsideAnySlot(pt_dip)) {
                impl_->dragging_window_ = true;
                ::GetCursorPos(&impl_->drag_start_screen_pt_);
                impl_->drag_start_window_bounds_ = GetWindowBounds();
                ::SetCapture(GetHwnd());
                impl_->surface_.Invalidate();
                OnPaint();
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (impl_->dragging_window_) {
                impl_->dragging_window_ = false;
                ::ReleaseCapture();
                return 0;
            }

            const ControlId prev_pressed = impl_->pressed_control_;
            impl_->pressed_control_ = ControlId::None;
            if (::GetCapture() == GetHwnd()) {
                ::ReleaseCapture();
            }

            const PointF pt_dip{
                PxToDip(GET_X_LPARAM(lparam)),
                PxToDip(GET_Y_LPARAM(lparam)),
            };
            const ControlId hit = impl_->HitTest(pt_dip);
            impl_->hovered_control_ = hit;

            if (prev_pressed == ControlId::None || hit != prev_pressed) {
                impl_->surface_.Invalidate();
                OnPaint();
                return 0;
            }

            switch (hit) {
                case ControlId::MicToggle: {
                    impl_->mic_enabled_ = !impl_->mic_enabled_;
                    impl_->RebuildControlSlots();
                    impl_->surface_.Invalidate();
                    OnPaint();
                    impl_->NotifyLiveAudioConfigChangedIfActive();
                    return 0;
                }

                case ControlId::MicDropdown: {
                    if (impl_->picker_popup_ != nullptr &&
                        impl_->picker_popup_->GetKind() == AudioPopupKind::Microphone) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                        impl_->surface_.Invalidate();
                        OnPaint();
                        return 0;
                    }
                    if (impl_->picker_popup_ != nullptr) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                    }

                    auto mics = WasapiAudioCapturer::EnumerateMicrophones();

                    const ControlSlot* toggle_slot = impl_->FindSlot(ControlId::MicToggle);
                    const ControlSlot* drop_slot = impl_->FindSlot(ControlId::MicDropdown);
                    RectI anchor_screen = GetWindowBounds();
                    if (toggle_slot != nullptr && drop_slot != nullptr) {
                        const RectF combined{
                            toggle_slot->rect_dip.left,
                            toggle_slot->rect_dip.top,
                            drop_slot->rect_dip.right,
                            drop_slot->rect_dip.bottom,
                        };
                        anchor_screen =
                            DipToPxRect(combined).Offset(anchor_screen.left, anchor_screen.top);
                    }

                    impl_->picker_popup_ = std::make_unique<AudioSourcePickerPopup>();
                    if (!impl_->picker_popup_->OpenMicrophonePopup(
                            impl_->ctx_,
                            GetHwnd(),
                            anchor_screen,
                            std::move(mics),
                            impl_->mic_device_id_,
                            [this](const std::wstring& chosen_id) {
                                impl_->mic_device_id_ = chosen_id;
                                impl_->mic_enabled_ = true;
                                impl_->RebuildControlSlots();
                                impl_->surface_.Invalidate();
                                OnPaint();
                                impl_->NotifyLiveAudioConfigChangedIfActive();
                            })) {
                        impl_->picker_popup_.reset();
                    }
                    impl_->surface_.Invalidate();
                    OnPaint();
                    return 0;
                }

                case ControlId::DesktopAudioToggle: {
                    // Master mute/unmute preserves desktop_scope_ and selected_apps_!
                    impl_->desktop_audio_enabled_ = !impl_->desktop_audio_enabled_;
                    impl_->RebuildControlSlots();
                    impl_->surface_.Invalidate();
                    OnPaint();
                    impl_->NotifyLiveAudioConfigChangedIfActive();
                    return 0;
                }

                case ControlId::DesktopAudioDropdown: {
                    if (impl_->picker_popup_ != nullptr &&
                        impl_->picker_popup_->GetKind() == AudioPopupKind::DesktopAudio) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                        impl_->surface_.Invalidate();
                        OnPaint();
                        return 0;
                    }
                    if (impl_->picker_popup_ != nullptr) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                    }

                    impl_->PruneDeadSelectedApps();
                    auto candidates = WasapiAudioCapturer::EnumerateAudioApplications();

                    for (const auto& sel : impl_->selected_apps_) {
                        const bool present = std::any_of(
                            candidates.begin(),
                            candidates.end(),
                            [&](const AudioAppCandidate& c) { return c.pid == sel.pid; });
                        if (!present) {
                            candidates.push_back(sel);
                        }
                    }

                    const ControlSlot* toggle_slot = impl_->FindSlot(ControlId::DesktopAudioToggle);
                    const ControlSlot* drop_slot = impl_->FindSlot(ControlId::DesktopAudioDropdown);
                    RectI anchor_screen = GetWindowBounds();
                    if (toggle_slot != nullptr && drop_slot != nullptr) {
                        const RectF combined{
                            toggle_slot->rect_dip.left,
                            toggle_slot->rect_dip.top,
                            drop_slot->rect_dip.right,
                            drop_slot->rect_dip.bottom,
                        };
                        anchor_screen =
                            DipToPxRect(combined).Offset(anchor_screen.left, anchor_screen.top);
                    }

                    impl_->picker_popup_ = std::make_unique<AudioSourcePickerPopup>();
                    if (!impl_->picker_popup_->OpenDesktopAudioPopup(
                            impl_->ctx_,
                            GetHwnd(),
                            anchor_screen,
                            std::move(candidates),
                            impl_->desktop_scope_,
                            impl_->selected_apps_,
                            [this]() {
                                impl_->desktop_scope_ = DesktopAudioScope::SystemAll;
                                impl_->selected_apps_.clear();
                                impl_->desktop_audio_enabled_ = true;
                                if (impl_->picker_popup_ != nullptr) {
                                    impl_->picker_popup_->SyncDesktopSelection(
                                        impl_->desktop_scope_, impl_->selected_apps_);
                                }
                                impl_->RebuildControlSlots();
                                impl_->surface_.Invalidate();
                                OnPaint();
                                impl_->NotifyLiveAudioConfigChangedIfActive();
                            },
                            [this](const AudioAppCandidate& toggled_app) {
                                if (impl_->desktop_scope_ == DesktopAudioScope::SystemAll) {
                                    impl_->selected_apps_.clear();
                                    impl_->selected_apps_.push_back(toggled_app);
                                    impl_->desktop_scope_ = DesktopAudioScope::SelectedApps;
                                    impl_->desktop_audio_enabled_ = true;
                                } else {
                                    auto it = std::find_if(
                                        impl_->selected_apps_.begin(),
                                        impl_->selected_apps_.end(),
                                        [&](const AudioAppCandidate& a) {
                                            return a.pid == toggled_app.pid;
                                        });
                                    if (it != impl_->selected_apps_.end()) {
                                        impl_->selected_apps_.erase(it);
                                        if (impl_->selected_apps_.empty()) {
                                            impl_->desktop_scope_ = DesktopAudioScope::SystemAll;
                                        }
                                    } else {
                                        impl_->selected_apps_.push_back(toggled_app);
                                        impl_->desktop_audio_enabled_ = true;
                                    }
                                }
                                if (impl_->picker_popup_ != nullptr) {
                                    impl_->picker_popup_->SyncDesktopSelection(
                                        impl_->desktop_scope_, impl_->selected_apps_);
                                }
                                impl_->RebuildControlSlots();
                                impl_->surface_.Invalidate();
                                OnPaint();
                                impl_->NotifyLiveAudioConfigChangedIfActive();
                            })) {
                        impl_->picker_popup_.reset();
                    }
                    impl_->surface_.Invalidate();
                    OnPaint();
                    return 0;
                }

                case ControlId::StartBtn: {
                    if (!impl_->CanStartCapture()) {
                        return 0;
                    }
                    if (impl_->picker_popup_ != nullptr) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                    }
                    impl_->PruneDeadSelectedApps();
                    if (!impl_->CanStartCapture()) {
                        impl_->RebuildControlSlots();
                        impl_->surface_.Invalidate();
                        OnPaint();
                        return 0;
                    }

                    const AudioCaptureConfig initial_cfg = impl_->BuildAudioConfig();
                    auto start_cb = impl_->callbacks_.on_start;
                    if (start_cb && start_cb(initial_cfg)) {
                        impl_->phase_ = BarPhase::Recording;
                        impl_->displayed_seconds_ = 0;
                        impl_->hovered_control_ = ControlId::None;
                        impl_->RebuildControlSlots();

                        // Resize control bar smoothly around its current horizontal center
                        const RectI cur_bounds = GetWindowBounds();
                        const int32_t new_w_px = DipToPx(impl_->GetCurrentBarWidthDip());
                        const int32_t new_h_px = DipToPx(kBarHeightDip);
                        const int32_t new_x = cur_bounds.Center().x - new_w_px / 2;
                        const RECT cur_rc = ToWin32Rect(cur_bounds);
                        HMONITOR mon = ::MonitorFromRect(&cur_rc, MONITOR_DEFAULTTONEAREST);
                        const RectI next_bounds = ClampRectToMonitorWorkArea(
                            RectI::FromXYWH(new_x, cur_bounds.top, new_w_px, new_h_px),
                            mon);
                        SetBounds(next_bounds);
                        (void)impl_->surface_.Resize(new_w_px, new_h_px, GetDpi());

                        ::SetTimer(GetHwnd(), kTimerIdClockTick, kClockTickIntervalMs, nullptr);
                        impl_->surface_.Invalidate();
                        OnPaint();
                    }
                    return 0;
                }

                case ControlId::PauseResumeBtn: {
                    const bool now_paused = (impl_->phase_ == BarPhase::Recording);
                    impl_->phase_ = now_paused ? BarPhase::Paused : BarPhase::Recording;
                    if (impl_->callbacks_.on_pause_changed) {
                        impl_->callbacks_.on_pause_changed(now_paused);
                    }
                    impl_->surface_.Invalidate();
                    OnPaint();
                    return 0;
                }

                case ControlId::StopBtn: {
                    if (impl_->picker_popup_ != nullptr) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                    }
                    auto stop_cb = impl_->callbacks_.on_stop;
                    if (stop_cb) {
                        stop_cb();
                    }
                    return 0;
                }

                case ControlId::CancelBtn: {
                    if (impl_->picker_popup_ != nullptr) {
                        impl_->picker_popup_->ClosePopup();
                        impl_->picker_popup_.reset();
                    }
                    auto cancel_cb = impl_->callbacks_.on_cancel;
                    if (cancel_cb) {
                        cancel_cb();
                    }
                    return 0;
                }

                default:
                    break;
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            impl_->dragging_window_ = false;
            impl_->pressed_control_ = ControlId::None;
            impl_->surface_.Invalidate();
            OnPaint();
            return 0;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lparam) == HTCLIENT) {
                const LPCWSTR cursor_id =
                    (impl_->hovered_control_ != ControlId::None) ? IDC_ARROW : IDC_SIZEALL;
                ::SetCursor(::LoadCursorW(nullptr, cursor_id));
                return TRUE;
            }
            break;
        }

        case WM_ERASEBKGND:
            return 1;

        default:
            break;
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void RecordControlWindow::OnPaint() {
    if (GetHwnd() != nullptr) {
        RECT upd{};
        if (::GetUpdateRect(GetHwnd(), &upd, FALSE) != FALSE) {
            PAINTSTRUCT ps{};
            ::BeginPaint(GetHwnd(), &ps);
            ::EndPaint(GetHwnd(), &ps);
        }
    }

    if (!IsValid() || impl_->ctx_.brushFontCache == nullptr) {
        return;
    }

    if (!impl_->surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
        return;
    }

    ID2D1DeviceContext* dc = impl_->surface_.GetDeviceContext();
    auto* cache = impl_->ctx_.brushFontCache;
    const SizeF sz = impl_->surface_.GetSizeDip();
    const RectF card_rect = RectF{0.0f, 0.0f, sz.width, sz.height}.Deflate(ThicknessF{0.5f});

    // 1. Card background & border
    if (auto* card_bg = cache->GetOrCreateSolidBrush(ResolveCardFillColor(impl_->ctx_))) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRect(card_rect), 8.0f, 8.0f), card_bg);
    }
    if (auto* border_b = cache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(ToD2DRect(card_rect), 8.0f, 8.0f), border_b, 1.0f);
    }

    // 2. Drag grip dots on far left
    if (auto* grip_b = cache->GetBrush(core::ThemeBrushRole::TextSecondary)) {
        for (int row = 0; row < 3; ++row) {
            const float cy = sz.height * 0.5f + static_cast<float>(row - 1) * 5.0f;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(12.0f, cy), 1.2f, 1.2f), grip_b);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(17.0f, cy), 1.2f, 1.2f), grip_b);
        }
    }

    auto draw_button_chrome = [&](const ControlSlot& slot, bool toggled_active) {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRect(slot.rect_dip), 6.0f, 6.0f);
        if (!slot.enabled) {
            if (auto* b = cache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                dc->DrawRoundedRectangle(rr, b, 1.0f);
            }
            return;
        }

        if (toggled_active) {
            if (auto* fill = cache->GetBrush(core::ThemeBrushRole::AccentSubtle)) {
                dc->FillRoundedRectangle(rr, fill);
            }
            if (auto* brd = cache->GetBrush(core::ThemeBrushRole::Accent)) {
                dc->DrawRoundedRectangle(rr, brd, 1.0f);
            }
        } else if (auto* brd = cache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
            dc->DrawRoundedRectangle(rr, brd, 1.0f);
        }

        if (impl_->pressed_control_ == slot.id) {
            if (auto* p = cache->GetBrush(core::ThemeBrushRole::PressedOverlay)) {
                dc->FillRoundedRectangle(rr, p);
            }
        } else if (impl_->hovered_control_ == slot.id) {
            if (auto* h = cache->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
                dc->FillRoundedRectangle(rr, h);
            }
        }
    };

    auto draw_split_audio_button = [&](
                                       const ControlSlot* toggle_slot,
                                       const ControlSlot* drop_slot,
                                       bool main_active,
                                       bool popup_open,
                                       wchar_t icon_glyph,
                                       std::wstring_view label) {
        if (toggle_slot == nullptr || drop_slot == nullptr) {
            return;
        }

        const RectF full_rect{
            toggle_slot->rect_dip.left,
            toggle_slot->rect_dip.top,
            drop_slot->rect_dip.right,
            drop_slot->rect_dip.bottom,
        };
        const D2D1_ROUNDED_RECT full_rr = D2D1::RoundedRect(ToD2DRect(full_rect), 6.0f, 6.0f);

        auto fill_clipped_half = [&](const RectF& half_rect, ID2D1Brush* brush) {
            if (brush == nullptr) {
                return;
            }
            core::PushPixelSnappedClip(dc, half_rect);
            dc->FillRoundedRectangle(full_rr, brush);
            dc->PopAxisAlignedClip();
        };

        if (main_active) {
            fill_clipped_half(
                toggle_slot->rect_dip, cache->GetBrush(core::ThemeBrushRole::AccentSubtle));
        }
        if (popup_open) {
            fill_clipped_half(
                drop_slot->rect_dip, cache->GetBrush(core::ThemeBrushRole::AccentSubtle));
        }

        if (impl_->pressed_control_ == toggle_slot->id) {
            fill_clipped_half(
                toggle_slot->rect_dip, cache->GetBrush(core::ThemeBrushRole::PressedOverlay));
        } else if (impl_->hovered_control_ == toggle_slot->id) {
            fill_clipped_half(
                toggle_slot->rect_dip, cache->GetBrush(core::ThemeBrushRole::HoverOverlay));
        }

        if (impl_->pressed_control_ == drop_slot->id) {
            fill_clipped_half(
                drop_slot->rect_dip, cache->GetBrush(core::ThemeBrushRole::PressedOverlay));
        } else if (impl_->hovered_control_ == drop_slot->id) {
            fill_clipped_half(
                drop_slot->rect_dip, cache->GetBrush(core::ThemeBrushRole::HoverOverlay));
        }

        const bool highlighted = main_active || popup_open;
        if (auto* brd = cache->GetBrush(
                highlighted ? core::ThemeBrushRole::Accent : core::ThemeBrushRole::BorderSubtle)) {
            dc->DrawRoundedRectangle(full_rr, brd, 1.0f);
            const float seam_x = std::floor(toggle_slot->rect_dip.right) + 0.5f;
            dc->DrawLine(
                D2D1::Point2F(seam_x, full_rect.top + 5.0f),
                D2D1::Point2F(seam_x, full_rect.bottom - 5.0f),
                brd,
                1.0f);
        }

        const auto fg_role =
            main_active ? core::ThemeBrushRole::TextPrimary : core::ThemeBrushRole::TextSecondary;
        ID2D1SolidColorBrush* fg_brush = cache->GetBrush(fg_role);

        const RectF icon_r = RectF::FromXYWH(
            toggle_slot->rect_dip.left + 6.0f,
            toggle_slot->rect_dip.top,
            20.0f,
            toggle_slot->rect_dip.Height());
        cache->DrawIconGlyph(dc, icon_glyph, icon_r, fg_brush, 13.0f);

        const RectF txt_r{
            toggle_slot->rect_dip.left + 25.0f,
            toggle_slot->rect_dip.top,
            toggle_slot->rect_dip.right - 4.0f,
            toggle_slot->rect_dip.bottom,
        };
        DrawAlignedText(dc, cache, label, core::TextFormatRole::Body, txt_r, fg_brush);

        const auto chev_role =
            popup_open ? core::ThemeBrushRole::TextPrimary : core::ThemeBrushRole::TextSecondary;
        cache->DrawIconGlyph(
            dc,
            core::FluentIconGlyph::ChevronDown,
            drop_slot->rect_dip,
            chev_role,
            10.0f);
    };

    auto draw_divider = [&](float x_dip) {
        if (auto* b = cache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
            dc->DrawLine(
                D2D1::Point2F(x_dip, 13.0f),
                D2D1::Point2F(x_dip, sz.height - 13.0f),
                b,
                1.0f);
        }
    };

    const BarLayoutMetrics bar_metrics = ComputeBarLayoutMetrics();

    auto draw_audio_split_controls = [&]() {
        const AudioPopupKind open_kind =
            impl_->picker_popup_ != nullptr ? impl_->picker_popup_->GetKind() : AudioPopupKind::None;

        // 1. Microphone Split Button: [🎤 麦克风 | ▾]
        const wchar_t mic_glyph = static_cast<wchar_t>(
            impl_->mic_enabled_ ? core::FluentIconGlyph::Microphone
                                : core::FluentIconGlyph::MicOff);
        draw_split_audio_button(
            impl_->FindSlot(ControlId::MicToggle),
            impl_->FindSlot(ControlId::MicDropdown),
            impl_->mic_enabled_,
            open_kind == AudioPopupKind::Microphone,
            mic_glyph,
            TrZhEn(L"麦克风", L"Microphone"));

        // 2. Desktop/App Audio Split Button: [🔊 系统音频 / 应用(N) | ▾]
        const bool is_app_scope =
            (impl_->desktop_scope_ == DesktopAudioScope::SelectedApps &&
             !impl_->selected_apps_.empty());
        const std::wstring desk_label = is_app_scope
            ? (I18n::IsEnglish()
                   ? std::format(L"Apps ({})", impl_->selected_apps_.size())
                   : ZhUiStr(std::format(L"应用({})", impl_->selected_apps_.size())))
            : std::wstring(TrZhEn(L"系统音频", L"System audio"));
        const wchar_t desk_glyph = static_cast<wchar_t>(
            impl_->desktop_audio_enabled_ ? core::FluentIconGlyph::Volume3
                                          : core::FluentIconGlyph::VolumeMute);

        draw_split_audio_button(
            impl_->FindSlot(ControlId::DesktopAudioToggle),
            impl_->FindSlot(ControlId::DesktopAudioDropdown),
            impl_->desktop_audio_enabled_,
            open_kind == AudioPopupKind::DesktopAudio,
            desk_glyph,
            desk_label);
    };

    if (impl_->phase_ == BarPhase::Ready) {
        // [● 开始]
        if (const auto* s = impl_->FindSlot(ControlId::StartBtn)) {
            draw_button_chrome(*s, false);
            const auto dot_role =
                s->enabled ? core::ThemeBrushRole::Danger : core::ThemeBrushRole::TextDisabled;
            const auto txt_role =
                s->enabled ? core::ThemeBrushRole::TextPrimary : core::ThemeBrushRole::TextDisabled;

            if (auto* dot_b = cache->GetBrush(dot_role)) {
                dc->FillEllipse(
                    D2D1::Ellipse(
                        D2D1::Point2F(s->rect_dip.left + 16.0f, s->rect_dip.Center().y),
                        4.5f,
                        4.5f),
                    dot_b);
            }
            const RectF lbl_r{
                s->rect_dip.left + 24.0f, s->rect_dip.top, s->rect_dip.right - 6.0f, s->rect_dip.bottom};
            DrawAlignedText(
                dc,
                cache,
                TrZhEn(L"开始", L"Start"),
                core::TextFormatRole::BodyStrong,
                lbl_r,
                cache->GetBrush(txt_role));
        }

        // 00:00 timer
        const RectF timer_r = RectF::FromXYWH(112.0f, 7.0f, 54.0f, 32.0f);
        DrawAlignedText(
            dc,
            cache,
            L"00:00",
            core::TextFormatRole::Monospace,
            timer_r,
            cache->GetBrush(core::ThemeBrushRole::TextSecondary));

        draw_divider(174.5f);

        draw_audio_split_controls();

        draw_divider(bar_metrics.ready_right_divider_x);

        // [✕ 取消] using crisp FluentIconGlyph::Cancel
        if (const auto* s = impl_->FindSlot(ControlId::CancelBtn)) {
            draw_button_chrome(*s, false);
            if (auto* txt_br = cache->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                const RectF icon_r = RectF::FromXYWH(
                    s->rect_dip.left + 8.0f, s->rect_dip.top, 14.0f, s->rect_dip.Height());
                cache->DrawIconGlyph(dc, core::FluentIconGlyph::Cancel, icon_r, txt_br, 10.5f);
                const RectF lbl_r{
                    s->rect_dip.left + 22.0f, s->rect_dip.top, s->rect_dip.right - 6.0f, s->rect_dip.bottom};
                DrawAlignedText(
                    dc,
                    cache,
                    TrZhEn(L"取消", L"Cancel"),
                    core::TextFormatRole::Body,
                    lbl_r,
                    txt_br);
            }
        }
    } else {
        // Recording / Paused indicator dot (red = recording, amber = paused)
        const auto status_role = (impl_->phase_ == BarPhase::Recording)
                                     ? core::ThemeBrushRole::Danger
                                     : core::ThemeBrushRole::Warning;
        if (auto* status_b = cache->GetBrush(status_role)) {
            dc->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(35.0f, sz.height * 0.5f), 5.0f, 5.0f),
                status_b);
        }

        // Live MM:SS / HH:MM:SS timer
        const RectF timer_r = RectF::FromXYWH(44.0f, 7.0f, 70.0f, 32.0f);
        DrawAlignedText(
            dc,
            cache,
            FormatDurationText(impl_->displayed_seconds_),
            core::TextFormatRole::Monospace,
            timer_r,
            cache->GetBrush(core::ThemeBrushRole::TextPrimary));

        draw_divider(122.5f);

        // [⏸ 暂停] / [▶ 继续]
        if (const auto* s = impl_->FindSlot(ControlId::PauseResumeBtn)) {
            const bool is_paused = (impl_->phase_ == BarPhase::Paused);
            draw_button_chrome(*s, is_paused);
            const RectF icon_r = RectF::FromXYWH(
                s->rect_dip.left + 8.0f, s->rect_dip.top, 20.0f, s->rect_dip.Height());
            cache->DrawIconGlyph(
                dc,
                is_paused ? core::FluentIconGlyph::MediaPlay : core::FluentIconGlyph::MediaPause,
                icon_r,
                core::ThemeBrushRole::TextPrimary,
                13.0f);
            const RectF txt_r{
                s->rect_dip.left + 26.0f, s->rect_dip.top, s->rect_dip.right - 6.0f, s->rect_dip.bottom};
            DrawAlignedText(
                dc,
                cache,
                is_paused ? TrZhEn(L"继续", L"Resume") : TrZhEn(L"暂停", L"Pause"),
                core::TextFormatRole::Body,
                txt_r,
                cache->GetBrush(core::ThemeBrushRole::TextPrimary));
        }

        // [⏹ 结束]
        if (const auto* s = impl_->FindSlot(ControlId::StopBtn)) {
            draw_button_chrome(*s, false);
            if (auto* stop_b = cache->GetBrush(core::ThemeBrushRole::Danger)) {
                const RectF sq = RectF::FromXYWH(
                    s->rect_dip.left + 14.0f,
                    s->rect_dip.Center().y - 4.5f,
                    9.0f,
                    9.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRect(sq), 2.0f, 2.0f), stop_b);
            }
            const RectF txt_r{
                s->rect_dip.left + 26.0f, s->rect_dip.top, s->rect_dip.right - 6.0f, s->rect_dip.bottom};
            DrawAlignedText(
                dc,
                cache,
                TrZhEn(L"结束", L"Stop"),
                core::TextFormatRole::BodyStrong,
                txt_r,
                cache->GetBrush(core::ThemeBrushRole::TextPrimary));
        }

        draw_divider(bar_metrics.active_mid_divider_x);

        draw_audio_split_controls();
    }

    (void)impl_->surface_.EndDrawAndPresent(false);
}

} // namespace liteshell::plugins::screen_capture
