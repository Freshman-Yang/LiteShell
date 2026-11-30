#include "os/pch.h"
#include "plugins/screen_capture/record/RecordTargetIndicatorWindow.h"

#include "plugins/screen_capture/common/CaptureCommon.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif

#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

namespace liteshell::plugins::screen_capture {

namespace {

constexpr wchar_t kIndicatorWindowClassName[] = L"LiteShell_RecordTargetIndicatorWnd";
constexpr int32_t kFrameOutsetPx = 4;
constexpr float kStrokeInsetPx = 2.0f;
constexpr float kStrokeWidthPx = 2.0f;
constexpr float kSharpCornerRadiusPx = 2.0f;
constexpr float kWin11WindowCornerDip = 8.0f;

std::unordered_map<HWINEVENTHOOK, RecordTargetIndicatorWindow*>& GetHookRegistry() noexcept {
    static std::unordered_map<HWINEVENTHOOK, RecordTargetIndicatorWindow*> registry;
    return registry;
}

[[nodiscard]] bool QueryTargetWindowBoundsPx(HWND hwnd, RectI& out_bounds) noexcept {
    if (hwnd == nullptr || ::IsWindow(hwnd) == FALSE) {
        return false;
    }

    RECT rc{};
    if (FAILED(::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (::GetWindowRect(hwnd, &rc) == FALSE) {
            return false;
        }
    }

    const RectI bounds = os::Win32Window::FromWin32Rect(rc);
    if (bounds.IsEmpty()) {
        return false;
    }

    out_bounds = bounds;
    return true;
}

[[nodiscard]] bool IsTargetWindowCurrentlyDrawable(HWND hwnd) noexcept {
    if (hwnd == nullptr || ::IsWindow(hwnd) == FALSE) {
        return false;
    }
    if (::IsIconic(hwnd) != FALSE || ::IsWindowVisible(hwnd) == FALSE) {
        return false;
    }

    DWORD cloaked = 0;
    if (::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)) == S_OK &&
        cloaked != 0) {
        return false;
    }

    return true;
}

[[nodiscard]] float ComputeWindowCornerRadiusPx(HWND hwnd) noexcept {
    if (hwnd == nullptr || ::IsZoomed(hwnd) != FALSE) {
        return kSharpCornerRadiusPx;
    }
    const HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const uint32_t mon_dpi = os::Win32Window::GetDpiForMonitorSafe(mon);
    const float dpi_scale = GetDpiScaleFactor(mon_dpi);
    return kWin11WindowCornerDip * dpi_scale + kStrokeInsetPx;
}

} // namespace

RecordTargetIndicatorWindow::~RecordTargetIndicatorWindow() noexcept {
    CloseIndicator();
}

bool RecordTargetIndicatorWindow::ShowIndicator(
    const ShellHostContext& ctx,
    const SelectionResult& selection,
    HWND top_control_hwnd,
    TargetDestroyedCallback on_target_destroyed) {
    CloseIndicator();

    if (!ShouldShowForSelection(selection) ||
        ctx.renderEngine == nullptr ||
        ctx.brushFontCache == nullptr) {
        return false;
    }

    ctx_ = ctx;
    shape_ = selection.shape;
    phase_ = IndicatorPhase::Ready;
    target_window_ = selection.target_window;
    top_control_hwnd_ = top_control_hwnd;
    on_target_destroyed_ = std::move(on_target_destroyed);
    indicator_visible_ = false;
    destroy_notified_ = false;

    RectI initial_target_px = selection.rect_px;
    if (shape_ == SelectionShape::Window) {
        if (target_window_ == nullptr || ::IsWindow(target_window_) == FALSE) {
            CloseIndicator();
            return false;
        }
        RectI live_bounds{};
        if (QueryTargetWindowBoundsPx(target_window_, live_bounds)) {
            initial_target_px = live_bounds;
        } else if (initial_target_px.IsEmpty()) {
            initial_target_px = RectI::FromXYWH(0, 0, 64, 64);
        }
        corner_radius_px_ = ComputeWindowCornerRadiusPx(target_window_);
    } else {
        if (initial_target_px.IsEmpty()) {
            CloseIndicator();
            return false;
        }
        corner_radius_px_ = kSharpCornerRadiusPx;
    }

    outer_bounds_ = initial_target_px.Inflate(kFrameOutsetPx, kFrameOutsetPx);

    os::WindowCreateParams params{};
    params.class_name = kIndicatorWindowClassName;
    params.window_name = L"";
    params.style = WS_POPUP;
    params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                      WS_EX_LAYERED | WS_EX_TRANSPARENT;
    params.bounds = outer_bounds_;
    params.class_style = 0;

    if (!Create(params)) {
        CloseIndicator();
        return false;
    }

    const HWND hwnd = GetHwnd();
    (void)::SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    (void)SetCornerPreference(os::WindowCornerMode::DoNotRound);

    const DWMNCRENDERINGPOLICY ncrp = DWMNCRP_DISABLED;
    (void)::DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &ncrp, sizeof(ncrp));

    const BOOL disable_transitions = TRUE;
    (void)::DwmSetWindowAttribute(
        hwnd,
        DWMWA_TRANSITIONS_FORCEDISABLED,
        &disable_transitions,
        sizeof(disable_transitions));

    if (shape_ == SelectionShape::Window) {
        InstallWindowEventHooks();
        SyncTargetWindowState();
    } else {
        indicator_visible_ = true;
        RenderIndicator();
        Show(SW_SHOWNOACTIVATE);
        EnsureControlBarOnTop();
    }

    return true;
}

void RecordTargetIndicatorWindow::SetPhase(IndicatorPhase phase) {
    if (phase_ == phase) {
        return;
    }
    phase_ = phase;
    if (IsValid() && indicator_visible_) {
        RenderIndicator();
    }
}

void RecordTargetIndicatorWindow::CloseIndicator() noexcept {
    UnhookWindowEvents();
    Destroy();

    ctx_ = {};
    target_window_ = nullptr;
    top_control_hwnd_ = nullptr;
    on_target_destroyed_ = {};
    outer_bounds_ = {};
    corner_radius_px_ = kSharpCornerRadiusPx;
    indicator_visible_ = false;
    destroy_notified_ = false;
    phase_ = IndicatorPhase::Ready;
}

void RecordTargetIndicatorWindow::OnDeviceLostRecovered() {
    if (!IsValid()) {
        return;
    }
    if (indicator_visible_) {
        RenderIndicator();
    }
}

std::optional<LRESULT> RecordTargetIndicatorWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;

        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_ERASEBKGND:
            return 1;

        case WM_DPICHANGED:
            if (shape_ == SelectionShape::Window) {
                SyncTargetWindowState();
            }
            return 0;

        default:
            break;
    }
    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void RecordTargetIndicatorWindow::OnDpiChanged(
    uint32_t /*new_dpi*/,
    const RectI& /*suggested_rect*/) {}

void RecordTargetIndicatorWindow::OnPaint() {
    if (GetHwnd() != nullptr) {
        PAINTSTRUCT ps{};
        ::BeginPaint(GetHwnd(), &ps);
        ::EndPaint(GetHwnd(), &ps);
    }
}

void CALLBACK RecordTargetIndicatorWindow::StaticWinEventProc(
    HWINEVENTHOOK hook,
    DWORD event,
    HWND hwnd,
    LONG id_object,
    LONG id_child,
    DWORD /*event_thread*/,
    DWORD /*event_time*/) noexcept {
    auto& registry = GetHookRegistry();
    const auto it = registry.find(hook);
    if (it == registry.end() || it->second == nullptr) {
        return;
    }
    it->second->HandleWinEvent(event, hwnd, id_object, id_child);
}

void RecordTargetIndicatorWindow::HandleWinEvent(
    DWORD event,
    HWND hwnd,
    LONG id_object,
    LONG id_child) noexcept {
    if (shape_ != SelectionShape::Window || target_window_ == nullptr) {
        return;
    }

    if (::IsWindow(target_window_) == FALSE) {
        SyncTargetWindowState();
        return;
    }

    if (hwnd != target_window_ || id_object != OBJID_WINDOW || id_child != CHILDID_SELF) {
        return;
    }

    switch (event) {
        case EVENT_SYSTEM_MOVESIZESTART:
        case EVENT_SYSTEM_MOVESIZEEND:
        case EVENT_SYSTEM_MINIMIZESTART:
        case EVENT_SYSTEM_MINIMIZEEND:
        case EVENT_OBJECT_DESTROY:
        case EVENT_OBJECT_SHOW:
        case EVENT_OBJECT_HIDE:
        case EVENT_OBJECT_STATECHANGE:
        case EVENT_OBJECT_LOCATIONCHANGE:
        case EVENT_OBJECT_CLOAKED:
        case EVENT_OBJECT_UNCLOAKED:
            SyncTargetWindowState();
            break;

        default:
            break;
    }
}

void RecordTargetIndicatorWindow::InstallWindowEventHooks() noexcept {
    UnhookWindowEvents();

    if (target_window_ == nullptr || ::IsWindow(target_window_) == FALSE) {
        return;
    }

    DWORD target_pid = 0;
    (void)::GetWindowThreadProcessId(target_window_, &target_pid);
    if (target_pid == 0) {
        return;
    }

    constexpr DWORD kHookFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    auto& registry = GetHookRegistry();

    hook_movesize_ = ::SetWinEventHook(
        EVENT_SYSTEM_MOVESIZESTART,
        EVENT_SYSTEM_MINIMIZEEND,
        nullptr,
        &RecordTargetIndicatorWindow::StaticWinEventProc,
        target_pid,
        0,
        kHookFlags);
    if (hook_movesize_ != nullptr) {
        registry[hook_movesize_] = this;
    }

    hook_object_ = ::SetWinEventHook(
        EVENT_OBJECT_DESTROY,
        EVENT_OBJECT_UNCLOAKED,
        nullptr,
        &RecordTargetIndicatorWindow::StaticWinEventProc,
        target_pid,
        0,
        kHookFlags);
    if (hook_object_ != nullptr) {
        registry[hook_object_] = this;
    }
}

void RecordTargetIndicatorWindow::UnhookWindowEvents() noexcept {
    auto& registry = GetHookRegistry();

    if (hook_movesize_ != nullptr) {
        registry.erase(hook_movesize_);
        (void)::UnhookWinEvent(hook_movesize_);
        hook_movesize_ = nullptr;
    }

    if (hook_object_ != nullptr) {
        registry.erase(hook_object_);
        (void)::UnhookWinEvent(hook_object_);
        hook_object_ = nullptr;
    }

    if (registry.empty()) {
        registry = std::unordered_map<HWINEVENTHOOK, RecordTargetIndicatorWindow*>{};
    }
}

void RecordTargetIndicatorWindow::SyncTargetWindowState() noexcept {
    if (!IsValid() || shape_ != SelectionShape::Window) {
        return;
    }

    if (target_window_ == nullptr || ::IsWindow(target_window_) == FALSE) {
        if (indicator_visible_) {
            Hide();
            indicator_visible_ = false;
        }
        UnhookWindowEvents();
        if (phase_ == IndicatorPhase::Ready && !destroy_notified_) {
            destroy_notified_ = true;
            if (on_target_destroyed_) {
                auto cb = on_target_destroyed_;
                cb();
            }
        }
        return;
    }

    RectI target_bounds{};
    if (!IsTargetWindowCurrentlyDrawable(target_window_) ||
        !QueryTargetWindowBoundsPx(target_window_, target_bounds)) {
        if (indicator_visible_) {
            Hide();
            indicator_visible_ = false;
        }
        return;
    }

    const RectI new_outer = target_bounds.Inflate(kFrameOutsetPx, kFrameOutsetPx);
    const float new_radius = ComputeWindowCornerRadiusPx(target_window_);

    const bool pos_changed =
        (new_outer.left != outer_bounds_.left) || (new_outer.top != outer_bounds_.top);
    const bool size_changed =
        (new_outer.Width() != outer_bounds_.Width()) ||
        (new_outer.Height() != outer_bounds_.Height());
    const bool radius_changed = std::fabs(new_radius - corner_radius_px_) > 0.05f;
    const bool was_hidden = !indicator_visible_;

    outer_bounds_ = new_outer;
    corner_radius_px_ = new_radius;

    if (was_hidden) {
        indicator_visible_ = true;
        RenderIndicator();
        Show(SW_SHOWNOACTIVATE);
        SetZOrder(HWND_TOPMOST);
        EnsureControlBarOnTop();
    } else if (size_changed || radius_changed) {
        RenderIndicator();
    } else if (pos_changed) {
        SetBounds(outer_bounds_, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
}

void RecordTargetIndicatorWindow::EnsureControlBarOnTop() const noexcept {
    if (top_control_hwnd_ != nullptr && ::IsWindow(top_control_hwnd_) != FALSE) {
        (void)::SetWindowPos(
            top_control_hwnd_,
            HWND_TOPMOST,
            0,
            0,
            0,
            0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void RecordTargetIndicatorWindow::RenderIndicator() {
    const HWND hwnd = GetHwnd();
    if (hwnd == nullptr || !IsValid() || !indicator_visible_ || ctx_.brushFontCache == nullptr) {
        return;
    }

    const int32_t w_px = outer_bounds_.Width();
    const int32_t h_px = outer_bounds_.Height();
    if (w_px <= 0 || h_px <= 0) {
        return;
    }

    OffscreenDibCanvas canvas;
    if (!canvas.Initialize(w_px, h_px)) {
        return;
    }

    const float width = static_cast<float>(w_px);
    const float height = static_cast<float>(h_px);

    if (width > (kStrokeInsetPx * 2.0f) && height > (kStrokeInsetPx * 2.0f)) {
        ColorRgba stroke_color{};
        const bool dashed = (phase_ == IndicatorPhase::Ready);

        switch (phase_) {
            case IndicatorPhase::Ready:
                stroke_color = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::Accent);
                if (stroke_color.a <= 0.0f) {
                    stroke_color = ColorRgba{0.0f, 0.47f, 0.83f, 1.0f};
                }
                break;

            case IndicatorPhase::Recording:
                stroke_color = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::Danger);
                if (stroke_color.a <= 0.0f) {
                    stroke_color = ColorRgba{0.91f, 0.20f, 0.24f, 1.0f};
                }
                break;

            case IndicatorPhase::Paused:
                stroke_color = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::Warning);
                if (stroke_color.a <= 0.0f) {
                    stroke_color = ColorRgba{0.98f, 0.73f, 0.18f, 1.0f};
                }
                break;
        }

        const float x0 = kStrokeInsetPx;
        const float y0 = kStrokeInsetPx;
        const float x1 = width - kStrokeInsetPx;
        const float y1 = height - kStrokeInsetPx;
        const float cx = width * 0.5f;
        const float cy = height * 0.5f;
        const float hx = (x1 - x0) * 0.5f;
        const float hy = (y1 - y0) * 0.5f;
        const float r = std::clamp(corner_radius_px_, 0.0f, (std::max)(0.0f, (std::min)(hx, hy)));
        const float half_w = kStrokeWidthPx * 0.5f;

        constexpr float kHalfPi = 1.57079632679f;
        const float len_h = (std::max)(0.0f, (hx - r) * 2.0f);
        const float len_v = (std::max)(0.0f, (hy - r) * 2.0f);
        const float len_c = kHalfPi * r;
        const float perimeter = 2.0f * (len_h + len_v) + 4.0f * len_c;

        // Match D2D {6, 4} * 2px = 12px dash / 8px gap (20px period), snapped cleanly to perimeter.
        constexpr float kTargetPeriodPx = 20.0f;
        float dash_period = kTargetPeriodPx;
        if (perimeter >= kTargetPeriodPx) {
            const int32_t dash_count =
                (std::max)(1, static_cast<int32_t>(std::round(perimeter / kTargetPeriodPx)));
            dash_period = perimeter / static_cast<float>(dash_count);
        }
        const float half_dash_on = dash_period * 0.3f; // 60% duty cycle -> half-length = 30%

        auto shade_span = [&](int32_t y, int32_t x_begin, int32_t x_end) noexcept {
            auto* row = reinterpret_cast<uint32_t*>(
                canvas.pixels + static_cast<size_t>(y) * static_cast<size_t>(canvas.stride));
            const float py = static_cast<float>(y) + 0.5f;
            const float dy = std::abs(py - cy) - (hy - r);
            const float qy = (std::max)(dy, 0.0f);

            for (int32_t x = x_begin; x < x_end; ++x) {
                const float px = static_cast<float>(x) + 0.5f;
                const float dx = std::abs(px - cx) - (hx - r);
                const float qx = (std::max)(dx, 0.0f);
                const float sdf = std::hypot(qx, qy) + (std::min)((std::max)(dx, dy), 0.0f) - r;
                float cov = std::clamp(half_w + 0.5f - std::abs(sdf), 0.0f, 1.0f);
                if (cov <= 0.0f) {
                    continue;
                }

                if (dashed && perimeter > 0.0f) {
                    float s = 0.0f;
                    if (r > 0.0f && px > (x1 - r) && py < (y0 + r)) {
                        s = len_h + std::atan2(px - (x1 - r), (y0 + r) - py) * r;
                    } else if (r > 0.0f && px > (x1 - r) && py > (y1 - r)) {
                        s = len_h + len_c + len_v + std::atan2(py - (y1 - r), px - (x1 - r)) * r;
                    } else if (r > 0.0f && px < (x0 + r) && py > (y1 - r)) {
                        s = 2.0f * len_h + 2.0f * len_c + len_v +
                            std::atan2((x0 + r) - px, py - (y1 - r)) * r;
                    } else if (r > 0.0f && px < (x0 + r) && py < (y0 + r)) {
                        s = 2.0f * len_h + 3.0f * len_c + 2.0f * len_v +
                            std::atan2((y0 + r) - py, (x0 + r) - px) * r;
                    } else if (py <= (y0 + r) && px >= (x0 + r) && px <= (x1 - r)) {
                        s = px - (x0 + r);
                    } else if (px >= (x1 - r) && py >= (y0 + r) && py <= (y1 - r)) {
                        s = len_h + len_c + (py - (y0 + r));
                    } else if (py >= (y1 - r) && px >= (x0 + r) && px <= (x1 - r)) {
                        s = len_h + 2.0f * len_c + len_v + ((x1 - r) - px);
                    } else {
                        s = 2.0f * len_h + 3.0f * len_c + len_v +
                            std::clamp((y1 - r) - py, 0.0f, len_v);
                    }

                    float u = std::fmod(s, dash_period);
                    if (u < 0.0f) {
                        u += dash_period;
                    }
                    const float d_center = (std::min)(
                        std::abs(u - half_dash_on),
                        dash_period - std::abs(u - half_dash_on));
                    cov *= std::clamp(half_dash_on + 0.5f - d_center, 0.0f, 1.0f);
                    if (cov <= 0.0f) {
                        continue;
                    }
                }

                const float a = std::clamp(cov * stroke_color.a, 0.0f, 1.0f);
                const uint32_t out_a = static_cast<uint32_t>(a * 255.0f + 0.5f);
                const uint32_t out_r =
                    static_cast<uint32_t>(std::clamp(stroke_color.r, 0.0f, 1.0f) * a * 255.0f + 0.5f);
                const uint32_t out_g =
                    static_cast<uint32_t>(std::clamp(stroke_color.g, 0.0f, 1.0f) * a * 255.0f + 0.5f);
                const uint32_t out_b =
                    static_cast<uint32_t>(std::clamp(stroke_color.b, 0.0f, 1.0f) * a * 255.0f + 0.5f);
                row[x] = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
            }
        };

        const int32_t band =
            static_cast<int32_t>(std::ceil(kStrokeInsetPx + r + half_w + 2.0f));
        const int32_t top_end = (std::min)(h_px, band);
        const int32_t bot_begin = (std::max)(top_end, h_px - band);
        const int32_t left_end = (std::min)(w_px, band);
        const int32_t right_begin = (std::max)(left_end, w_px - band);

        for (int32_t y = 0; y < top_end; ++y) {
            shade_span(y, 0, w_px);
        }
        for (int32_t y = top_end; y < bot_begin; ++y) {
            shade_span(y, 0, left_end);
            shade_span(y, right_begin, w_px);
        }
        for (int32_t y = bot_begin; y < h_px; ++y) {
            shade_span(y, 0, w_px);
        }
    }

    ::GdiFlush();

    HDC screen_dc = ::GetDC(nullptr);
    POINT pt_dst{outer_bounds_.left, outer_bounds_.top};
    SIZE sz_wnd{w_px, h_px};
    POINT pt_src{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};

    (void)::UpdateLayeredWindow(
        hwnd,
        screen_dc,
        &pt_dst,
        &sz_wnd,
        canvas.mem_dc,
        &pt_src,
        0,
        &blend,
        ULW_ALPHA);

    if (screen_dc != nullptr) {
        ::ReleaseDC(nullptr, screen_dc);
    }
}

} // namespace liteshell::plugins::screen_capture
