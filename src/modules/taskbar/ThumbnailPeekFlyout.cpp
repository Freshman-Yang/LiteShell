#include "ThumbnailPeekFlyout.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "common/Constants.h"
#include "common/I18n.h"
#include "core/config/ThemeManager.h"
#include "os/system/UiAccessClient.h"
#include "os/window/ShellHooks.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/IconExtractionPipeline.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules::taskbar {

namespace {

constexpr wchar_t kThumbnailPeekWindowClass[] = L"LiteShell_ThumbnailPeekFlyoutWnd";
constexpr wchar_t kLivePeekOverlayWindowClass[] = L"LiteShell_LivePeekOverlayWnd";

constexpr UINT_PTR kTimerIdGraceDismiss = 0x3201;
constexpr UINT_PTR kTimerIdOutsideWatch = 0x3202;
constexpr UINT_PTR kTimerIdLivePeekDebounce = 0x3203;
constexpr uint32_t kGraceDismissDelayMs = 160;
constexpr uint32_t kOutsideWatchIntervalMs = 30;

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

// Undocumented dwmapi.dll ordinal 113: DwmpActivateLivePreview
using DwmpActivateLivePreviewFn = HRESULT(WINAPI*)(
    BOOL enable,
    HWND peek_hwnd,
    HWND topmost_exclude_hwnd,
    UINT peek_type,
     void* reserved);

[[nodiscard]] DwmpActivateLivePreviewFn GetDwmpActivateLivePreview() noexcept {
    static DwmpActivateLivePreviewFn s_fn = []() noexcept -> DwmpActivateLivePreviewFn {
        HMODULE h_dwm = ::GetModuleHandleW(L"dwmapi.dll");
        if (!h_dwm) {
            h_dwm = ::LoadLibraryW(L"dwmapi.dll");
        }
        if (!h_dwm) {
            return nullptr;
        }
        return reinterpret_cast<DwmpActivateLivePreviewFn>(
            ::GetProcAddress(h_dwm, MAKEINTRESOURCEA(113)));
    }();
    return s_fn;
}

[[nodiscard]] constexpr int32_t ClampIntSafe(int32_t val, int32_t lo, int32_t hi) noexcept {
    return (hi < lo) ? lo : std::clamp(val, lo, hi);
}

[[nodiscard]] RectI QueryWindowNormalPlacementRect(HWND hwnd, HMONITOR preferred_monitor) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }
    if (!::IsIconic(hwnd)) {
        RECT rc{};
        if (::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)) == S_OK ||
            ::GetWindowRect(hwnd, &rc)) {
            return os::Win32Window::FromWin32Rect(rc);
        }
    }

    const HMONITOR mon = preferred_monitor
                             ? preferred_monitor
                             : ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const bool has_mon_info = (::GetMonitorInfoW(mon, &mi) != FALSE);

    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (::GetWindowPlacement(hwnd, &wp)) {
        if ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0 && has_mon_info) {
            return os::Win32Window::FromWin32Rect(mi.rcWork);
        }
        RectI normal_rc = os::Win32Window::FromWin32Rect(wp.rcNormalPosition);
        // WINDOWPLACEMENT::rcNormalPosition is in workspace coordinates; shift by work-area offset
        if (has_mon_info) {
            const int32_t dx = mi.rcWork.left - mi.rcMonitor.left;
            const int32_t dy = mi.rcWork.top - mi.rcMonitor.top;
            normal_rc = normal_rc.Offset(dx, dy);
        }
        return normal_rc;
    }
    return {};
}

[[nodiscard]] RectI FitAspectRatioBox(
    const RectI& container_px,
    int32_t src_w,
    int32_t src_h) noexcept {
    if (container_px.IsEmpty() || src_w <= 0 || src_h <= 0) {
        return container_px;
    }

    const float box_w = static_cast<float>(container_px.Width());
    const float box_h = static_cast<float>(container_px.Height());
    const float scale = (std::min)(
        box_w / static_cast<float>(src_w),
        box_h / static_cast<float>(src_h));

    const int32_t dst_w = (std::max)(1, static_cast<int32_t>(std::lround(src_w * scale)));
    const int32_t dst_h = (std::max)(1, static_cast<int32_t>(std::lround(src_h * scale)));
    const int32_t dst_x = container_px.left + (container_px.Width() - dst_w) / 2;
    const int32_t dst_y = container_px.top + (container_px.Height() - dst_h) / 2;
    return RectI::FromXYWH(dst_x, dst_y, dst_w, dst_h);
}

[[nodiscard]] HWND FindDesktopWindowForMonitor(HMONITOR target_mon, HWND self_hwnd) noexcept {
    const DWORD self_pid = ::GetCurrentProcessId();
    HWND first_own_desktop = nullptr;
    HWND cur = nullptr;
    while ((cur = ::FindWindowExW(nullptr, cur, kDesktopWindowClass, nullptr)) != nullptr) {
        if (cur == self_hwnd || !::IsWindowVisible(cur)) {
            continue;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(cur, &pid);
        if (pid != self_pid) {
            continue;
        }
        if (first_own_desktop == nullptr) {
            first_own_desktop = cur;
        }
        if (target_mon != nullptr &&
            ::MonitorFromWindow(cur, MONITOR_DEFAULTTONULL) == target_mon) {
            return cur;
        }
    }

    const HWND shell_wnd = ::GetShellWindow();
    if (shell_wnd != nullptr && shell_wnd != self_hwnd && ::IsWindowVisible(shell_wnd)) {
        if (target_mon == nullptr ||
            ::MonitorFromWindow(shell_wnd, MONITOR_DEFAULTTONEAREST) == target_mon) {
            return shell_wnd;
        }
        if (first_own_desktop == nullptr) {
            return shell_wnd;
        }
    }

    return first_own_desktop;
}

[[nodiscard]] HWND FindTaskbarWindowForMonitor(HMONITOR target_mon, HWND self_hwnd) noexcept {
    if (target_mon == nullptr) {
        return nullptr;
    }
    const DWORD self_pid = ::GetCurrentProcessId();
    const wchar_t* const kTaskbarClasses[] = {
        kSystemTrayWindowClass,
        kSecondaryTaskbarWindowClass,
    };
    for (const wchar_t* cls_name : kTaskbarClasses) {
        HWND cur = nullptr;
        while ((cur = ::FindWindowExW(nullptr, cur, cls_name, nullptr)) != nullptr) {
            if (cur == self_hwnd || !::IsWindowVisible(cur)) {
                continue;
            }
            DWORD pid = 0;
            ::GetWindowThreadProcessId(cur, &pid);
            if (pid != self_pid) {
                continue;
            }
            if (::MonitorFromWindow(cur, MONITOR_DEFAULTTONEAREST) == target_mon) {
                return cur;
            }
        }
    }
    return nullptr;
}

} // namespace

// ============================================================================
// ThumbnailPeekFlyout::LivePeekOverlayWindow
// Non-activating 1:1 Desktop Lossless Live Window Peek overlay
// ============================================================================

class ThumbnailPeekFlyout::LivePeekOverlayWindow : public os::Win32Window {
public:
    LivePeekOverlayWindow() = default;
    ~LivePeekOverlayWindow() noexcept override {
        Shutdown();
    }

    bool Initialize(
        RenderEngine* engine,
        BrushAndFontCache* /*brushes*/,
        ThemeManager* theme_mgr) {
        engine_ = engine;
        theme_mgr_ = theme_mgr;

        os::WindowCreateParams params{};
        params.class_name = kLivePeekOverlayWindowClass;
        params.window_name = L"LiteShell Live Window Peek";
        params.style = WS_POPUP;
        params.ex_style =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
            WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;
        params.bounds = RectI{0, 0, 1, 1};

        if (!Create(params)) {
            return false;
        }
        return surface_.Initialize(engine_, GetHwnd(), 1, 1, GetDpi());
    }

    void Shutdown() noexcept {
        StopPeek();
        surface_.Shutdown();
        Destroy();
    }

    void StartPeek(
        ThumbnailPeekFlyout* owner,
        HWND target_hwnd,
        HWND flyout_hwnd,
        HMONITOR monitor,
        const RectI& saved_screen_rect) {
        if (!IsValid() || !target_hwnd || !::IsWindow(target_hwnd)) {
            return;
        }

        UnregisterPeekThumbnails();
        fallback_bitmap_ = nullptr;

        const bool is_minimized = (::IsIconic(target_hwnd) != FALSE);
        RectI raw_win_rc{};
        RectI ext_frame_rc{};
        if (!is_minimized) {
            RECT wrc{};
            if (::GetWindowRect(target_hwnd, &wrc)) {
                raw_win_rc = os::Win32Window::FromWin32Rect(wrc);
            }
            RECT erc{};
            if (::DwmGetWindowAttribute(
                    target_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &erc, sizeof(erc)) == S_OK) {
                ext_frame_rc = os::Win32Window::FromWin32Rect(erc);
            }
        }

        RectI win_screen_rc = !saved_screen_rect.IsEmpty() && is_minimized
                                  ? saved_screen_rect
                                  : (!ext_frame_rc.IsEmpty()
                                         ? ext_frame_rc
                                         : (!raw_win_rc.IsEmpty()
                                                ? raw_win_rc
                                                : QueryWindowNormalPlacementRect(target_hwnd, monitor)));

        HMONITOR target_mon = nullptr;
        if (!win_screen_rc.IsEmpty()) {
            const RECT probe_rc = os::Win32Window::ToWin32Rect(win_screen_rc);
            target_mon = ::MonitorFromRect(&probe_rc, MONITOR_DEFAULTTONEAREST);
        }
        if (!target_mon) {
            target_mon =
                monitor ? monitor : ::MonitorFromWindow(target_hwnd, MONITOR_DEFAULTTOPRIMARY);
        }

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RectI mon_bounds{0, 0, 1920, 1080};
        RectI work_bounds{0, 0, 1920, 1032};
        if (::GetMonitorInfoW(target_mon, &mi)) {
            mon_bounds = os::Win32Window::FromWin32Rect(mi.rcMonitor);
            work_bounds = os::Win32Window::FromWin32Rect(mi.rcWork);
            if (work_bounds.IsEmpty()) {
                work_bounds = mon_bounds;
            }
        }

        if (win_screen_rc.IsEmpty()) {
            win_screen_rc = work_bounds;
        }

        const RectI overlay_bounds = mon_bounds;
        const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(target_mon);

        // Enforce Z-order stack: ThumbnailPeekFlyout > TaskbarWindow > LivePeekOverlayWindow
        // so the expanded full-height taskbar is never sliced across any visibility mode while
        // its backdrop blur cleanly samples the full-monitor Live Peek scene underneath.
        const bool flyout_topmost =
            flyout_hwnd != nullptr && ::IsWindow(flyout_hwnd) &&
            (::GetWindowLongPtrW(flyout_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        if (flyout_topmost) {
            ::SetWindowPos(
                flyout_hwnd,
                HWND_TOPMOST,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }

        const HWND taskbar_hwnd = FindTaskbarWindowForMonitor(target_mon, GetHwnd());
        const bool taskbar_topmost =
            taskbar_hwnd != nullptr && taskbar_hwnd != flyout_hwnd &&
            (::GetWindowLongPtrW(taskbar_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        if (taskbar_topmost) {
            ::SetWindowPos(
                taskbar_hwnd,
                flyout_topmost ? flyout_hwnd : HWND_TOPMOST,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }

        const HWND insert_after =
            taskbar_topmost ? taskbar_hwnd : (flyout_topmost ? flyout_hwnd : HWND_TOPMOST);
        ::SetWindowPos(
            GetHwnd(),
            insert_after,
            overlay_bounds.left,
            overlay_bounds.top,
            overlay_bounds.Width(),
            overlay_bounds.Height(),
            SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);

        target_local_rect_px_ = win_screen_rc.Offset(-overlay_bounds.left, -overlay_bounds.top);
        const RectI full_local_rc{0, 0, overlay_bounds.Width(), overlay_bounds.Height()};

        // 1. Register zero-copy DWM desktop background thumbnail first (bottom Z-order in DWM thumbnail list)
        const HWND desktop_hwnd = FindDesktopWindowForMonitor(target_mon, GetHwnd());
        RectI desk_screen_bounds = mon_bounds;
        SizeI desk_src_size{mon_bounds.Width(), mon_bounds.Height()};
        bool has_desktop_source = false;
        if (desktop_hwnd != nullptr && desktop_hwnd != target_hwnd) {
            RECT dwrc{};
            if (::GetWindowRect(desktop_hwnd, &dwrc)) {
                desk_screen_bounds = os::Win32Window::FromWin32Rect(dwrc);
            }
            if (RegisterDesktopBackgroundStrip(
                    desktop_hwnd,
                    desk_screen_bounds,
                    &desk_src_size,
                    overlay_bounds,
                    full_local_rc)) {
                has_desktop_source = true;
            }
        }

        // 2. Register 1:1 DWM live thumbnail for target_hwnd on top of desktop_bg_thumbs_
        BOOL has_iconic_bmp = FALSE;
        if (is_minimized) {
            (void)::DwmGetWindowAttribute(
                target_hwnd,
                DWMWA_HAS_ICONIC_BITMAP,
                &has_iconic_bmp,
                sizeof(has_iconic_bmp));
        }
        if (SUCCEEDED(::DwmRegisterThumbnail(GetHwnd(), target_hwnd, &dwm_thumb_)) &&
            dwm_thumb_ != nullptr) {
            SIZE src_sz{};
            if (SUCCEEDED(::DwmQueryThumbnailSourceSize(dwm_thumb_, &src_sz)) &&
                ThumbnailPeekFlyout::IsDwmThumbnailSourceUsable(
                    target_hwnd, src_sz, is_minimized, has_iconic_bmp != FALSE, target_mon)) {
                if (!is_minimized && !raw_win_rc.IsEmpty() && !ext_frame_rc.IsEmpty()) {
                    const int32_t diff_raw =
                        std::abs(static_cast<int32_t>(src_sz.cx) - raw_win_rc.Width());
                    const int32_t diff_ext =
                        std::abs(static_cast<int32_t>(src_sz.cx) - ext_frame_rc.Width());
                    const RectI matched_rc = (diff_raw <= diff_ext) ? raw_win_rc : ext_frame_rc;
                    target_local_rect_px_ =
                        matched_rc.Offset(-overlay_bounds.left, -overlay_bounds.top);
                }
                DWM_THUMBNAIL_PROPERTIES props{};
                props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY;
                props.rcDestination = os::Win32Window::ToWin32Rect(target_local_rect_px_);
                props.fVisible = TRUE;
                props.opacity = 255;
                (void)::DwmUpdateThumbnailProperties(dwm_thumb_, &props);
            } else {
                UnregisterTargetThumbnail();
            }
        }

        // 3. Lazy fallback: only query/draw GDI snapshot when DWM live thumbnail is unavailable
        if (dwm_thumb_ == nullptr && owner != nullptr) {
            if (!raw_win_rc.IsEmpty()) {
                target_local_rect_px_ =
                    raw_win_rc.Offset(-overlay_bounds.left, -overlay_bounds.top);
            }
            fallback_bitmap_ = owner->ResolveOrCaptureSnapshotBitmap(target_hwnd);

            // Because DWM renders HTHUMBNAIL visuals above the window's SwapChainSurface,
            // carve a clean rectangular opening at target_local_rect_px_ using 4 surrounding
            // desktop thumbnail strips so fallback_bitmap_ on surface_ is unobstructed.
            if (fallback_bitmap_ != nullptr && has_desktop_source) {
                const RectI hole = target_local_rect_px_.Intersect(full_local_rc);
                if (!hole.IsEmpty()) {
                    UnregisterDesktopBackgroundThumbnails();
                    const RectI strips[4] = {
                        RectI{0, 0, full_local_rc.right, hole.top},
                        RectI{0, hole.bottom, full_local_rc.right, full_local_rc.bottom},
                        RectI{0, hole.top, hole.left, hole.bottom},
                        RectI{hole.right, hole.top, full_local_rc.right, hole.bottom},
                    };
                    for (const RectI& strip : strips) {
                        if (!strip.IsEmpty()) {
                            (void)RegisterDesktopBackgroundStrip(
                                desktop_hwnd,
                                desk_screen_bounds,
                                &desk_src_size,
                                overlay_bounds,
                                strip);
                        }
                    }
                }
            }
        }

        PaintOverlay(overlay_bounds.Width(), overlay_bounds.Height(), dpi);
    }

    void StopPeek() noexcept {
        UnregisterPeekThumbnails();
        fallback_bitmap_ = nullptr;
        if (IsValid() && IsVisible()) {
            Hide();
        }
        surface_.SuspendSurfaceResources();
    }

    void OnDeviceLostRecovered() {
        if (IsValid() && IsVisible()) {
            if (surface_.IsValid()) {
                (void)surface_.RecreateSurfaceResources();
            }
        } else {
            surface_.SuspendSurfaceResources();
        }
    }

protected:
    void OnDpiChanged(uint32_t /*new_dpi*/, const RectI& /*suggested_rect*/) override {
        // Overlay geometry is always computed explicitly from the target monitor in StartPeek().
        // Suppress Win32Window::OnDpiChanged() so Windows' suggested_rect never shrinks/shifts it.
    }

    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        if (msg == WM_MOUSEACTIVATE) {
            return MA_NOACTIVATE;
        }
        if (msg == WM_NCHITTEST) {
            return HTTRANSPARENT;
        }
        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

private:
    void UnregisterTargetThumbnail() noexcept {
        if (dwm_thumb_ != nullptr) {
            ::DwmUnregisterThumbnail(dwm_thumb_);
            dwm_thumb_ = nullptr;
        }
    }

    void UnregisterDesktopBackgroundThumbnails() noexcept {
        for (size_t i = 0; i < desktop_bg_thumb_count_; ++i) {
            if (desktop_bg_thumbs_[i] != nullptr) {
                ::DwmUnregisterThumbnail(desktop_bg_thumbs_[i]);
                desktop_bg_thumbs_[i] = nullptr;
            }
        }
        desktop_bg_thumb_count_ = 0;
    }

    void UnregisterPeekThumbnails() noexcept {
        UnregisterTargetThumbnail();
        UnregisterDesktopBackgroundThumbnails();
    }

    bool RegisterDesktopBackgroundStrip(
        HWND desktop_hwnd,
        const RectI& desk_screen_bounds,
        SizeI* inout_desk_src_size,
        const RectI& overlay_bounds,
        const RectI& local_dst_rect) noexcept {
        if (desktop_hwnd == nullptr || local_dst_rect.IsEmpty() ||
            desktop_bg_thumb_count_ >= desktop_bg_thumbs_.size()) {
            return false;
        }

        HTHUMBNAIL thumb = nullptr;
        if (FAILED(::DwmRegisterThumbnail(GetHwnd(), desktop_hwnd, &thumb)) || thumb == nullptr) {
            return false;
        }

        SIZE queried_sz{};
        if (SUCCEEDED(::DwmQueryThumbnailSourceSize(thumb, &queried_sz)) &&
            queried_sz.cx > 0 && queried_sz.cy > 0) {
            if (inout_desk_src_size != nullptr) {
                *inout_desk_src_size = SizeI{queried_sz.cx, queried_sz.cy};
            }
        }

        const SizeI src_limit = (inout_desk_src_size != nullptr &&
                                 inout_desk_src_size->width > 0 &&
                                 inout_desk_src_size->height > 0)
                                    ? *inout_desk_src_size
                                    : SizeI{desk_screen_bounds.Width(), desk_screen_bounds.Height()};
        if (src_limit.width <= 0 || src_limit.height <= 0) {
            ::DwmUnregisterThumbnail(thumb);
            return false;
        }

        const RectI raw_src = local_dst_rect.Offset(
            overlay_bounds.left - desk_screen_bounds.left,
            overlay_bounds.top - desk_screen_bounds.top);
        const RectI clamped_src = raw_src.Intersect(RectI{0, 0, src_limit.width, src_limit.height});
        if (clamped_src.IsEmpty()) {
            ::DwmUnregisterThumbnail(thumb);
            return false;
        }

        const RectI adjusted_dst{
            local_dst_rect.left + (clamped_src.left - raw_src.left),
            local_dst_rect.top + (clamped_src.top - raw_src.top),
            local_dst_rect.right - (raw_src.right - clamped_src.right),
            local_dst_rect.bottom - (raw_src.bottom - clamped_src.bottom),
        };
        if (adjusted_dst.IsEmpty()) {
            ::DwmUnregisterThumbnail(thumb);
            return false;
        }

        DWM_THUMBNAIL_PROPERTIES props{};
        props.dwFlags =
            DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE |
            DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        props.rcDestination = os::Win32Window::ToWin32Rect(adjusted_dst);
        props.rcSource = os::Win32Window::ToWin32Rect(clamped_src);
        props.fVisible = TRUE;
        props.opacity = 255;
        props.fSourceClientAreaOnly = FALSE;
        if (FAILED(::DwmUpdateThumbnailProperties(thumb, &props))) {
            ::DwmUnregisterThumbnail(thumb);
            return false;
        }

        desktop_bg_thumbs_[desktop_bg_thumb_count_++] = thumb;
        return true;
    }

    void PaintOverlay(int32_t overlay_w_px, int32_t overlay_h_px, uint32_t dpi) {
        ColorRgba clear_color{0.12f, 0.12f, 0.18f, 1.0f};
        if (theme_mgr_) {
            clear_color = theme_mgr_->GetResolvedTheme().fallback_solid_color;
            clear_color.a = 1.0f;
        }

        const bool need_snapshot_draw = (dwm_thumb_ == nullptr && fallback_bitmap_ != nullptr);
        if (!need_snapshot_draw) {
            // Pure DWM hardware composition path: keep only a 1x1 solid curtain pixel
            // (stretched by DXGI_SCALING_STRETCH at ~0 KB VRAM cost) instead of a full-screen swapchain!
            if (!surface_.Resize(1, 1, dpi) || !surface_.BeginDraw(clear_color)) {
                return;
            }
            (void)surface_.EndDrawAndPresent(false);
            return;
        }

        if (!surface_.Resize((std::max)(1, overlay_w_px), (std::max)(1, overlay_h_px), dpi) ||
            !surface_.BeginDraw(clear_color)) {
            return;
        }

        ID2D1DeviceContext* dc = surface_.GetDeviceContext();
        const float scale = surface_.GetScaleFactor();
        const D2D1_RECT_F target_dip = D2D1::RectF(
            static_cast<float>(target_local_rect_px_.left) / scale,
            static_cast<float>(target_local_rect_px_.top) / scale,
            static_cast<float>(target_local_rect_px_.right) / scale,
            static_cast<float>(target_local_rect_px_.bottom) / scale);

        dc->DrawBitmap(
            fallback_bitmap_,
            target_dip,
            1.0f,
            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        (void)surface_.EndDrawAndPresent(false);
    }

    RenderEngine* engine_ = nullptr;
    ThemeManager* theme_mgr_ = nullptr;
    core::SwapChainSurface surface_;
    std::array<HTHUMBNAIL, 4> desktop_bg_thumbs_{};
    size_t desktop_bg_thumb_count_ = 0;
    HTHUMBNAIL dwm_thumb_ = nullptr;
    RectI target_local_rect_px_{};
    ID2D1Bitmap1* fallback_bitmap_ = nullptr;
};

// ============================================================================
// ThumbnailPeekFlyout::CardsStripWidget
// ============================================================================

class ThumbnailPeekFlyout::CardsStripWidget : public ui::Widget {
public:
    explicit CardsStripWidget(ThumbnailPeekFlyout* owner) : owner_(owner) {
        SetId("taskbar.thumbnail_peek_strip");
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || !owner_) {
            return;
        }

        const RectF local = GetLocalBounds();
        float radius = 8.0f;
        bool is_dark_mode = true;
        {
            ColorRgba bg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BgElevated);
            if (owner_->ctx_.themeManager != nullptr) {
                const auto theme = owner_->ctx_.themeManager->GetResolvedTheme();
                radius = theme.corner_radius_dip;
                is_dark_mode = theme.is_dark_mode;
                bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
                    theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, true);
            } else {
                const float bg_luma =
                    0.2126f * bg_col.r + 0.7152f * bg_col.g + 0.0722f * bg_col.b;
                is_dark_mode = (bg_luma < 0.5f);
            }
            if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
                const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
                    D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()),
                    radius,
                    radius);
                ctx.dc->FillRoundedRectangle(bg_rr, bg_br);
            }
        }

        const bool is_list = owner_->list_mode_;
        if (is_list) {
            core::PushPixelSnappedClip(
                ctx.dc,
                D2D1::RectF(
                    kOuterPaddingDip,
                    kOuterPaddingDip,
                    local.Width() - kOuterPaddingDip,
                    local.Height() - kOuterPaddingDip),
                ctx.scale_factor);
        }

        const size_t card_count = owner_->cards_.size();
        for (size_t i = 0; i < card_count; ++i) {
            const auto& card = owner_->cards_[i];
            if (is_list &&
                (card.card_rect_dip.bottom < kOuterPaddingDip ||
                 card.card_rect_dip.top > local.Height() - kOuterPaddingDip)) {
                continue;
            }

            const bool card_hovered =
                (owner_->hovered_card_index_.has_value() && *owner_->hovered_card_index_ == i);
            const bool close_hovered = card_hovered && owner_->hovered_close_button_;
            const float header_h = is_list ? card.card_rect_dip.Height() : kCardHeaderHeightDip;

            // 1. Card / Row background tint (cards only tint on hover with rounded corners; list rows also mark active)
            const bool show_active_plate = is_list && card.instance.is_active;
            if (card_hovered || show_active_plate) {
                if (auto* plate_br = ctx.brushes->GetBrush(
                        card_hovered ? core::ThemeBrushRole::HoverOverlay
                                     : core::ThemeBrushRole::BgSurface)) {
                    if (is_list) {
                        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
                            D2D1::RectF(
                                card.card_rect_dip.left,
                                card.card_rect_dip.top,
                                card.card_rect_dip.right,
                                card.card_rect_dip.bottom),
                            kCardCornerRadiusDip,
                            kCardCornerRadiusDip);
                        ctx.dc->FillRoundedRectangle(card_rr, plate_br);
                    } else {
                        const float plate_left = (i == 0) ? 0.0f : card.card_rect_dip.left;
                        const float plate_right =
                            (i + 1 == card_count) ? local.Width() : card.card_rect_dip.right;
                        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
                            D2D1::RectF(plate_left, 0.0f, plate_right, local.Height()),
                            radius,
                            radius);
                        ctx.dc->FillRoundedRectangle(card_rr, plate_br);
                    }
                }
            }

            if (is_list && card.instance.is_active) {
                if (auto* accent_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
                    const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                        D2D1::RectF(
                            card.card_rect_dip.left + 2.0f,
                            card.card_rect_dip.top + 8.0f,
                            card.card_rect_dip.left + 5.0f,
                            card.card_rect_dip.bottom - 8.0f),
                        1.5f,
                        1.5f);
                    ctx.dc->FillRoundedRectangle(pill_rr, accent_br);
                }
            }

            // 2. Card / Row Header: App Icon (16 DIP) + Window Title + '×' Close Button
            const float icon_left = card.card_rect_dip.left + (is_list ? 10.0f : 8.0f);
            const float icon_top = card.card_rect_dip.top + (header_h - 16.0f) * 0.5f;
            const RectF icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                RectF::FromXYWH(icon_left, icon_top, 16.0f, 16.0f), ctx.dpi);
            const D2D1_RECT_F icon_rc = D2D1::RectF(
                icon_snap.left, icon_snap.top, icon_snap.right, icon_snap.bottom);

            if (ID2D1Bitmap1* icon_bmp =
                    owner_->ResolveCardHighResIconBitmap(card.instance, ctx.dpi, 16.0f)) {
                const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
                const uint32_t dest_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(16.0f, ctx.dpi)));
                const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                ctx.dc->DrawBitmap(
                    icon_bmp,
                    icon_rc,
                    1.0f,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::AppWindow,
                    RectF{icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom},
                    core::ThemeBrushRole::TextSecondary,
                    13.0f);
            }

            const float title_left = icon_left + 22.0f;
            const float title_right = card.close_btn_rect_dip.left - 4.0f;
            const std::wstring_view title_str =
                !card.instance.thumbnail_tooltip.empty()
                    ? std::wstring_view(card.instance.thumbnail_tooltip)
                    : (!card.instance.title.empty()
                           ? std::wstring_view(card.instance.title)
                           : std::wstring_view(owner_->current_group_.display_name));

            if (title_right > title_left) {
                if (auto title_layout = ctx.brushes->CreateTextLayout(
                        title_str,
                        core::TextFormatRole::Caption,
                        title_right - title_left,
                        header_h,
                        true /* ellipsis */)) {
                    title_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    if (auto* txt_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(title_left, card.card_rect_dip.top),
                            title_layout.Get(),
                            txt_br);
                    }
                }
            }

            // Close button ('×')
            if (close_hovered) {
                if (auto* danger_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)) {
                    const D2D1_ROUNDED_RECT close_rr = D2D1::RoundedRect(
                        D2D1::RectF(
                            card.close_btn_rect_dip.left,
                            card.close_btn_rect_dip.top,
                            card.close_btn_rect_dip.right,
                            card.close_btn_rect_dip.bottom),
                        4.0f,
                        4.0f);
                    ctx.dc->FillRoundedRectangle(close_rr, danger_br);
                }
            }
            if (card_hovered || is_list) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::ChromeClose,
                    card.close_btn_rect_dip,
                    close_hovered ? core::ThemeBrushRole::White
                                  : core::ThemeBrushRole::TextSecondary,
                    10.0f);
            }

            if (is_list) {
                continue;
            }

            // 3. Preview Box: If DWM thumbnail is not active (e.g. minimized window freeze fallback),
            // draw the cached pre-minimize last-frame bitmap or centered app icon fallback cleanly
            // on the unified card surface without nested boxes.
            const RectF& pbox = card.preview_box_rect_dip;

            if (!card.dwm_thumb_valid && !card.dwm_proxy_awaiting_iconic_bitmap) {
                if (ID2D1Bitmap1* snap_bmp =
                        owner_->ResolveOrCaptureSnapshotBitmap(card.instance.hwnd)) {
                    const D2D1_SIZE_U snap_sz = snap_bmp->GetPixelSize();
                    const uint32_t paint_dpi = (ctx.dpi >= 96) ? ctx.dpi : owner_->GetDpi();
                    const RectI box_px{
                        DipToPhysical(pbox.left, paint_dpi),
                        DipToPhysical(pbox.top, paint_dpi),
                        DipToPhysical(pbox.right, paint_dpi),
                        DipToPhysical(pbox.bottom, paint_dpi)};
                    const RectI fit_px = FitAspectRatioBox(
                        box_px,
                        static_cast<int32_t>(snap_sz.width),
                        static_cast<int32_t>(snap_sz.height));
                    const RectF fit_dip{
                        PhysicalToDip(fit_px.left, paint_dpi),
                        PhysicalToDip(fit_px.top, paint_dpi),
                        PhysicalToDip(fit_px.right, paint_dpi),
                        PhysicalToDip(fit_px.bottom, paint_dpi)};
                    ctx.dc->DrawBitmap(
                        snap_bmp,
                        D2D1::RectF(fit_dip.left, fit_dip.top, fit_dip.right, fit_dip.bottom),
                        1.0f,
                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else {
                    constexpr float kFallbackIconDip = 48.0f;
                    const float cx = pbox.Center().x;
                    const float cy = pbox.Center().y;

                    const RectF fb_icon_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                        RectF::FromXYWH(
                            cx - kFallbackIconDip * 0.5f,
                            cy - kFallbackIconDip * 0.5f,
                            kFallbackIconDip,
                            kFallbackIconDip),
                        ctx.dpi);
                    if (ID2D1Bitmap1* hi_icon =
                            owner_->ResolveCardHighResIconBitmap(card.instance, ctx.dpi, kFallbackIconDip)) {
                        const D2D1_SIZE_U bmp_px = hi_icon->GetPixelSize();
                        const uint32_t dest_px =
                            static_cast<uint32_t>((std::max)(1, DipToPhysical(kFallbackIconDip, ctx.dpi)));
                        const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                        ctx.dc->DrawBitmap(
                            hi_icon,
                            D2D1::RectF(fb_icon_rc.left, fb_icon_rc.top, fb_icon_rc.right, fb_icon_rc.bottom),
                            0.96f,
                            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    } else {
                        ctx.brushes->DrawIconGlyph(
                            ctx.dc,
                            core::FluentIconGlyph::TaskView,
                            fb_icon_rc,
                            core::ThemeBrushRole::AccentTextFill,
                            36.0f);
                    }
                }
            }

            // 4. ITaskbarList3 Thumbnail Toolbar Buttons (e.g. media Prev / Play-Pause / Next)
            const size_t tb_count = (std::min)(
                card.thumb_btn_rects_dip.size(), card.instance.thumb_buttons.size());
            for (size_t j = 0; j < tb_count; ++j) {
                const auto& btn = card.instance.thumb_buttons[j];
                const RectF& btn_rc = card.thumb_btn_rects_dip[j];
                const bool clickable = btn.IsClickable();
                const bool btn_hovered =
                    clickable && card_hovered &&
                    owner_->hovered_thumb_btn_index_.has_value() &&
                    *owner_->hovered_thumb_btn_index_ == j;
                const bool btn_pressed =
                    btn_hovered &&
                    owner_->pressed_card_index_.has_value() &&
                    *owner_->pressed_card_index_ == i &&
                    owner_->pressed_thumb_btn_index_.has_value() &&
                    *owner_->pressed_thumb_btn_index_ == j;

                if (!btn.IsNoBackground() && (btn_hovered || btn_pressed)) {
                    if (auto* btn_bg = ctx.brushes->GetBrush(
                            btn_pressed ? core::ThemeBrushRole::PressedOverlay
                                        : core::ThemeBrushRole::HoverOverlay)) {
                        const D2D1_ROUNDED_RECT btn_rr = D2D1::RoundedRect(
                            D2D1::RectF(btn_rc.left, btn_rc.top, btn_rc.right, btn_rc.bottom),
                            kThumbBtnCornerRadiusDip,
                            kThumbBtnCornerRadiusDip);
                        ctx.dc->FillRoundedRectangle(btn_rr, btn_bg);
                    }
                }

                if (ID2D1Bitmap1* btn_bmp =
                        owner_->ResolveThumbBarIconBitmap(btn.icon, is_dark_mode)) {
                    const float icon_dim = (std::min)(
                        kThumbBtnIconDip,
                        (std::max)(8.0f, (std::min)(btn_rc.Width(), btn_rc.Height()) - 4.0f));
                    const RectF tb_icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                        RectF::FromXYWH(
                            btn_rc.Center().x - icon_dim * 0.5f,
                            btn_rc.Center().y - icon_dim * 0.5f,
                            icon_dim,
                            icon_dim),
                        ctx.dpi);
                    const D2D1_SIZE_U bmp_px = btn_bmp->GetPixelSize();
                    const uint32_t dest_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_dim, ctx.dpi)));
                    const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                    const float opacity = btn.IsDisabled()
                                              ? 0.38f
                                              : (btn_pressed ? 0.80f : 1.0f);
                    ctx.dc->DrawBitmap(
                        btn_bmp,
                        D2D1::RectF(
                            tb_icon_snap.left, tb_icon_snap.top, tb_icon_snap.right, tb_icon_snap.bottom),
                        opacity,
                        exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                   : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                }
            }
        }

        if (is_list) {
            ctx.dc->PopAxisAlignedClip();

            // Unified Modern Scrollbar when list exceeds max viewport height
            if (HasListScrollbar()) {
                const RectF sb_track = GetScrollbarTrackRect();
                const float view_h = sb_track.Height();
                const float content_h = view_h + owner_->list_max_scroll_dip_;
                scrollbar_.Paint(
                    ctx,
                    sb_track,
                    content_h,
                    view_h,
                    owner_->list_scroll_offset_dip_,
                    local.Width(),
                    ui::ScrollbarStyle::kFlyoutRightInsetDip,
                    20.0f);
            }
        }

        if (auto* border_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
            const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                D2D1::RectF(0.5f, 0.5f, local.Width() - 0.5f, local.Height() - 0.5f),
                radius,
                radius);
            ctx.dc->DrawRoundedRectangle(outer_rr, border_br, 1.0f);
        }
    }

    void ResetScrollbar() noexcept {
        scrollbar_.Reset();
    }

    bool ClearScrollbarHover() noexcept {
        const bool was_hovered = scrollbar_.hovered;
        scrollbar_.hovered = false;
        return was_hovered;
    }

    [[nodiscard]] bool HasListScrollbar() const noexcept {
        return owner_ != nullptr && owner_->list_mode_ && owner_->list_max_scroll_dip_ > 0.5f;
    }

    [[nodiscard]] RectF GetScrollbarTrackRect() const noexcept {
        const RectF local = GetLocalBounds();
        return ui::InlineVerticalScrollbar::MakeRightTrackRect(
            local.Width(), kOuterPaddingDip, local.Height() - kOuterPaddingDip, 10.0f);
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }

        const RectF sb_track = GetScrollbarTrackRect();
        const float view_h = sb_track.Height();
        const float content_h = view_h + owner_->list_max_scroll_dip_;
        bool sb_changed = false;
        if (scrollbar_.HandleMouseMove(
                sb_track,
                content_h,
                view_h,
                event.local_pos_dip,
                owner_->list_scroll_offset_dip_,
                &sb_changed,
                20.0f)) {
            if (sb_changed) {
                owner_->RecalculateListCardRects();
                Invalidate();
            }
            event.handled = true;
            return;
        }

        const bool sb_hov_changed =
            scrollbar_.UpdateHover(HasListScrollbar(), sb_track, event.local_pos_dip);

        std::optional<size_t> hit_card;
        bool hit_close = false;
        std::optional<size_t> hit_thumb_btn;

        if (!scrollbar_.hovered) {
            const RectF local = GetLocalBounds();
            const size_t card_count = owner_->cards_.size();
            for (size_t i = 0; i < card_count; ++i) {
                RectF hit_rc = owner_->cards_[i].card_rect_dip;
                if (!owner_->list_mode_) {
                    hit_rc.top = 0.0f;
                    hit_rc.bottom = local.Height();
                    if (i == 0) {
                        hit_rc.left = 0.0f;
                    }
                    if (i + 1 == card_count) {
                        hit_rc.right = local.Width();
                    }
                }
                if (hit_rc.Contains(event.local_pos_dip)) {
                    hit_card = i;
                    hit_close = owner_->cards_[i].close_btn_rect_dip.Contains(event.local_pos_dip);
                    if (!hit_close && !owner_->list_mode_) {
                        const auto& rects = owner_->cards_[i].thumb_btn_rects_dip;
                        for (size_t j = 0; j < rects.size(); ++j) {
                            if (rects[j].Contains(event.local_pos_dip)) {
                                hit_thumb_btn = j;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }

        const float move_delta =
            std::abs(event.local_pos_dip.x - owner_->last_card_mouse_pos_dip_.x) +
            std::abs(event.local_pos_dip.y - owner_->last_card_mouse_pos_dip_.y);
        owner_->last_card_mouse_pos_dip_ = event.local_pos_dip;

        if (sb_hov_changed || hit_card != owner_->hovered_card_index_ ||
            hit_close != owner_->hovered_close_button_ ||
            hit_thumb_btn != owner_->hovered_thumb_btn_index_) {
            owner_->hovered_card_index_ = hit_card;
            owner_->hovered_close_button_ = hit_close;
            owner_->hovered_thumb_btn_index_ = hit_thumb_btn;
            Invalidate();

            // Step 2: Entering a preview card triggers 1:1 Desktop Lossless Live Window Peek
            // after a short stationary debounce so sliding across the preview window does not flash Live Peek.
            // Suppress Live Peek while hovering the close button or Thumbnail Toolbar buttons.
            if (hit_card.has_value() && !hit_close && !hit_thumb_btn.has_value() &&
                *hit_card < owner_->cards_.size()) {
                owner_->RequestLiveWindowPeekDebounced(owner_->cards_[*hit_card].instance);
            } else {
                owner_->CancelPendingLiveWindowPeek();
                owner_->StopLiveWindowPeek();
            }
        } else if (hit_card.has_value() && !hit_close && !hit_thumb_btn.has_value() &&
                   *hit_card < owner_->cards_.size() &&
                   move_delta >= kLivePeekMoveResetDip &&
                   owner_->live_peek_pending_) {
            owner_->RequestLiveWindowPeekDebounced(owner_->cards_[*hit_card].instance);
        }
        event.handled = true;
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        owner_->last_card_mouse_pos_dip_ = PointF{-10000.0f, -10000.0f};
        owner_->CancelPendingLiveWindowPeek();
        if (scrollbar_.hovered || owner_->hovered_card_index_.has_value() ||
            owner_->hovered_close_button_ || owner_->hovered_thumb_btn_index_.has_value()) {
            scrollbar_.hovered = false;
            owner_->hovered_card_index_.reset();
            owner_->hovered_close_button_ = false;
            owner_->hovered_thumb_btn_index_.reset();
            owner_->pressed_card_index_.reset();
            owner_->pressed_close_button_ = false;
            owner_->pressed_thumb_btn_index_.reset();
            owner_->StopLiveWindowPeek();
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (event.button == ui::MouseButton::Left && HasListScrollbar()) {
            const RectF sb_track = GetScrollbarTrackRect();
            const float view_h = sb_track.Height();
            const float content_h = view_h + owner_->list_max_scroll_dip_;
            if (scrollbar_.HandleMouseDown(
                    sb_track,
                    content_h,
                    view_h,
                    event.local_pos_dip,
                    owner_->list_scroll_offset_dip_,
                    20.0f)) {
                owner_->pressed_card_index_.reset();
                owner_->pressed_close_button_ = false;
                owner_->pressed_thumb_btn_index_.reset();
                owner_->hovered_card_index_.reset();
                owner_->hovered_close_button_ = false;
                owner_->hovered_thumb_btn_index_.reset();
                owner_->CancelPendingLiveWindowPeek();
                owner_->StopLiveWindowPeek();
                owner_->RecalculateListCardRects();
                CaptureMouse();
                Invalidate();
                event.handled = true;
                return;
            }
        }
        owner_->pressed_card_index_ = owner_->hovered_card_index_;
        owner_->pressed_close_button_ =
            (event.button == ui::MouseButton::Left) && owner_->hovered_close_button_;
        owner_->pressed_thumb_btn_index_ =
            (event.button == ui::MouseButton::Left) ? owner_->hovered_thumb_btn_index_
                                                    : std::nullopt;
        if (owner_->pressed_thumb_btn_index_.has_value()) {
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (event.button == ui::MouseButton::Left &&
            scrollbar_.HandleMouseUp(HasListScrollbar(), GetScrollbarTrackRect(), event.local_pos_dip)) {
            ReleaseMouseCapture();
            Invalidate();
            event.handled = true;
            return;
        }
        const auto down_card = owner_->pressed_card_index_;
        const bool down_close = owner_->pressed_close_button_;
        const auto down_thumb_btn = owner_->pressed_thumb_btn_index_;
        owner_->pressed_card_index_.reset();
        owner_->pressed_close_button_ = false;
        owner_->pressed_thumb_btn_index_.reset();
        if (down_thumb_btn.has_value()) {
            Invalidate();
        }

        if (!owner_->hovered_card_index_.has_value() ||
            owner_->hovered_card_index_ != down_card) {
            event.handled = true;
            return;
        }

        const size_t card_idx = *owner_->hovered_card_index_;
        if (card_idx >= owner_->cards_.size()) {
            event.handled = true;
            return;
        }

        // Step 3:
        // - Middle click anywhere on card OR Left click on '×' close button -> Close window
        // - Left click on Thumbnail Toolbar button -> Send THBN_CLICKED WM_COMMAND
        // - Left click on card body -> Restore & Activate window to foreground
        if (event.button == ui::MouseButton::Middle ||
            (event.button == ui::MouseButton::Left &&
             down_close && owner_->hovered_close_button_)) {
            owner_->CloseCardWindow(card_idx);
        } else if (event.button == ui::MouseButton::Left && down_thumb_btn.has_value()) {
            if (owner_->hovered_thumb_btn_index_ == down_thumb_btn) {
                owner_->InvokeThumbBarButton(card_idx, *down_thumb_btn);
            }
        } else if (event.button == ui::MouseButton::Left &&
                   !owner_->hovered_close_button_ &&
                   !owner_->hovered_thumb_btn_index_.has_value()) {
            const HWND target_hwnd = owner_->cards_[card_idx].instance.hwnd;
            owner_->ActivateCardWindow(target_hwnd);
        }

        event.handled = true;
    }

    void OnMouseWheel(ui::MouseEvent& event) override {
        if (!owner_ || !owner_->list_mode_ || owner_->list_max_scroll_dip_ <= 0.5f) {
            return;
        }
        const float step = (kListRowHeightDip + kListRowGapDip) * 2.0f;
        owner_->list_scroll_offset_dip_ = std::clamp(
            owner_->list_scroll_offset_dip_ - event.wheel_delta * step,
            0.0f,
            owner_->list_max_scroll_dip_);
        owner_->RecalculateListCardRects();

        // Update hovered row under stationary cursor after scrolling
        std::optional<size_t> hit_card;
        bool hit_close = false;
        for (size_t i = 0; i < owner_->cards_.size(); ++i) {
            if (owner_->cards_[i].card_rect_dip.Contains(event.local_pos_dip)) {
                hit_card = i;
                hit_close = owner_->cards_[i].close_btn_rect_dip.Contains(event.local_pos_dip);
                break;
            }
        }
        owner_->hovered_card_index_ = hit_card;
        owner_->hovered_close_button_ = hit_close;
        if (hit_card.has_value() && !hit_close) {
            POINT pt{};
            if (!owner_->IsValid() || !::GetCursorPos(&pt) ||
                owner_->GetWindowBounds().Contains(PointI{pt.x, pt.y})) {
                owner_->StartLiveWindowPeek(owner_->cards_[*hit_card].instance);
            } else {
                owner_->StopLiveWindowPeek();
            }
        } else {
            owner_->StopLiveWindowPeek();
        }
        Invalidate();
        event.handled = true;
    }

    void OnMouseCaptureLost() override {
        if (scrollbar_.dragging) {
            scrollbar_.dragging = false;
            Invalidate();
        }
    }

private:
    ThumbnailPeekFlyout* owner_ = nullptr;
    ui::InlineVerticalScrollbar scrollbar_;
};

// ============================================================================
// ThumbnailPeekFlyout Implementation
// ============================================================================

struct ThumbnailPeekFlyout::AsyncSnapshotWorker {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<HWND> pending_queue;
    bool stop = false;
    bool thread_started = false;
    EventBus* event_bus = nullptr;
    ThumbnailPeekFlyout* owner = nullptr;
};

ThumbnailPeekFlyout::ThumbnailPeekFlyout() = default;

ThumbnailPeekFlyout::~ThumbnailPeekFlyout() noexcept {
    Shutdown();
}

bool ThumbnailPeekFlyout::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;

    // Defer HWND, SwapChainSurface, CardsStripWidget, and LivePeekOverlayWindow creation
    // until ThumbnailPeekFlyout is first opened on hover!
    if (ctx_.eventBus) {
        dismiss_all_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent&) {
                if (is_open_) {
                    DismissImmediately();
                }
            });

        flyout_vis_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
            [this](const events::FlyoutVisibilityChangedEvent& ev) {
                if (ev.isVisible && is_open_) {
                    DismissImmediately();
                }
            });
    }

    core::SwapChainSurface::SetPreMinimizeCaptureCallback(
        [](HWND hwnd, void* user_data) {
            if (auto* self = static_cast<ThumbnailPeekFlyout*>(user_data)) {
                self->CapturePreMinimizeSnapshot(hwnd, /*force_refresh=*/true);
            }
        },
        this);

    return true;
}

bool ThumbnailPeekFlyout::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kThumbnailPeekWindowClass;
        params.window_name = L"LiteShell Thumbnail Peek";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        params.ex_style =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        params.bounds = RectI{0, 0, 220, 168};

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 220, 168, GetDpi())) {
            Destroy();
            return false;
        }

        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);
        widget_host_.SetDpi(GetDpi());
        widget_host_.SetInvalidateCallback([this](const RectF&) {
            if (is_open_ && surface_.IsValid()) {
                PaintFlyoutFrame();
            }
        });

        if (!strip_widget_) {
            strip_widget_ = std::make_shared<CardsStripWidget>(this);
        }
        widget_host_.SetRootWidget(strip_widget_);
        ApplyThemeAndMaterial();
    }

    return true;
}

bool ThumbnailPeekFlyout::EnsureOverlayWindow() {
    if (peek_overlay_window_ && peek_overlay_window_->IsValid()) {
        return true;
    }
    peek_overlay_window_ = std::make_unique<LivePeekOverlayWindow>();
    if (!peek_overlay_window_->Initialize(
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.themeManager)) {
        peek_overlay_window_.reset();
        return false;
    }
    return true;
}

void ThumbnailPeekFlyout::Shutdown() noexcept {
    core::SwapChainSurface::SetPreMinimizeCaptureCallback(nullptr, nullptr);
    hover_changed_cb_ = nullptr;
    visibility_changed_cb_ = nullptr;
    cursor_on_hot_switch_slot_cb_ = nullptr;
    if (snapshot_worker_) {
        {
            std::lock_guard<std::mutex> lock(snapshot_worker_->mutex);
            snapshot_worker_->stop = true;
            snapshot_worker_->pending_queue.clear();
            snapshot_worker_->owner = nullptr;
            snapshot_worker_->event_bus = nullptr;
        }
        snapshot_worker_->cv.notify_all();
        snapshot_worker_.reset();
    }
    DismissImmediately();
    dismiss_all_sub_.Reset();
    flyout_vis_sub_.Reset();

    if (peek_overlay_window_) {
        peek_overlay_window_->Shutdown();
        peek_overlay_window_.reset();
    }

    widget_host_.SetRootWidget(nullptr);
    strip_widget_.reset();
    snapshot_cache_.clear();
    icon_cache_.clear();
    surface_.Shutdown();
    Destroy();
    window_tracker_ = nullptr;
    ctx_ = {};
}

void ThumbnailPeekFlyout::ShowForGroup(
    const TaskbarAppGroup& group,
    const RectI& anchor_button_screen_rect,
    HMONITOR monitor,
    bool stick_open) {
    if (!stick_open && !group.ShouldShowHoverPreview()) {
        DismissImmediately();
        return;
    }

    TaskbarAppGroup effective_group = group;
    std::vector<TrackedWindowInstance> live_instances;
    live_instances.reserve(group.instances.size());
    for (const auto& inst : group.instances) {
        if (inst.hwnd != nullptr && ::IsWindow(inst.hwnd)) {
            live_instances.push_back(inst);
        }
    }
    effective_group.instances = std::move(live_instances);

    if (!effective_group.IsRunning() || !EnsureWindowAndSurface()) {
        DismissImmediately();
        return;
    }

    if (grace_dismiss_armed_) {
        ::KillTimer(GetHwnd(), kTimerIdGraceDismiss);
        grace_dismiss_armed_ = false;
    }

    StopLiveWindowPeek();

    const HMONITOR prev_monitor = anchor_monitor_;
    const HMONITOR resolved_monitor =
        (monitor != nullptr)
            ? monitor
            : ::MonitorFromPoint(
                  POINT{anchor_button_screen_rect.left, anchor_button_screen_rect.top},
                  MONITOR_DEFAULTTOPRIMARY);

    current_group_key_ = effective_group.group_key;
    current_group_ = std::move(effective_group);
    anchor_button_rect_ = anchor_button_screen_rect;
    anchor_monitor_ = resolved_monitor;
    stick_open_ = stick_open;

    hovered_card_index_.reset();
    hovered_close_button_ = false;
    hovered_thumb_btn_index_.reset();
    pressed_card_index_.reset();
    pressed_close_button_ = false;
    pressed_thumb_btn_index_.reset();

    RebuildCardsAndThumbnails();

    const bool was_open_before = is_open_;
    is_open_ = true;
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST);
    SyncDwmThumbnailProperties();
    PaintFlyoutFrame();

    outside_watch_mouse_was_down_ =
        os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
    ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, kOutsideWatchIntervalMs, nullptr);
    if ((!was_open_before || prev_monitor != anchor_monitor_) && visibility_changed_cb_) {
        visibility_changed_cb_(true);
    }
}

bool ThumbnailPeekFlyout::IsScreenPointInConnectedRegion(
    const RectI& flyout_bounds,
    const RectI& anchor_button_rect,
    PointI screen_pt) noexcept {
    if (flyout_bounds.IsEmpty()) {
        return false;
    }

    // 1. Inside the thumbnail preview flyout window itself
    if (flyout_bounds.Contains(screen_pt)) {
        return true;
    }

    // 2. Inside the triggering taskbar app button
    if (!anchor_button_rect.IsEmpty()) {
        if (anchor_button_rect.Contains(screen_pt)) {
            return true;
        }

        // 3. Inside the narrow transition bridge ONLY on the side facing the anchor button
        // (strictly spanning the vertical seam between flyout bottom and taskbar button top,
        // never extending above the flyout or past the outer horizontal span).
        if (flyout_bounds.bottom <= anchor_button_rect.top + 2) {
            const int32_t bridge_left = (std::min)(flyout_bounds.left, anchor_button_rect.left);
            const int32_t bridge_right = (std::max)(flyout_bounds.right, anchor_button_rect.right);
            const int32_t bridge_top = flyout_bounds.bottom - 2;
            const int32_t bridge_bottom = anchor_button_rect.top + 2;
            if (bridge_right > bridge_left && bridge_bottom > bridge_top) {
                const RectI bridge_rect{bridge_left, bridge_top, bridge_right, bridge_bottom};
                if (bridge_rect.Contains(screen_pt)) {
                    return true;
                }
            }
        }
    }

    return false;
}

bool ThumbnailPeekFlyout::IsCursorOnHotSwitchableTaskbarSlot(PointI screen_pt) const noexcept {
    if (!cursor_on_hot_switch_slot_cb_) {
        return false;
    }
    return cursor_on_hot_switch_slot_cb_(screen_pt);
}

void ThumbnailPeekFlyout::ClearCardHoverAndStopLivePeek(bool repaint_if_open) noexcept {
    last_card_mouse_pos_dip_ = PointF{-10000.0f, -10000.0f};
    CancelPendingLiveWindowPeek();
    StopLiveWindowPeek();

    const bool sb_was_hovered = strip_widget_ ? strip_widget_->ClearScrollbarHover() : false;
    const bool had_card_hover =
        sb_was_hovered ||
        hovered_card_index_.has_value() ||
        hovered_close_button_ ||
        hovered_thumb_btn_index_.has_value();

    hovered_card_index_.reset();
    hovered_close_button_ = false;
    hovered_thumb_btn_index_.reset();
    pressed_card_index_.reset();
    pressed_close_button_ = false;
    pressed_thumb_btn_index_.reset();

    if (is_mouse_inside_) {
        is_mouse_inside_ = false;
        if (hover_changed_cb_) {
            hover_changed_cb_(false);
        }
    }

    if (repaint_if_open && had_card_hover && is_open_ && IsValid()) {
        if (strip_widget_) {
            strip_widget_->Invalidate();
        }
        PaintFlyoutFrame();
    }
}

void ThumbnailPeekFlyout::ReconcileHoverWithCursorScreenPoint(PointI screen_pt) {
    if (!is_open_ || !IsValid()) {
        return;
    }
    // Never dismiss while actively dragging the list-mode scrollbar with mouse capture.
    if (::GetCapture() == GetHwnd()) {
        return;
    }

    const RectI flyout_bounds = GetWindowBounds();
    if (!flyout_bounds.IsEmpty() && flyout_bounds.Contains(screen_pt)) {
        return;
    }

    // Cursor is strictly outside the thumbnail preview window:
    // full-screen Live Window Peek and card hover visuals must retract immediately,
    // regardless of stick_open_ or whether WM_MOUSELEAVE was delivered.
    if (is_mouse_inside_ ||
        active_peek_hwnd_ != nullptr ||
        live_peek_pending_ ||
        hovered_card_index_.has_value() ||
        hovered_close_button_ ||
        hovered_thumb_btn_index_.has_value()) {
        ClearCardHoverAndStopLivePeek(true);
    }

    if (stick_open_) {
        return;
    }

    if (IsScreenPointInConnectedRegion(flyout_bounds, anchor_button_rect_, screen_pt)) {
        // Inside the anchor button or the narrow facing transition bridge between button and
        // flyout: keep the preview strip alive regardless of traversal speed (matching
        // PopupMenuWindow submenu bridge semantics).
        if (grace_dismiss_armed_) {
            ::KillTimer(GetHwnd(), kTimerIdGraceDismiss);
            grace_dismiss_armed_ = false;
        }
        return;
    }

    // Preserve smooth taskbar button-to-button hot switching (120ms) while gliding onto
    // another preview-eligible running app button.
    if (IsCursorOnHotSwitchableTaskbarSlot(screen_pt)) {
        return;
    }

    // Cursor left the flyout, its anchor button, and the facing transition bridge:
    // dismiss immediately with zero grace lag (matching PopupMenuWindow submenu interaction).
    DismissImmediately();
}

void ThumbnailPeekFlyout::RequestGraceDismiss() {
    if (!is_open_ || stick_open_ || is_mouse_inside_) {
        return;
    }
    if (IsValid()) {
        POINT pt{};
        if (::GetCursorPos(&pt)) {
            const PointI screen_pt{pt.x, pt.y};
            if (IsScreenPointInConnectedRegion(GetWindowBounds(), anchor_button_rect_, screen_pt)) {
                if (grace_dismiss_armed_) {
                    ::KillTimer(GetHwnd(), kTimerIdGraceDismiss);
                    grace_dismiss_armed_ = false;
                }
                return;
            }
            if (!IsCursorOnHotSwitchableTaskbarSlot(screen_pt)) {
                DismissImmediately();
                return;
            }
        }
    }
    if (!grace_dismiss_armed_) {
        ::SetTimer(GetHwnd(), kTimerIdGraceDismiss, kGraceDismissDelayMs, nullptr);
        grace_dismiss_armed_ = true;
    }
}

void ThumbnailPeekFlyout::DismissImmediately() noexcept {
    const bool was_open = is_open_;
    const bool was_hovered = is_mouse_inside_;

    if (grace_dismiss_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdGraceDismiss);
        grace_dismiss_armed_ = false;
    }
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
    }

    StopLiveWindowPeek();
    UnregisterAllDwmThumbnails();
    cards_.clear();
    current_group_key_.clear();
    list_scroll_offset_dip_ = 0.0f;
    list_max_scroll_dip_ = 0.0f;
    if (strip_widget_) {
        strip_widget_->ResetScrollbar();
    }

    is_open_ = false;
    is_mouse_inside_ = false;
    stick_open_ = false;
    outside_watch_mouse_was_down_ = false;
    hovered_card_index_.reset();
    hovered_close_button_ = false;
    hovered_thumb_btn_index_.reset();
    pressed_card_index_.reset();
    pressed_close_button_ = false;
    pressed_thumb_btn_index_.reset();

    if (IsValid() && IsVisible()) {
        Hide();
    }

    for (auto it = snapshot_cache_.begin(); it != snapshot_cache_.end();) {
        if (!::IsWindow(it->first)) {
            it = snapshot_cache_.erase(it);
        } else {
            it->second.gpu_bitmap.Reset();
            ++it;
        }
    }

    if (was_open) {
        icon_cache_.clear();
        surface_.SuspendSurfaceResources();
    }

    if ((was_open || was_hovered) && hover_changed_cb_) {
        hover_changed_cb_(false);
    }
    if (was_open && visibility_changed_cb_) {
        visibility_changed_cb_(false);
    }
}

// ============================================================================
// Pre-Minimize Last-Frame Snapshot Cache
// ============================================================================

std::optional<ThumbnailPeekFlyout::CachedWindowSnapshot>
ThumbnailPeekFlyout::CaptureExternalWindowSnapshotRaw(
    HWND target_hwnd,
    uint32_t probe_timeout_ms) noexcept {
    constexpr int32_t kMaxSnapWidth = 480;
    constexpr int32_t kMaxSnapHeight = 270;

    if (!target_hwnd || !::IsWindow(target_hwnd) || ::IsIconic(target_hwnd) ||
        !::IsWindowVisible(target_hwnd) || os::ShellHooks::IsWindowCloaked(target_hwnd) ||
        ::IsHungAppWindow(target_hwnd)) {
        return std::nullopt;
    }

    RECT rc{};
    if (!::GetWindowRect(target_hwnd, &rc)) {
        return std::nullopt;
    }
    const int32_t cap_src_w = rc.right - rc.left;
    const int32_t cap_src_h = rc.bottom - rc.top;
    if (cap_src_w <= 16 || cap_src_h <= 16) {
        return std::nullopt;
    }

    // Probe message queue liveness off the UI thread before PrintWindow.
    // Even if target stalls after WM_NULL, only this detached worker blocks.
    DWORD_PTR probe_res = 0;
    if (::SendMessageTimeoutW(
            target_hwnd,
            WM_NULL,
            0,
            0,
            SMTO_ABORTIFHUNG | SMTO_NORMAL,
            probe_timeout_ms,
            &probe_res) == 0) {
        return std::nullopt;
    }

    // Re-check visibility/iconic/cloaked state AFTER SendMessageTimeoutW so we never capture
    // a newly hidden/minimized DirectComposition window as a solid-black frame.
    if (!::IsWindow(target_hwnd) || ::IsIconic(target_hwnd) ||
        !::IsWindowVisible(target_hwnd) || os::ShellHooks::IsWindowCloaked(target_hwnd)) {
        return std::nullopt;
    }

    const float scale_x = static_cast<float>(kMaxSnapWidth) / static_cast<float>(cap_src_w);
    const float scale_y = static_cast<float>(kMaxSnapHeight) / static_cast<float>(cap_src_h);
    const float scale = (std::min)(1.0f, (std::min)(scale_x, scale_y));
    const int32_t dst_w = (std::max)(16, static_cast<int32_t>(std::lround(cap_src_w * scale)));
    const int32_t dst_h = (std::max)(16, static_cast<int32_t>(std::lround(cap_src_h * scale)));

    HDC screen_dc = ::GetDC(nullptr);
    if (!screen_dc) {
        return std::nullopt;
    }

    HDC full_dc = ::CreateCompatibleDC(screen_dc);
    HBITMAP full_bmp = full_dc ? ::CreateCompatibleBitmap(screen_dc, cap_src_w, cap_src_h) : nullptr;
    if (!full_dc || !full_bmp) {
        if (full_bmp) {
            ::DeleteObject(full_bmp);
        }
        if (full_dc) {
            ::DeleteDC(full_dc);
        }
        ::ReleaseDC(nullptr, screen_dc);
        return std::nullopt;
    }
    HGDIOBJ old_full = ::SelectObject(full_dc, full_bmp);

    BOOL captured = ::PrintWindow(target_hwnd, full_dc, PW_RENDERFULLCONTENT);
    if (!captured) {
        HDC win_dc = ::GetWindowDC(target_hwnd);
        if (win_dc) {
            captured = ::BitBlt(full_dc, 0, 0, cap_src_w, cap_src_h, win_dc, 0, 0, SRCCOPY);
            ::ReleaseDC(target_hwnd, win_dc);
        }
    }

    // Discard if the window was hidden, minimized, or cloaked mid-capture.
    if (captured &&
        (!::IsWindow(target_hwnd) || ::IsIconic(target_hwnd) ||
         !::IsWindowVisible(target_hwnd) || os::ShellHooks::IsWindowCloaked(target_hwnd))) {
        captured = FALSE;
    }

    std::optional<CachedWindowSnapshot> result_snap;
    if (captured) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = dst_w;
        bmi.bmiHeader.biHeight = -dst_h; // top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* dib_bits = nullptr;
        HDC scaled_dc = ::CreateCompatibleDC(screen_dc);
        HBITMAP scaled_bmp = ::CreateDIBSection(
            screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
        if (scaled_bmp != nullptr && dib_bits != nullptr) {
            HGDIOBJ old_scaled = ::SelectObject(scaled_dc, scaled_bmp);
            ::SetStretchBltMode(scaled_dc, HALFTONE);
            ::StretchBlt(
                scaled_dc, 0, 0, dst_w, dst_h, full_dc, 0, 0, cap_src_w, cap_src_h, SRCCOPY);
            ::GdiFlush();

            // Reject completely black or uniform single-color unrendered captures (e.g. detached
            // DirectComposition swapchain / Chromium GPU surface before first present yielding
            // solid #202020 or #FFFFFF / WM_ERASEBKGND BLACKNESS), insetting a few pixels so a
            // 1px DWM border cannot pass while preserving sparse dark apps with real UI chrome.
            const uint8_t* raw_px = static_cast<const uint8_t*>(dib_bits);
            const int32_t inset_x = (std::min)(4, (std::max)(1, dst_w / 16));
            const int32_t inset_y = (std::min)(4, (std::max)(1, dst_h / 16));
            const int32_t end_x = (std::max)(inset_x + 1, dst_w - inset_x);
            const int32_t end_y = (std::max)(inset_y + 1, dst_h - inset_y);
            const int32_t step_y = (std::max)(1, (end_y - inset_y) / 24);
            const int32_t step_x = (std::max)(1, (end_x - inset_x) / 24);
            int32_t non_black_samples = 0;
            constexpr int32_t kMinNonBlackSamples = 2;
            uint8_t min_b = 255, max_b = 0;
            uint8_t min_g = 255, max_g = 0;
            uint8_t min_r = 255, max_r = 0;
            for (int32_t y = inset_y; y < end_y; y += step_y) {
                const uint8_t* row = raw_px + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 4u;
                for (int32_t x = inset_x; x < end_x; x += step_x) {
                    const uint8_t* p = row + static_cast<size_t>(x) * 4u;
                    if (p[0] > 3 || p[1] > 3 || p[2] > 3) {
                        ++non_black_samples;
                    }
                    if (p[0] < min_b) min_b = p[0];
                    if (p[0] > max_b) max_b = p[0];
                    if (p[1] < min_g) min_g = p[1];
                    if (p[1] > max_g) max_g = p[1];
                    if (p[2] < min_r) min_r = p[2];
                    if (p[2] > max_r) max_r = p[2];
                }
            }
            const bool has_non_black_pixel = (non_black_samples >= kMinNonBlackSamples);
            const bool has_non_uniform_content =
                (max_b >= min_b && (max_b - min_b) > 4) ||
                (max_g >= min_g && (max_g - min_g) > 4) ||
                (max_r >= min_r && (max_r - min_r) > 4);

            if (has_non_black_pixel && has_non_uniform_content) {
                const size_t byte_count =
                    static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u;
                CachedWindowSnapshot snap{};
                snap.width = static_cast<uint32_t>(dst_w);
                snap.height = static_cast<uint32_t>(dst_h);
                snap.normal_screen_rect = os::Win32Window::FromWin32Rect(rc);
                snap.captured_tick_ms = ::GetTickCount64();
                snap.pixels_pbgra.resize(byte_count);
                std::memcpy(snap.pixels_pbgra.data(), dib_bits, byte_count);

                uint8_t* px = snap.pixels_pbgra.data();
                for (size_t i = 0; i < byte_count; i += 4) {
                    px[i + 3] = 255;
                }
                result_snap = std::move(snap);
            }

            ::SelectObject(scaled_dc, old_scaled);
            ::DeleteObject(scaled_bmp);
        }
        ::DeleteDC(scaled_dc);
    }

    ::SelectObject(full_dc, old_full);
    ::DeleteObject(full_bmp);
    ::DeleteDC(full_dc);
    ::ReleaseDC(nullptr, screen_dc);
    return result_snap;
}

void ThumbnailPeekFlyout::CaptureSnapshotsBeforeHideSync(
    const std::vector<HWND>& hwnds,
    uint32_t max_budget_ms) {
    if (hwnds.empty() || !ctx_.eventBus) {
        return;
    }

    constexpr size_t kMaxExternalBatch = 6;
    std::vector<HWND> external_targets;
    external_targets.reserve((std::min)(hwnds.size(), kMaxExternalBatch));

    bool saw_first_visible = false;
    for (HWND h : hwnds) {
        if (!h || !::IsWindow(h) || ::IsIconic(h) ||
            !::IsWindowVisible(h) || os::ShellHooks::IsWindowCloaked(h) ||
            ::IsHungAppWindow(h)) {
            continue;
        }
        const bool is_mru_first = !saw_first_visible;
        saw_first_visible = true;

        // In-process DirectComposition windows capture synchronously in ~1ms via SwapChainSurface.
        if (core::SwapChainSurface::FindByHwnd(h) != nullptr) {
            CapturePreMinimizeSnapshot(h, /*force_refresh=*/true);
            continue;
        }

        // Capture external windows that have no snapshot yet, plus refresh the MRU foreground
        // window if its cached snapshot is older than 10 seconds.
        const bool need_capture = !HasCachedSnapshot(h) ||
                                  (is_mru_first && IsSnapshotMissingOrStale(h, 10000ULL));
        if (need_capture && external_targets.size() < kMaxExternalBatch) {
            external_targets.push_back(h);
        }
    }

    if (external_targets.empty()) {
        return;
    }

    struct BatchState {
        std::mutex mutex;
        std::condition_variable cv;
        size_t remaining = 0;
        std::vector<std::pair<HWND, CachedWindowSnapshot>> results;
    };

    auto batch = std::make_shared<BatchState>();
    batch->remaining = external_targets.size();
    batch->results.reserve(external_targets.size());

    for (HWND target_hwnd : external_targets) {
        std::thread([batch, target_hwnd]() {
            auto snap = CaptureExternalWindowSnapshotRaw(target_hwnd, 25u);
            {
                std::lock_guard<std::mutex> lock(batch->mutex);
                if (snap.has_value()) {
                    batch->results.emplace_back(target_hwnd, std::move(*snap));
                }
                if (batch->remaining > 0) {
                    --batch->remaining;
                }
            }
            batch->cv.notify_one();
        }).detach();
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds((std::max)(15u, max_budget_ms));
    std::vector<std::pair<HWND, CachedWindowSnapshot>> completed;
    {
        std::unique_lock<std::mutex> lock(batch->mutex);
        (void)batch->cv.wait_until(lock, deadline, [&batch]() {
            return batch->remaining == 0;
        });
        completed.swap(batch->results);
    }

    for (auto& [hwnd, snap] : completed) {
        ApplyCapturedSnapshotOnMainThread(hwnd, std::move(snap));
    }
}

void ThumbnailPeekFlyout::CapturePreMinimizeSnapshot(HWND hwnd, bool force_refresh) {
    if (!ctx_.eventBus || !hwnd || !::IsWindow(hwnd) || ::IsIconic(hwnd) ||
        !::IsWindowVisible(hwnd) || os::ShellHooks::IsWindowCloaked(hwnd) ||
        ::IsHungAppWindow(hwnd)) {
        return;
    }

    RECT win_rc{};
    if (!::GetWindowRect(hwnd, &win_rc)) {
        return;
    }
    const int32_t src_w = win_rc.right - win_rc.left;
    const int32_t src_h = win_rc.bottom - win_rc.top;
    if (src_w <= 16 || src_h <= 16) {
        return;
    }

    const RectI current_bounds = os::Win32Window::FromWin32Rect(win_rc);
    const uint64_t now_ms = ::GetTickCount64();
    if (!force_refresh) {
        if (auto existing_it = snapshot_cache_.find(hwnd); existing_it != snapshot_cache_.end()) {
            if ((now_ms - existing_it->second.captured_tick_ms) < 400 &&
                existing_it->second.normal_screen_rect == current_bounds) {
                return;
            }
        }
    }

    // Fast-path for in-process DirectComposition windows (e.g. FileExplorerWindow, SettingsDialogWindow):
    // Capture synchronously on the UI thread directly from SwapChainSurface right before Present(),
    // compositing premultiplied translucent glass over a clean opaque theme backdrop.
    // This completely avoids two Win32/DWM failure modes:
    //   1. PrintWindow(PW_RENDERFULLCONTENT) flattens premultiplied DComp surfaces over solid black,
    //      turning Light-mode frosted glass into muddy grey.
    //   2. Async worker SendMessageTimeoutW(WM_NULL) races against synchronous same-thread
    //      SWP_HIDEWINDOW (workspace switch) / SW_MINIMIZE (SuspendSurfaceResources).
    if (core::SwapChainSurface* local_surface = core::SwapChainSurface::FindByHwnd(hwnd)) {
        constexpr int32_t kMaxLocalSnapWidth = 480;
        constexpr int32_t kMaxLocalSnapHeight = 270;
        const bool is_dark =
            ctx_.themeManager ? ctx_.themeManager->GetResolvedTheme().is_dark_mode : true;
        const ColorRgba composite_backdrop = is_dark
            ? ColorRgba{0.110f, 0.114f, 0.133f, 1.0f}  // #1C1D22
            : ColorRgba{0.957f, 0.965f, 0.980f, 1.0f}; // #F4F6FA

        CachedWindowSnapshot snap{};
        if (local_surface->CaptureDownsampledPbgra(
                kMaxLocalSnapWidth,
                kMaxLocalSnapHeight,
                composite_backdrop,
                snap.pixels_pbgra,
                snap.width,
                snap.height)) {
            snap.normal_screen_rect = current_bounds;
            snap.captured_tick_ms = now_ms;
            ApplyCapturedSnapshotOnMainThread(hwnd, std::move(snap));
        }
        return;
    }

    if (!snapshot_worker_) {
        snapshot_worker_ = std::make_shared<AsyncSnapshotWorker>();
    }

    bool should_start_thread = false;
    {
        std::lock_guard<std::mutex> lock(snapshot_worker_->mutex);
        if (snapshot_worker_->stop) {
            return;
        }
        snapshot_worker_->owner = this;
        snapshot_worker_->event_bus = ctx_.eventBus;
        auto& q = snapshot_worker_->pending_queue;
        q.erase(std::remove(q.begin(), q.end(), hwnd), q.end());
        constexpr size_t kMaxPendingSnapshots = 24;
        if (q.size() >= kMaxPendingSnapshots) {
            q.pop_front();
        }
        q.push_back(hwnd);
        if (!snapshot_worker_->thread_started) {
            snapshot_worker_->thread_started = true;
            should_start_thread = true;
        }
    }

    if (should_start_thread) {
        std::shared_ptr<AsyncSnapshotWorker> state = snapshot_worker_;
        std::thread([state]() {
            for (;;) {
                HWND target_hwnd = nullptr;
                {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->cv.wait(lock, [&state]() {
                        return state->stop || !state->pending_queue.empty();
                    });
                    if (state->stop) {
                        return;
                    }
                    target_hwnd = state->pending_queue.front();
                    state->pending_queue.pop_front();
                }

                std::optional<CachedWindowSnapshot> result_snap =
                    CaptureExternalWindowSnapshotRaw(target_hwnd, 25u);

                if (result_snap.has_value()) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->stop || state->event_bus == nullptr || state->owner == nullptr) {
                        return;
                    }
                    state->event_bus->PostCallbackToMainThread(
                        [state, target_hwnd, snap = std::move(*result_snap)]() mutable {
                            ThumbnailPeekFlyout* owner = nullptr;
                            {
                                std::lock_guard<std::mutex> cb_lock(state->mutex);
                                if (state->stop || state->owner == nullptr) {
                                    return;
                                }
                                owner = state->owner;
                            }
                            owner->ApplyCapturedSnapshotOnMainThread(target_hwnd, std::move(snap));
                        });
                }
            }
        }).detach();
    }

    snapshot_worker_->cv.notify_one();
}

void ThumbnailPeekFlyout::ApplyCapturedSnapshotOnMainThread(
    HWND hwnd,
    CachedWindowSnapshot&& snap) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return;
    }

    constexpr size_t kMaxPreMinimizeSnapshots = 32;

    // Defer GPU ID2D1Bitmap1 upload until ThumbnailPeekFlyout is actually opened!
    if (is_open_ && ctx_.renderEngine && !snap.pixels_pbgra.empty()) {
        auto gpu_res = ctx_.renderEngine->CreateBitmapFromMemory(
            snap.width,
            snap.height,
            snap.width * 4u,
            snap.pixels_pbgra.data());
        if (gpu_res.IsOk()) {
            snap.gpu_bitmap = std::move(gpu_res.Value());
        }
    }

    for (auto it = snapshot_cache_.begin(); it != snapshot_cache_.end();) {
        if (!::IsWindow(it->first)) {
            it = snapshot_cache_.erase(it);
        } else {
            ++it;
        }
    }

    if (snapshot_cache_.find(hwnd) == snapshot_cache_.end() &&
        snapshot_cache_.size() >= kMaxPreMinimizeSnapshots) {
        auto oldest_it = snapshot_cache_.begin();
        for (auto it = snapshot_cache_.begin(); it != snapshot_cache_.end(); ++it) {
            if (it->second.captured_tick_ms < oldest_it->second.captured_tick_ms) {
                oldest_it = it;
            }
        }
        snapshot_cache_.erase(oldest_it);
    }
    snapshot_cache_[hwnd] = std::move(snap);

    if (is_open_ && surface_.IsValid() && !surface_.IsDrawing()) {
        for (const auto& card : cards_) {
            if (card.instance.hwnd == hwnd && !card.dwm_thumb_valid) {
                widget_host_.InvalidateAll();
                PaintFlyoutFrame();
                break;
            }
        }
    }
}

void ThumbnailPeekFlyout::RemoveCachedSnapshot(HWND hwnd) noexcept {
    snapshot_cache_.erase(hwnd);
}

void ThumbnailPeekFlyout::TrimSnapshots() noexcept {
    if (!is_open_) {
        // Release all GPU snapshot textures and dead window entries so idle VRAM stays zero,
        // while retaining compact CPU pre-minimize bitmaps for live windows across flyout closes.
        for (auto it = snapshot_cache_.begin(); it != snapshot_cache_.end();) {
            if (!::IsWindow(it->first)) {
                it = snapshot_cache_.erase(it);
            } else {
                it->second.gpu_bitmap.Reset();
                ++it;
            }
        }
        icon_cache_.clear();
        if (peek_overlay_window_) {
            peek_overlay_window_->StopPeek();
        }
        surface_.SuspendSurfaceResources();
    } else {
        for (auto it = snapshot_cache_.begin(); it != snapshot_cache_.end();) {
            if (!::IsWindow(it->first)) {
                it = snapshot_cache_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

bool ThumbnailPeekFlyout::IsDwmPlaceholderSize(
    HWND src_hwnd,
    SIZE src_size,
    HMONITOR fallback_mon,
    int32_t tolerance_px) noexcept {
    // When DWM has evicted/hibernated a minimized window's surface (or a hidden window has not
    // provided an iconic bitmap yet), DwmQueryThumbnailSourceSize reports a synthetic grey-gradient
    // iconic placeholder scaled by DPI:
    //   - 200x110 DIP on older Win10/11 builds (e.g. 250x138 @ 125% DPI)
    //   - 200x130 DIP on Win11 26H2+ (e.g. 400x260 @ 200% DPI)
    HMONITOR mon = (src_hwnd != nullptr)
        ? ::MonitorFromWindow(src_hwnd, MONITOR_DEFAULTTONEAREST)
        : nullptr;
    if (mon == nullptr) {
        mon = fallback_mon;
    }

    const uint32_t candidate_dpis[4] = {
        (src_hwnd != nullptr) ? os::Win32Window::GetDpiForWindowSafe(src_hwnd) : 96u,
        (mon != nullptr) ? os::Win32Window::GetDpiForMonitorSafe(mon) : 96u,
        ::GetDpiForSystem(),
        96u
    };

    static constexpr double kKnownPlaceholderDips[][2] = {
        {200.0, 110.0},
        {200.0, 130.0},
    };

    for (uint32_t dpi : candidate_dpis) {
        if (dpi < 96u) {
            dpi = 96u;
        }
        for (const auto& ph_dip : kKnownPlaceholderDips) {
            const int32_t ph_w =
                static_cast<int32_t>(std::lround(ph_dip[0] * static_cast<double>(dpi) / 96.0));
            const int32_t ph_h =
                static_cast<int32_t>(std::lround(ph_dip[1] * static_cast<double>(dpi) / 96.0));
            if (std::abs(static_cast<int32_t>(src_size.cx) - ph_w) <= tolerance_px &&
                std::abs(static_cast<int32_t>(src_size.cy) - ph_h) <= tolerance_px) {
                return true;
            }
        }
    }
    return false;
}

bool ThumbnailPeekFlyout::IsDwmThumbnailSourceUsable(
    HWND src_hwnd,
    SIZE src_size,
    bool is_iconic,
    bool has_iconic_bmp,
    HMONITOR fallback_mon) noexcept {
    if (src_size.cx <= 32 || src_size.cy <= 16) {
        return false;
    }
    if (!is_iconic || has_iconic_bmp) {
        return true;
    }

    const int32_t min_iconic_bar_h = (std::max)(48, ::GetSystemMetrics(SM_CYMINIMIZED) + 16);
    if (src_size.cy <= min_iconic_bar_h) {
        return false;
    }

    if (!IsDwmPlaceholderSize(src_hwnd, src_size, fallback_mon)) {
        return true;
    }

    // Safety guard: if the window's genuine normal bounds are themselves ~200x110 DIP, allow it.
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (src_hwnd != nullptr && ::GetWindowPlacement(src_hwnd, &wp)) {
        if ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0 || wp.showCmd == SW_SHOWMAXIMIZED) {
            return false;
        }
        const int32_t normal_w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
        const int32_t normal_h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
        if (normal_w > 0 && normal_h > 0 &&
            std::abs(normal_w - static_cast<int32_t>(src_size.cx)) <= 24 &&
            std::abs(normal_h - static_cast<int32_t>(src_size.cy)) <= 24) {
            return true;
        }
    }

    return false;
}

HWND ThumbnailPeekFlyout::ResolveThumbnailProxyHwnd(
    const TrackedWindowInstance& inst) noexcept {
    if (inst.thumbnail_proxy_hwnd == nullptr ||
        inst.thumbnail_proxy_hwnd == inst.hwnd ||
        !::IsWindow(inst.thumbnail_proxy_hwnd)) {
        return nullptr;
    }
    if ((inst.thumbnail_tab_properties &
         os::TaskbarListProtocol::kStpfUseAppThumbnailAlways) != 0) {
        return nullptr;
    }
    if ((inst.thumbnail_tab_properties &
         os::TaskbarListProtocol::kStpfUseAppThumbnailWhenActive) != 0 &&
        inst.is_active &&
        !inst.is_minimized &&
        (inst.hwnd == nullptr || ::IsIconic(inst.hwnd) == FALSE)) {
        return nullptr;
    }
    return inst.thumbnail_proxy_hwnd;
}

void ThumbnailPeekFlyout::OnWindowTitleUpdated(HWND hwnd, std::wstring_view new_title) {
    if (!is_open_ || !IsValid() || hwnd == nullptr || new_title.empty()) {
        return;
    }
    bool matched = false;
    for (auto& card : cards_) {
        if (card.instance.hwnd == hwnd && card.instance.title != new_title) {
            card.instance.title.assign(new_title);
            matched = true;
        }
    }
    for (auto& inst : current_group_.instances) {
        if (inst.hwnd == hwnd) {
            inst.title.assign(new_title);
        }
    }
    if (matched) {
        widget_host_.InvalidateAll();
        PaintFlyoutFrame();
    }
}

void ThumbnailPeekFlyout::OnTrackedWindowsChanged() {
    if (!is_open_ || !IsValid() || !window_tracker_) {
        return;
    }

    bool removed_any = false;
    bool state_changed = false;
    bool thumb_layout_changed = false;
    bool clip_only_changed = false;

    for (auto it = cards_.begin(); it != cards_.end();) {
        const HWND hwnd = it->instance.hwnd;
        const TrackedWindowInstance* tracked =
            (hwnd != nullptr && ::IsWindow(hwnd)) ? window_tracker_->FindWindow(hwnd) : nullptr;
        if (!tracked) {
            if (active_peek_hwnd_ == hwnd) {
                StopLiveWindowPeek();
            }
            if (it->dwm_thumbnail != nullptr) {
                ::DwmUnregisterThumbnail(it->dwm_thumbnail);
                it->dwm_thumbnail = nullptr;
            }
            it = cards_.erase(it);
            removed_any = true;
        } else {
            const bool active_changed = (it->instance.is_active != tracked->is_active);
            if (active_changed ||
                it->instance.is_minimized != tracked->is_minimized ||
                it->instance.aumid != tracked->aumid ||
                it->instance.title != tracked->title ||
                it->instance.thumbnail_tooltip != tracked->thumbnail_tooltip ||
                it->instance.runtime_icon_changed != tracked->runtime_icon_changed ||
                it->instance.runtime_icon_bitmap.pixel_hash !=
                    tracked->runtime_icon_bitmap.pixel_hash) {
                it->instance.is_active = tracked->is_active;
                it->instance.is_minimized = tracked->is_minimized;
                it->instance.aumid = tracked->aumid;
                it->instance.title = tracked->title;
                it->instance.thumbnail_tooltip = tracked->thumbnail_tooltip;
                it->instance.runtime_icon_changed = tracked->runtime_icon_changed;
                it->instance.runtime_icon_bitmap = tracked->runtime_icon_bitmap;
                state_changed = true;
                if (active_changed &&
                    (tracked->thumbnail_tab_properties &
                     os::TaskbarListProtocol::kStpfUseAppThumbnailWhenActive) != 0) {
                    thumb_layout_changed = true;
                }
            }
            auto rects_differ = [](const std::optional<RectI>& a,
                                   const std::optional<RectI>& b) noexcept {
                if (a.has_value() != b.has_value()) {
                    return true;
                }
                if (!a.has_value()) {
                    return false;
                }
                return a->left != b->left || a->top != b->top ||
                       a->right != b->right || a->bottom != b->bottom;
            };
            if (rects_differ(it->instance.thumbnail_clip, tracked->thumbnail_clip)) {
                it->instance.thumbnail_clip = tracked->thumbnail_clip;
                clip_only_changed = true;
            }
            if (rects_differ(it->instance.thumbnail_proxy_clip, tracked->thumbnail_proxy_clip)) {
                it->instance.thumbnail_proxy_clip = tracked->thumbnail_proxy_clip;
                clip_only_changed = true;
            }
            if (it->instance.thumbnail_proxy_hwnd != tracked->thumbnail_proxy_hwnd ||
                it->instance.thumbnail_tab_properties != tracked->thumbnail_tab_properties) {
                it->instance.thumbnail_proxy_hwnd = tracked->thumbnail_proxy_hwnd;
                it->instance.thumbnail_tab_properties = tracked->thumbnail_tab_properties;
                thumb_layout_changed = true;
            }
            if (it->instance.thumb_bar_revision != tracked->thumb_bar_revision ||
                it->instance.thumb_bar_target_hwnd != tracked->thumb_bar_target_hwnd) {
                const size_t prev_count = it->instance.thumb_buttons.size();
                it->instance.thumb_buttons = tracked->thumb_buttons;
                it->instance.thumb_bar_revision = tracked->thumb_bar_revision;
                it->instance.thumb_bar_target_hwnd = tracked->thumb_bar_target_hwnd;
                if (prev_count != it->instance.thumb_buttons.size()) {
                    thumb_layout_changed = true;
                } else {
                    state_changed = true;
                }
            }
            ++it;
        }
    }

    if (removed_any || thumb_layout_changed) {
        current_group_.instances.clear();
        current_group_.instances.reserve(cards_.size());
        for (const auto& card : cards_) {
            current_group_.instances.push_back(card.instance);
        }
        if (cards_.empty()) {
            DismissImmediately();
            return;
        }
        hovered_card_index_.reset();
        hovered_close_button_ = false;
        hovered_thumb_btn_index_.reset();
        pressed_card_index_.reset();
        pressed_close_button_ = false;
        pressed_thumb_btn_index_.reset();
        RebuildCardsAndThumbnails();
        PaintFlyoutFrame();
        POINT pt{};
        if (::GetCursorPos(&pt)) {
            ReconcileHoverWithCursorScreenPoint(PointI{pt.x, pt.y});
        }
    } else if (clip_only_changed) {
        current_group_.instances.clear();
        current_group_.instances.reserve(cards_.size());
        for (const auto& card : cards_) {
            current_group_.instances.push_back(card.instance);
        }
        RelayoutCardsAndSyncThumbnails();
    } else if (state_changed) {
        widget_host_.InvalidateAll();
        PaintFlyoutFrame();
    }
}

ID2D1Bitmap1* ThumbnailPeekFlyout::GetCachedSnapshotBitmap(HWND hwnd) {
    auto it = snapshot_cache_.find(hwnd);
    if (it == snapshot_cache_.end()) {
        return nullptr;
    }
    if (!it->second.gpu_bitmap && !it->second.pixels_pbgra.empty() && ctx_.renderEngine) {
        auto gpu_res = ctx_.renderEngine->CreateBitmapFromMemory(
            it->second.width,
            it->second.height,
            it->second.width * 4u,
            it->second.pixels_pbgra.data());
        if (gpu_res.IsOk()) {
            it->second.gpu_bitmap = std::move(gpu_res.Value());
        }
    }
    return it->second.gpu_bitmap.Get();
}

ID2D1Bitmap1* ThumbnailPeekFlyout::ResolveOrCaptureSnapshotBitmap(HWND hwnd) {
    if (ID2D1Bitmap1* existing = GetCachedSnapshotBitmap(hwnd)) {
        return existing;
    }

    if (hwnd && ::IsWindow(hwnd) && !::IsIconic(hwnd)) {
        CapturePreMinimizeSnapshot(hwnd);
        return GetCachedSnapshotBitmap(hwnd);
    }
    return nullptr;
}

ID2D1Bitmap1* ThumbnailPeekFlyout::ResolveDecodedIconBitmap(
    const os::DecodedIconBitmap& bmp) {
    if (!bmp.IsValid() || !ctx_.renderEngine) {
        return nullptr;
    }

    const uint64_t hash = bmp.pixel_hash;
    if (hash != 0) {
        auto it = icon_cache_.find(hash);
        if (it != icon_cache_.end() && it->second != nullptr) {
            return it->second.Get();
        }
    }

    auto bmp_res = ctx_.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(bmp.width),
        static_cast<uint32_t>(bmp.height),
        static_cast<uint32_t>(bmp.width) * 4u,
        bmp.premultiplied_bgra.data());
    if (!bmp_res.IsOk() || !bmp_res.Value()) {
        return nullptr;
    }

    ID2D1Bitmap1* raw_ptr = bmp_res.Value().Get();
    if (hash != 0) {
        if (icon_cache_.size() > 64) {
            icon_cache_.clear();
        }
        icon_cache_[hash] = std::move(bmp_res.Value());
    }
    return raw_ptr;
}

namespace {

[[nodiscard]] bool ShouldInvertMonochromeThumbBarIcon(
    const os::DecodedIconBitmap& bmp,
    bool is_dark_mode) noexcept {
    if (!bmp.IsValid()) {
        return false;
    }

    const uint8_t* px = bmp.premultiplied_bgra.data();
    const size_t byte_count = bmp.premultiplied_bgra.size();
    float total_w = 0.0f;
    float sum_chroma = 0.0f;
    float sum_luma = 0.0f;
    float colorful_w = 0.0f;
    float bright_w = 0.0f;
    float dark_w = 0.0f;

    for (size_t i = 0; i + 3 < byte_count; i += 4) {
        const uint8_t a = px[i + 3];
        if (a < 16u) {
            continue;
        }
        const float w = static_cast<float>(a) * (1.0f / 255.0f);
        const float inv_a = 1.0f / static_cast<float>(a);
        const float b = std::clamp(static_cast<float>(px[i + 0]) * inv_a, 0.0f, 1.0f);
        const float g = std::clamp(static_cast<float>(px[i + 1]) * inv_a, 0.0f, 1.0f);
        const float r = std::clamp(static_cast<float>(px[i + 2]) * inv_a, 0.0f, 1.0f);

        const float max_c = (std::max)({r, g, b});
        const float min_c = (std::min)({r, g, b});
        const float chroma = max_c - min_c;
        const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;

        total_w += w;
        sum_chroma += chroma * w;
        sum_luma += luma * w;
        if (chroma > 0.20f) {
            colorful_w += w;
        }
        if (luma >= 0.58f) {
            bright_w += w;
        }
        if (luma <= 0.42f) {
            dark_w += w;
        }
    }

    if (total_w <= 0.0f) {
        return false;
    }

    const float avg_chroma = sum_chroma / total_w;
    const float avg_luma = sum_luma / total_w;
    const float colorful_ratio = colorful_w / total_w;
    const float bright_ratio = bright_w / total_w;
    const float dark_ratio = dark_w / total_w;

    const bool is_achromatic = (avg_chroma <= 0.12f) && (colorful_ratio <= 0.08f);
    if (!is_achromatic) {
        return false;
    }

    if (is_dark_mode) {
        return (avg_luma <= 0.42f) && (bright_ratio <= 0.05f);
    }
    return (avg_luma >= 0.72f) && (dark_ratio <= 0.05f);
}

} // namespace

ID2D1Bitmap1* ThumbnailPeekFlyout::ResolveThumbBarIconBitmap(
    const os::DecodedIconBitmap& bmp,
    bool is_dark_mode) {
    if (!bmp.IsValid() || !ctx_.renderEngine) {
        return nullptr;
    }

    const uint64_t theme_salt =
        is_dark_mode ? 0x9E3779B97F4A7C15ull : 0xBF58476D1CE4E5B9ull;
    uint64_t cache_key = bmp.pixel_hash ^ theme_salt;
    if (cache_key == 0) {
        cache_key = theme_salt;
    }

    if (auto it = icon_cache_.find(cache_key);
        it != icon_cache_.end() && it->second != nullptr) {
        return it->second.Get();
    }

    if (!ShouldInvertMonochromeThumbBarIcon(bmp, is_dark_mode)) {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> raw = ResolveDecodedIconBitmap(bmp);
        if (raw != nullptr) {
            if (icon_cache_.size() > 64) {
                icon_cache_.clear();
            }
            ID2D1Bitmap1* raw_ptr = raw.Get();
            icon_cache_[cache_key] = std::move(raw);
            return raw_ptr;
        }
        return nullptr;
    }

    const uint8_t* src = bmp.premultiplied_bgra.data();
    const size_t byte_count = bmp.premultiplied_bgra.size();
    std::vector<uint8_t> adapted(byte_count);
    for (size_t i = 0; i + 3 < byte_count; i += 4) {
        const uint32_t a = src[i + 3];
        if (a == 0u) {
            adapted[i + 0] = 0u;
            adapted[i + 1] = 0u;
            adapted[i + 2] = 0u;
            adapted[i + 3] = 0u;
            continue;
        }
        const uint32_t luma_p =
            (54u * static_cast<uint32_t>(src[i + 2]) +
             183u * static_cast<uint32_t>(src[i + 1]) +
             19u * static_cast<uint32_t>(src[i + 0]) + 128u) >> 8;
        const uint8_t inv = static_cast<uint8_t>(a - (std::min)(luma_p, a));
        adapted[i + 0] = inv;
        adapted[i + 1] = inv;
        adapted[i + 2] = inv;
        adapted[i + 3] = static_cast<uint8_t>(a);
    }

    auto bmp_res = ctx_.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(bmp.width),
        static_cast<uint32_t>(bmp.height),
        static_cast<uint32_t>(bmp.width) * 4u,
        adapted.data());
    if (!bmp_res.IsOk() || !bmp_res.Value()) {
        return ResolveDecodedIconBitmap(bmp);
    }

    ID2D1Bitmap1* raw_ptr = bmp_res.Value().Get();
    if (icon_cache_.size() > 64) {
        icon_cache_.clear();
    }
    icon_cache_[cache_key] = std::move(bmp_res.Value());
    return raw_ptr;
}

ID2D1Bitmap1* ThumbnailPeekFlyout::ResolveCardIconBitmap(const TrackedWindowInstance& inst) {
    return ResolveDecodedIconBitmap(inst.runtime_icon_bitmap);
}

ID2D1Bitmap1* ThumbnailPeekFlyout::ResolveCardHighResIconBitmap(
    const TrackedWindowInstance& inst,
    uint32_t dpi,
    float desired_dip) {
    const bool is_file_manager =
        (current_group_.aumid == kFileManagerAumid) ||
        (inst.aumid == kFileManagerAumid) ||
        (current_group_.pinned_item.aumid == kFileManagerAumid) ||
        (current_group_.pinned_item.id == "builtin-filemgr");

    const bool is_settings_window =
        (current_group_.aumid == kSettingsAumid) ||
        (inst.aumid == kSettingsAumid) ||
        (current_group_.pinned_item.aumid == kSettingsAumid) ||
        EqualsCaseInsensitiveAsciiW(current_group_.pinned_item.target, kSettingsTargetUri);

    const bool is_control_panel =
        IsControlPanelAumid(inst.aumid) ||
        IsControlPanelAumid(current_group_.aumid) ||
        IsControlPanelAumid(current_group_.pinned_item.aumid) ||
        shell_view::IsControlPanelVirtualPath(current_group_.exe_or_target_path) ||
        shell_view::IsControlPanelVirtualPath(current_group_.pinned_item.target) ||
        (shell_view::IsControlPanelExecutablePath(current_group_.pinned_item.target) &&
         current_group_.pinned_item.args.empty());

    if (is_control_panel &&
        inst.runtime_icon_changed &&
        inst.runtime_icon_bitmap.IsValid() &&
        (desired_dip <= 24.0f || inst.runtime_icon_bitmap.width >= 32)) {
        if (ID2D1Bitmap1* dyn_bmp = ResolveCardIconBitmap(inst)) {
            return dyn_bmp;
        }
    }

    const bool is_cabinet_explorer =
        (inst.class_name == L"CabinetWClass" && !is_control_panel);
    if (!is_file_manager && !is_settings_window && !is_control_panel && !is_cabinet_explorer &&
        !inst.is_uwp &&
        inst.runtime_icon_bitmap.IsValid() &&
        ((inst.runtime_icon_changed &&
          (desired_dip <= 24.0f || inst.runtime_icon_bitmap.width >= 32)) ||
         (inst.exe_missing_embedded_icon && inst.runtime_icon_bitmap.width >= 16))) {
        if (ID2D1Bitmap1* dyn_bmp = ResolveCardIconBitmap(inst)) {
            return dyn_bmp;
        }
    }

    if (ctx_.iconPipeline) {
        shell_view::IconExtractionRequest req{};
        if (is_file_manager) {
            wchar_t win_dir[MAX_PATH]{};
            const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
            req.path_or_aumid = (len > 0 && len < MAX_PATH)
                                    ? (std::wstring(win_dir, len) + L"\\explorer.exe")
                                    : L"C:\\Windows\\explorer.exe";
            req.is_uwp_aumid = false;
        } else if (is_control_panel) {
            req.path_or_aumid = std::wstring(shell_view::kVirtualPathControlPanel);
            req.is_uwp_aumid = false;
        } else if (is_settings_window) {
            req.path_or_aumid = kSettingsAumid;
            req.is_uwp_aumid = false;
        } else if (inst.is_uwp && !inst.aumid.empty()) {
            req.path_or_aumid = inst.aumid;
            req.is_uwp_aumid = true;
        } else if (current_group_.is_uwp && !current_group_.aumid.empty()) {
            req.path_or_aumid = current_group_.aumid;
            req.is_uwp_aumid = true;
        } else if (!inst.exe_path.empty()) {
            req.path_or_aumid = inst.exe_path;
            req.is_uwp_aumid = false;
        } else if (!current_group_.exe_or_target_path.empty()) {
            req.path_or_aumid = current_group_.exe_or_target_path;
            req.is_uwp_aumid = false;
        }

        if (!req.path_or_aumid.empty()) {
            req.target_size_px = static_cast<uint32_t>(
                std::clamp(DipToPhysical(desired_dip, (dpi >= 96) ? dpi : 96), 16, 256));
            req.allow_content_thumbnail = false;
            if (ID2D1Bitmap1* hi_bmp = ctx_.iconPipeline->RequestIconAsync(
                    req,
                    core::TextureCacheTier::DynamicLru,
                    [this](uint64_t, ID2D1Bitmap1*) {
                        if (is_open_ && IsValid()) {
                            widget_host_.InvalidateAll();
                            PaintFlyoutFrame();
                        }
                    })) {
                return hi_bmp;
            }
        }
    }
    return ResolveCardIconBitmap(inst);
}

float ThumbnailPeekFlyout::ResolveCardAspectRatio(
    const CardEntry& card,
    HMONITOR monitor) const noexcept {
    int32_t src_w = 0;
    int32_t src_h = 0;

    const std::optional<RectI>& active_clip =
        card.dwm_thumb_is_proxy ? card.instance.thumbnail_proxy_clip
                                : card.instance.thumbnail_clip;
    if (active_clip.has_value() && !active_clip->IsEmpty()) {
        src_w = active_clip->Width();
        src_h = active_clip->Height();
    } else if (card.dwm_thumb_valid &&
               card.source_size_px.width > 0 &&
               card.source_size_px.height > 0) {
        src_w = card.source_size_px.width;
        src_h = card.source_size_px.height;
    } else if (card.instance.hwnd != nullptr) {
        const auto snap_it = snapshot_cache_.find(card.instance.hwnd);
        if (snap_it != snapshot_cache_.end() &&
            snap_it->second.width > 0 &&
            snap_it->second.height > 0) {
            src_w = static_cast<int32_t>(snap_it->second.width);
            src_h = static_cast<int32_t>(snap_it->second.height);
        } else {
            const RectI win_rc = QueryWindowNormalPlacementRect(card.instance.hwnd, monitor);
            if (!win_rc.IsEmpty()) {
                src_w = win_rc.Width();
                src_h = win_rc.Height();
            }
        }
    }

    if (src_w > 0 && src_h > 0) {
        return std::clamp(
            static_cast<float>(src_w) / static_cast<float>(src_h),
            0.25f,
            4.0f);
    }
    return kDefaultPreviewAspect;
}

void ThumbnailPeekFlyout::LayoutAdaptiveCardStrip(
    float avail_mon_w_dip,
    HMONITOR monitor) {
    const size_t total_instances = cards_.size();
    if (total_instances == 0) {
        return;
    }

    const float count_f = static_cast<float>(total_instances);
    const float max_card_w = (std::max)(
        kMinCardWidthDip,
        (std::min)(kMaxCardWidthDip, avail_mon_w_dip));

    std::vector<float> aspects(total_instances, kDefaultPreviewAspect);
    std::vector<float> widths(total_instances, kCardWidthDip);

    bool any_thumb_bar = false;
    for (size_t i = 0; i < total_instances; ++i) {
        if (!cards_[i].instance.thumb_buttons.empty()) {
            any_thumb_bar = true;
            break;
        }
    }
    const float bottom_pad_dip = any_thumb_bar ? kThumbBarHeightDip : kCardPreviewPadDip;

    float preview_h_dip = kPreviewHeightDip;
    auto compute_widths = [&](float target_preview_h) -> float {
        float sum = 0.0f;
        for (size_t i = 0; i < total_instances; ++i) {
            const float ideal_preview_w = std::round(target_preview_h * aspects[i]);
            float min_w = kMinCardWidthDip;
            const size_t n_btns = cards_[i].instance.thumb_buttons.size();
            if (n_btns > 0) {
                const float btn_row_w =
                    static_cast<float>(n_btns) * kThumbBtnSizeDip +
                    static_cast<float>(n_btns - 1) * kThumbBtnGapDip +
                    kCardPreviewPadDip * 2.0f;
                min_w = (std::max)(min_w, (std::min)(btn_row_w, max_card_w));
            }
            widths[i] = std::clamp(
                ideal_preview_w + kCardPreviewPadDip * 2.0f,
                min_w,
                max_card_w);
            sum += widths[i];
        }
        return sum;
    };

    for (size_t i = 0; i < total_instances; ++i) {
        aspects[i] = ResolveCardAspectRatio(cards_[i], monitor);
    }

    float total_w = compute_widths(preview_h_dip);
    const float max_cards_total_w =
        (std::max)(count_f * kMinCardWidthDip, avail_mon_w_dip - (std::max)(0.0f, count_f - 1.0f) * kCardGapDip);

    if (total_w > max_cards_total_w && total_w > 1.0f) {
        const float scale = max_cards_total_w / total_w;
        preview_h_dip = (std::max)(72.0f, std::round(kPreviewHeightDip * scale));
        total_w = compute_widths(preview_h_dip);

        if (total_w > max_cards_total_w) {
            float excess = total_w - max_cards_total_w;
            float slack_total = 0.0f;
            for (float w : widths) {
                slack_total += (std::max)(0.0f, w - kMinCardWidthDip);
            }
            if (slack_total > 0.5f) {
                const float trim_ratio = (std::min)(1.0f, excess / slack_total);
                total_w = 0.0f;
                for (float& w : widths) {
                    const float slack = (std::max)(0.0f, w - kMinCardWidthDip);
                    w = (std::max)(kMinCardWidthDip, std::floor(w - slack * trim_ratio));
                    total_w += w;
                }
            }
        }
    }

    active_card_height_dip_ = kCardHeaderHeightDip + preview_h_dip + bottom_pad_dip;
    active_card_width_dip_ = (total_instances > 0) ? (total_w / count_f) : kCardWidthDip;
    flyout_width_dip_ =
        total_w + (std::max)(0.0f, count_f - 1.0f) * kCardGapDip;
    flyout_height_dip_ = active_card_height_dip_;

    float cursor_x = 0.0f;
    for (size_t i = 0; i < total_instances; ++i) {
        auto& card = cards_[i];
        const float cw = widths[i];
        card.card_rect_dip = RectF::FromXYWH(cursor_x, 0.0f, cw, active_card_height_dip_);
        card.close_btn_rect_dip = RectF::FromXYWH(
            card.card_rect_dip.right - kCloseBtnSizeDip - 5.0f,
            card.card_rect_dip.top + (kCardHeaderHeightDip - kCloseBtnSizeDip) * 0.5f,
            kCloseBtnSizeDip,
            kCloseBtnSizeDip);
        card.preview_box_rect_dip = RectF{
            card.card_rect_dip.left + kCardPreviewPadDip,
            card.card_rect_dip.top + kCardHeaderHeightDip,
            card.card_rect_dip.right - kCardPreviewPadDip,
            card.card_rect_dip.bottom - bottom_pad_dip,
        };
        card.thumb_btn_rects_dip.clear();
        const size_t n_btns = card.instance.thumb_buttons.size();
        if (n_btns > 0) {
            const float avail_w = (std::max)(16.0f, cw - kCardPreviewPadDip * 2.0f);
            const float gap = kThumbBtnGapDip;
            const float max_btn_w =
                (avail_w - static_cast<float>(n_btns - 1) * gap) / static_cast<float>(n_btns);
            const float btn_w = std::clamp(max_btn_w, 16.0f, kThumbBtnSizeDip);
            const float btn_h = kThumbBtnSizeDip;
            const float row_w =
                static_cast<float>(n_btns) * btn_w + static_cast<float>(n_btns - 1) * gap;
            float bx = card.card_rect_dip.left + (cw - row_w) * 0.5f;
            const float by = card.preview_box_rect_dip.bottom + (bottom_pad_dip - btn_h) * 0.5f;
            card.thumb_btn_rects_dip.reserve(n_btns);
            for (size_t j = 0; j < n_btns; ++j) {
                card.thumb_btn_rects_dip.push_back(RectF::FromXYWH(bx, by, btn_w, btn_h));
                bx += btn_w + gap;
            }
        }
        cursor_x += cw + kCardGapDip;
    }
}

size_t ThumbnailPeekFlyout::BuildLayoutForGroupHeadless(
    const TaskbarAppGroup& group,
    SizeF avail_monitor_dip) {
    UnregisterAllDwmThumbnails();
    cards_.clear();
    current_group_ = group;
    current_group_key_ = group.group_key;

    const size_t total_instances = current_group_.instances.size();
    if (total_instances == 0) {
        return 0;
    }

    const float avail_mon_w_dip = (std::max)(200.0f, avail_monitor_dip.width);
    const float avail_mon_h_dip = (std::max)(180.0f, avail_monitor_dip.height);
    const float count_f = static_cast<float>(total_instances);
    const float min_row_needed_dip =
        count_f * kMinCardWidthDip + (std::max)(0.0f, count_f - 1.0f) * kCardGapDip;

    list_mode_ = (total_instances > kMaxDisplayedCards) || (min_row_needed_dip > avail_mon_w_dip);
    cards_.reserve(total_instances);

    if (list_mode_) {
        const float list_w = (std::min)(kListWidthDip, avail_mon_w_dip);
        const float content_h =
            count_f * kListRowHeightDip + (std::max)(0.0f, count_f - 1.0f) * kListRowGapDip;
        const float max_viewport_h =
            (std::min)(kListMaxViewportHeightDip, (std::max)(140.0f, avail_mon_h_dip * 0.68f));
        const float viewport_inner_h = (std::min)(content_h, max_viewport_h);

        flyout_width_dip_ = list_w;
        flyout_height_dip_ = kOuterPaddingDip * 2.0f + viewport_inner_h;
        list_max_scroll_dip_ = (std::max)(0.0f, content_h - viewport_inner_h);
        list_scroll_offset_dip_ = std::clamp(list_scroll_offset_dip_, 0.0f, list_max_scroll_dip_);

        for (size_t i = 0; i < total_instances; ++i) {
            CardEntry card{};
            card.instance = current_group_.instances[i];
            cards_.push_back(std::move(card));
        }
        RecalculateListCardRects();
        return cards_.size();
    }

    list_scroll_offset_dip_ = 0.0f;
    list_max_scroll_dip_ = 0.0f;
    if (strip_widget_) {
        strip_widget_->ResetScrollbar();
    }

    for (size_t i = 0; i < total_instances; ++i) {
        CardEntry card{};
        card.instance = current_group_.instances[i];
        cards_.push_back(std::move(card));
    }
    LayoutAdaptiveCardStrip(avail_mon_w_dip, nullptr);
    return cards_.size();
}

void ThumbnailPeekFlyout::RebuildCardsAndThumbnails() {
    UnregisterAllDwmThumbnails();
    cards_.clear();

    const size_t total_instances = current_group_.instances.size();
    if (total_instances == 0) {
        return;
    }

    const HMONITOR mon = (anchor_monitor_ != nullptr)
                             ? anchor_monitor_
                             : ::MonitorFromPoint(
                                   POINT{anchor_button_rect_.left, anchor_button_rect_.top},
                                   MONITOR_DEFAULTTOPRIMARY);
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(mon);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    float avail_mon_w_dip = 1280.0f;
    float avail_mon_h_dip = 720.0f;
    if (::GetMonitorInfoW(mon, &mi)) {
        avail_mon_w_dip = PhysicalToDip(mi.rcMonitor.right - mi.rcMonitor.left, dpi) - 12.0f;
        avail_mon_h_dip = PhysicalToDip(mi.rcWork.bottom - mi.rcWork.top, dpi) - 24.0f;
    }
    avail_mon_w_dip = (std::max)(200.0f, avail_mon_w_dip);
    avail_mon_h_dip = (std::max)(180.0f, avail_mon_h_dip);

    const float count_f = static_cast<float>(total_instances);
    const float min_row_needed_dip =
        count_f * kMinCardWidthDip + (std::max)(0.0f, count_f - 1.0f) * kCardGapDip;

    // Adaptive horizontal card mode up to kMaxDisplayedCards if cards fit >= kMinCardWidthDip;
    // otherwise degrade cleanly to a scrollable vertical window list so all windows stay reachable!
    list_mode_ = (total_instances > kMaxDisplayedCards) || (min_row_needed_dip > avail_mon_w_dip);

    cards_.reserve(total_instances);

    if (list_mode_) {
        const float list_w = (std::min)(kListWidthDip, avail_mon_w_dip);
        const float content_h =
            count_f * kListRowHeightDip + (std::max)(0.0f, count_f - 1.0f) * kListRowGapDip;
        const float max_viewport_h =
            (std::min)(kListMaxViewportHeightDip, (std::max)(140.0f, avail_mon_h_dip * 0.68f));
        const float viewport_inner_h = (std::min)(content_h, max_viewport_h);

        flyout_width_dip_ = list_w;
        flyout_height_dip_ = kOuterPaddingDip * 2.0f + viewport_inner_h;
        list_max_scroll_dip_ = (std::max)(0.0f, content_h - viewport_inner_h);
        list_scroll_offset_dip_ = std::clamp(list_scroll_offset_dip_, 0.0f, list_max_scroll_dip_);

        for (size_t i = 0; i < total_instances; ++i) {
            CardEntry card{};
            card.instance = current_group_.instances[i];
            cards_.push_back(std::move(card));
        }
        RecalculateListCardRects();
        UpdateFlyoutPlacement();
        return;
    }

    list_scroll_offset_dip_ = 0.0f;
    list_max_scroll_dip_ = 0.0f;
    if (strip_widget_) {
        strip_widget_->ResetScrollbar();
    }

    // Pass 1: Register live DWM thumbnails first so actual source aspect ratios drive adaptive card widths.
    for (size_t i = 0; i < total_instances; ++i) {
        CardEntry card{};
        card.instance = current_group_.instances[i];

        if (GetHwnd() != nullptr) {
            bool proxy_claimed = false;
            if (HWND proxy_hwnd = ResolveThumbnailProxyHwnd(card.instance); proxy_hwnd != nullptr) {
                HTHUMBNAIL proxy_thumb = nullptr;
                if (SUCCEEDED(::DwmRegisterThumbnail(GetHwnd(), proxy_hwnd, &proxy_thumb)) &&
                    proxy_thumb != nullptr) {
                    SIZE proxy_sz{};
                    if (SUCCEEDED(::DwmQueryThumbnailSourceSize(proxy_thumb, &proxy_sz)) &&
                        proxy_sz.cx > 32 && proxy_sz.cy > 16) {
                        const bool proxy_visible = (::IsWindowVisible(proxy_hwnd) != FALSE);
                        const bool proxy_iconic = (::IsIconic(proxy_hwnd) != FALSE);
                        if (!IsDwmPlaceholderSize(proxy_hwnd, proxy_sz, mon, 1)) {
                            // Immediate custom iconic bitmap (e.g. NetEase Cloud Music album art)
                            // or visible proxy tab surface.
                            card.dwm_thumbnail = proxy_thumb;
                            card.dwm_thumb_source_hwnd = proxy_hwnd;
                            card.dwm_thumb_is_proxy = true;
                            card.source_size_px = SizeI{proxy_sz.cx, proxy_sz.cy};
                            card.dwm_thumb_valid = true;
                            proxy_claimed = true;
                        } else if (!proxy_visible && !proxy_iconic) {
                            // DwmRegisterThumbnail just dispatched WM_DWMSENDICONICTHUMBNAIL to
                            // this hidden proxy; keep it registered briefly (hidden) so lazy
                            // iconic-bitmap responders can supply their HBITMAP via DWM, or fall
                            // back cleanly to the main window if it stays a placeholder.
                            card.dwm_thumbnail = proxy_thumb;
                            card.dwm_thumb_source_hwnd = proxy_hwnd;
                            card.dwm_thumb_is_proxy = true;
                            card.dwm_proxy_awaiting_iconic_bitmap = true;
                            card.dwm_proxy_registered_tick_ms = ::GetTickCount64();
                            card.dwm_thumb_valid = false;
                            proxy_claimed = true;
                        } else if (IsDwmThumbnailSourceUsable(
                                       proxy_hwnd, proxy_sz, proxy_iconic, false, mon)) {
                            card.dwm_thumbnail = proxy_thumb;
                            card.dwm_thumb_source_hwnd = proxy_hwnd;
                            card.dwm_thumb_is_proxy = true;
                            card.source_size_px = SizeI{proxy_sz.cx, proxy_sz.cy};
                            card.dwm_thumb_valid = true;
                            proxy_claimed = true;
                        } else {
                            (void)::DwmUnregisterThumbnail(proxy_thumb);
                        }
                    } else {
                        (void)::DwmUnregisterThumbnail(proxy_thumb);
                    }
                }
            }

            if (!proxy_claimed) {
                TryRegisterMainWindowThumbnail(card, mon);
            }
        }

        cards_.push_back(std::move(card));
    }

    // Pass 2: Compute fixed-height, aspect-ratio-adaptive card geometry and update flyout & DWM destinations.
    LayoutAdaptiveCardStrip(avail_mon_w_dip, mon);
    UpdateFlyoutPlacement();
    SyncDwmThumbnailProperties();
}

void ThumbnailPeekFlyout::TryRegisterMainWindowThumbnail(
    CardEntry& card,
    HMONITOR monitor) noexcept {
    if (card.instance.hwnd == nullptr || !::IsWindow(card.instance.hwnd) || GetHwnd() == nullptr) {
        return;
    }

    const bool is_iconic = (::IsIconic(card.instance.hwnd) != FALSE);

    // Tier 1: Always register DWM thumbnail first; Windows 11 DWM may retain a live
    // composition surface for recently minimized windows (or when AlwaysHibernateThumbnails == 1).
    // If DWM only returns (0,0), a collapsed classic iconic titlebar, or its synthetic
    // 200x110 / 200x130 DIP grey iconic placeholder, fall back cleanly to Tier 2 (cached
    // pre-minimize snapshot) or Tier 3 (48 DIP high-res fallback card).
    HTHUMBNAIL thumb = nullptr;
    if (SUCCEEDED(::DwmRegisterThumbnail(GetHwnd(), card.instance.hwnd, &thumb)) &&
        thumb != nullptr) {
        SIZE src_size{};
        if (SUCCEEDED(::DwmQueryThumbnailSourceSize(thumb, &src_size)) &&
            IsDwmThumbnailSourceUsable(card.instance.hwnd, src_size, is_iconic, false, monitor)) {
            card.dwm_thumbnail = thumb;
            card.dwm_thumb_source_hwnd = card.instance.hwnd;
            card.dwm_thumb_is_proxy = false;
            card.dwm_proxy_awaiting_iconic_bitmap = false;
            card.source_size_px = SizeI{src_size.cx, src_size.cy};
            card.dwm_thumb_valid = true;
        } else {
            (void)::DwmUnregisterThumbnail(thumb);
            card.dwm_thumbnail = nullptr;
            card.dwm_thumb_source_hwnd = nullptr;
            card.dwm_thumb_is_proxy = false;
            card.dwm_proxy_awaiting_iconic_bitmap = false;
            card.dwm_thumb_valid = false;
        }
    }
}

void ThumbnailPeekFlyout::RelayoutCardsAndSyncThumbnails() {
    if (!is_open_ || list_mode_ || cards_.empty()) {
        return;
    }

    const HMONITOR mon = (anchor_monitor_ != nullptr)
                             ? anchor_monitor_
                             : ::MonitorFromPoint(
                                   POINT{anchor_button_rect_.left, anchor_button_rect_.top},
                                   MONITOR_DEFAULTTOPRIMARY);
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(mon);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    float avail_mon_w_dip = 1280.0f;
    if (::GetMonitorInfoW(mon, &mi)) {
        avail_mon_w_dip = PhysicalToDip(mi.rcMonitor.right - mi.rcMonitor.left, dpi) - 12.0f;
    }
    avail_mon_w_dip = (std::max)(200.0f, avail_mon_w_dip);

    hovered_card_index_.reset();
    hovered_close_button_ = false;
    hovered_thumb_btn_index_.reset();
    pressed_card_index_.reset();
    pressed_close_button_ = false;
    pressed_thumb_btn_index_.reset();

    LayoutAdaptiveCardStrip(avail_mon_w_dip, mon);
    UpdateFlyoutPlacement();
    SyncDwmThumbnailProperties();
    PaintFlyoutFrame();

    POINT pt{};
    if (::GetCursorPos(&pt)) {
        ReconcileHoverWithCursorScreenPoint(PointI{pt.x, pt.y});
    }
}

void ThumbnailPeekFlyout::PollProxyThumbnails() {
    if (!is_open_ || list_mode_ || cards_.empty()) {
        return;
    }

    constexpr uint64_t kProxyIconicWaitBudgetMs = 180;
    const HMONITOR mon = (anchor_monitor_ != nullptr)
                             ? anchor_monitor_
                             : ::MonitorFromPoint(
                                   POINT{anchor_button_rect_.left, anchor_button_rect_.top},
                                   MONITOR_DEFAULTTOPRIMARY);
    const uint64_t now_ms = ::GetTickCount64();
    bool needs_relayout = false;

    for (auto& card : cards_) {
        if (!card.dwm_thumb_is_proxy || card.dwm_thumbnail == nullptr) {
            continue;
        }

        if (card.dwm_thumb_source_hwnd == nullptr || !::IsWindow(card.dwm_thumb_source_hwnd)) {
            (void)::DwmUnregisterThumbnail(card.dwm_thumbnail);
            card.dwm_thumbnail = nullptr;
            card.dwm_thumb_source_hwnd = nullptr;
            card.dwm_thumb_is_proxy = false;
            card.dwm_proxy_awaiting_iconic_bitmap = false;
            card.dwm_thumb_valid = false;
            TryRegisterMainWindowThumbnail(card, mon);
            needs_relayout = true;
            continue;
        }

        SIZE cur_sz{};
        const bool query_ok =
            SUCCEEDED(::DwmQueryThumbnailSourceSize(card.dwm_thumbnail, &cur_sz)) &&
            cur_sz.cx > 32 && cur_sz.cy > 16;

        if (card.dwm_proxy_awaiting_iconic_bitmap) {
            if (query_ok && !IsDwmPlaceholderSize(card.dwm_thumb_source_hwnd, cur_sz, mon, 1)) {
                card.dwm_proxy_awaiting_iconic_bitmap = false;
                card.source_size_px = SizeI{cur_sz.cx, cur_sz.cy};
                card.dwm_thumb_valid = true;
                needs_relayout = true;
            } else if (now_ms >= card.dwm_proxy_registered_tick_ms &&
                       (now_ms - card.dwm_proxy_registered_tick_ms) >= kProxyIconicWaitBudgetMs) {
                (void)::DwmUnregisterThumbnail(card.dwm_thumbnail);
                card.dwm_thumbnail = nullptr;
                card.dwm_thumb_source_hwnd = nullptr;
                card.dwm_thumb_is_proxy = false;
                card.dwm_proxy_awaiting_iconic_bitmap = false;
                card.dwm_thumb_valid = false;
                TryRegisterMainWindowThumbnail(card, mon);
                needs_relayout = true;
            }
        } else if (card.dwm_thumb_valid && query_ok &&
                   !IsDwmPlaceholderSize(card.dwm_thumb_source_hwnd, cur_sz, mon, 1) &&
                   (cur_sz.cx != card.source_size_px.width ||
                    cur_sz.cy != card.source_size_px.height)) {
            card.source_size_px = SizeI{cur_sz.cx, cur_sz.cy};
            needs_relayout = true;
        }
    }

    if (needs_relayout) {
        RelayoutCardsAndSyncThumbnails();
    }
}

void ThumbnailPeekFlyout::RecalculateListCardRects() noexcept {
    if (!list_mode_) {
        return;
    }
    const float scrollbar_pad = (list_max_scroll_dip_ > 0.5f) ? 8.0f : 0.0f;
    const float row_w =
        (std::max)(80.0f, flyout_width_dip_ - kOuterPaddingDip * 2.0f - scrollbar_pad);
    for (size_t i = 0; i < cards_.size(); ++i) {
        const float row_y =
            kOuterPaddingDip +
            static_cast<float>(i) * (kListRowHeightDip + kListRowGapDip) -
            list_scroll_offset_dip_;
        cards_[i].card_rect_dip = RectF::FromXYWH(kOuterPaddingDip, row_y, row_w, kListRowHeightDip);
        cards_[i].close_btn_rect_dip = RectF::FromXYWH(
            cards_[i].card_rect_dip.right - kCloseBtnSizeDip - 4.0f,
            row_y + (kListRowHeightDip - kCloseBtnSizeDip) * 0.5f,
            kCloseBtnSizeDip,
            kCloseBtnSizeDip);
        cards_[i].preview_box_rect_dip = {};
    }
}

void ThumbnailPeekFlyout::UnregisterAllDwmThumbnails() noexcept {
    for (auto& card : cards_) {
        if (card.dwm_thumbnail != nullptr) {
            ::DwmUnregisterThumbnail(card.dwm_thumbnail);
            card.dwm_thumbnail = nullptr;
            card.dwm_thumb_source_hwnd = nullptr;
            card.dwm_thumb_valid = false;
            card.dwm_thumb_is_proxy = false;
            card.dwm_proxy_awaiting_iconic_bitmap = false;
        }
    }
}

void ThumbnailPeekFlyout::SyncDwmThumbnailProperties() {
    const uint32_t eff_dpi = (surface_.IsValid() && surface_.GetDpi() >= 96)
        ? surface_.GetDpi()
        : GetDpi();
    auto dip_rect_to_px = [eff_dpi](const RectF& r) noexcept -> RectI {
        return RectI{
            DipToPhysical(r.left, eff_dpi),
            DipToPhysical(r.top, eff_dpi),
            DipToPhysical(r.right, eff_dpi),
            DipToPhysical(r.bottom, eff_dpi)};
    };
    for (auto& card : cards_) {
        if (card.dwm_thumbnail == nullptr) {
            continue;
        }

        if (!card.dwm_thumb_valid) {
            DWM_THUMBNAIL_PROPERTIES hide_props{};
            if (card.dwm_proxy_awaiting_iconic_bitmap) {
                // Keep the thumbnail active with the card's destination rect at 0 opacity so
                // DWM dispatches WM_DWMSENDICONICTHUMBNAIL at target size without flashing the
                // synthetic grey placeholder.
                const RectI box_px = dip_rect_to_px(card.preview_box_rect_dip);
                hide_props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY;
                hide_props.rcDestination = os::Win32Window::ToWin32Rect(box_px);
                hide_props.fVisible = TRUE;
                hide_props.opacity = 0;
            } else {
                hide_props.dwFlags = DWM_TNP_VISIBLE;
                hide_props.fVisible = FALSE;
            }
            (void)::DwmUpdateThumbnailProperties(card.dwm_thumbnail, &hide_props);
            continue;
        }

        const std::optional<RectI>& active_clip =
            card.dwm_thumb_is_proxy ? card.instance.thumbnail_proxy_clip
                                    : card.instance.thumbnail_clip;

        const RectI box_px = dip_rect_to_px(card.preview_box_rect_dip);
        int32_t src_w = card.source_size_px.width;
        int32_t src_h = card.source_size_px.height;
        if (active_clip.has_value() && !active_clip->IsEmpty()) {
            src_w = active_clip->Width();
            src_h = active_clip->Height();
        }

        const RectI dest_px = FitAspectRatioBox(box_px, src_w, src_h);

        DWM_THUMBNAIL_PROPERTIES props{};
        props.dwFlags =
            DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        props.rcDestination = os::Win32Window::ToWin32Rect(dest_px);
        props.fVisible = TRUE;
        props.opacity = 255;
        props.fSourceClientAreaOnly = FALSE;

        if (active_clip.has_value() && !active_clip->IsEmpty()) {
            props.dwFlags |= DWM_TNP_RECTSOURCE;
            props.rcSource = os::Win32Window::ToWin32Rect(*active_clip);
        }

        (void)::DwmUpdateThumbnailProperties(card.dwm_thumbnail, &props);
    }
}

void ThumbnailPeekFlyout::UpdateFlyoutPlacement() {
    if (!IsValid() || cards_.empty()) {
        return;
    }

    const uint32_t dpi = (anchor_monitor_ != nullptr)
                             ? os::Win32Window::GetDpiForMonitorSafe(anchor_monitor_)
                             : GetDpi();
    widget_host_.SetDpi(dpi);

    const int32_t w_px = (std::max)(64, DipToPhysical(flyout_width_dip_, dpi));
    const int32_t h_px = (std::max)(44, DipToPhysical(flyout_height_dip_, dpi));
    const int32_t gap_px = DipToPhysical(kFlyoutGapFromTaskbarDip, dpi);

    int32_t x_px = anchor_button_rect_.Center().x - w_px / 2;
    int32_t y_px = anchor_button_rect_.top - gap_px - h_px;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const HMONITOR mon = (anchor_monitor_ != nullptr)
                             ? anchor_monitor_
                             : ::MonitorFromPoint(
                                   POINT{anchor_button_rect_.left, anchor_button_rect_.top},
                                   MONITOR_DEFAULTTOPRIMARY);
    if (::GetMonitorInfoW(mon, &mi)) {
        const int32_t margin_px = DipToPhysical(6.0f, dpi);
        x_px = ClampIntSafe(
            x_px,
            static_cast<int32_t>(mi.rcMonitor.left) + margin_px,
            static_cast<int32_t>(mi.rcMonitor.right) - w_px - margin_px);
        y_px = ClampIntSafe(
            y_px,
            static_cast<int32_t>(mi.rcMonitor.top) + margin_px,
            static_cast<int32_t>(mi.rcMonitor.bottom) - h_px - margin_px);
    }

    const RectI bounds = RectI::FromXYWH(x_px, y_px, w_px, h_px);
    is_applying_geometry_ = true;
    SetBounds(bounds, SWP_NOACTIVATE | (is_open_ ? SWP_SHOWWINDOW : 0));
    is_applying_geometry_ = false;

    surface_.Resize(w_px, h_px, dpi);
    const SizeF size_dip = surface_.GetSizeDip();
    if (strip_widget_) {
        strip_widget_->SetBounds(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
    }
    widget_host_.UpdateLayout(size_dip);
    widget_host_.InvalidateAll();
}

void ThumbnailPeekFlyout::PaintFlyoutFrame() {
    if (!IsValid() || !is_open_ || !surface_.IsValid()) {
        return;
    }
    (void)widget_host_.RenderToSurface(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f}, false);
}

// ============================================================================
// 3.2.3 Step 2 & Step 3: Live Window Peek & Activate / Close
// ============================================================================

void ThumbnailPeekFlyout::RequestLiveWindowPeekDebounced(
    const TrackedWindowInstance& instance) {
    if (!instance.hwnd || !::IsWindow(instance.hwnd)) {
        CancelPendingLiveWindowPeek();
        StopLiveWindowPeek();
        return;
    }
    if (active_peek_hwnd_ == instance.hwnd) {
        CancelPendingLiveWindowPeek();
        return;
    }
    if (active_peek_hwnd_ != nullptr && active_peek_hwnd_ != instance.hwnd) {
        StopLiveWindowPeek();
    }

    live_peek_pending_ = true;
    pending_peek_hwnd_ = instance.hwnd;
    if (IsValid()) {
        ::SetTimer(GetHwnd(), kTimerIdLivePeekDebounce, kLivePeekHoverDelayMs, nullptr);
    }
}

void ThumbnailPeekFlyout::CancelPendingLiveWindowPeek() noexcept {
    if (live_peek_pending_) {
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kTimerIdLivePeekDebounce);
        }
        live_peek_pending_ = false;
        pending_peek_hwnd_ = nullptr;
    }
}

void ThumbnailPeekFlyout::TriggerPendingLiveWindowPeek() {
    CancelPendingLiveWindowPeek();
    if (!hovered_card_index_.has_value() ||
        hovered_close_button_ ||
        *hovered_card_index_ >= cards_.size()) {
        return;
    }

    if (IsValid() && IsVisible()) {
        POINT pt{};
        if (::GetCursorPos(&pt)) {
            if (!GetWindowBounds().Contains(PointI{pt.x, pt.y})) {
                return;
            }
        }
    }

    StartLiveWindowPeek(cards_[*hovered_card_index_].instance);
}

void ThumbnailPeekFlyout::SimulateHoverCardForTesting(
    std::optional<size_t> card_index,
    PointF local_pos_dip) {
    if (!strip_widget_) {
        strip_widget_ = std::make_shared<CardsStripWidget>(this);
    }
    if (!card_index.has_value()) {
        ui::MouseEvent leave_ev{};
        strip_widget_->OnMouseLeave(leave_ev);
        return;
    }
    ui::MouseEvent move_ev{};
    if (!local_pos_dip.x && !local_pos_dip.y && *card_index < cards_.size()) {
        move_ev.local_pos_dip = cards_[*card_index].card_rect_dip.Center();
    } else {
        move_ev.local_pos_dip = local_pos_dip;
    }
    move_ev.window_pos_dip = move_ev.local_pos_dip;
    strip_widget_->OnMouseMove(move_ev);
}

void ThumbnailPeekFlyout::FlushPendingLivePeekForTesting() {
    TriggerPendingLiveWindowPeek();
}

void ThumbnailPeekFlyout::StartLiveWindowPeek(const TrackedWindowInstance& instance) {
    CancelPendingLiveWindowPeek();
    if (!instance.hwnd || !::IsWindow(instance.hwnd)) {
        return;
    }
    if (active_peek_hwnd_ == instance.hwnd) {
        return;
    }

    StopLiveWindowPeek();
    active_peek_hwnd_ = instance.hwnd;

    // 1:1 Desktop Lossless Live Window Peek Overlay:
    // Covers the full monitor right beneath the taskbar and composites the desktop + target window
    // (live DWM thumbnail when available, or pre-minimize cached snapshot when minimized) at 1:1,
    // without calling ShowWindow, mutating WS_ICONIC, or stealing foreground focus.
    if (EnsureOverlayWindow() && peek_overlay_window_) {
        RectI saved_rect{};
        if (auto it = snapshot_cache_.find(instance.hwnd); it != snapshot_cache_.end()) {
            saved_rect = it->second.normal_screen_rect;
        }
        peek_overlay_window_->StartPeek(
            this,
            instance.hwnd,
            GetHwnd(),
            anchor_monitor_,
            saved_rect);
    }
}

void ThumbnailPeekFlyout::StopLiveWindowPeek() noexcept {
    CancelPendingLiveWindowPeek();
    if (dwm_live_preview_active_) {
        if (auto fn = GetDwmpActivateLivePreview()) {
            (void)fn(FALSE, nullptr, nullptr, 0, nullptr);
        }
        dwm_live_preview_active_ = false;
    }

    if (peek_overlay_window_) {
        peek_overlay_window_->StopPeek();
    }
    active_peek_hwnd_ = nullptr;
}

void ThumbnailPeekFlyout::ActivateCardWindow(HWND hwnd) {
    const bool is_valid_hwnd = (hwnd != nullptr && ::IsWindow(hwnd));
    const bool is_minimized = is_valid_hwnd && (::IsIconic(hwnd) != FALSE);
    const bool live_peek_was_active =
        (active_peek_hwnd_ != nullptr && active_peek_hwnd_ == hwnd);
    const bool skip_restore_anim = is_minimized || live_peek_was_active;

    if (is_valid_hwnd && !is_minimized && !skip_restore_anim) {
        const HWND fg = ::GetForegroundWindow();
        const HWND active_popup = ::GetLastActivePopup(hwnd);
        if (fg == hwnd || (active_popup != nullptr && fg == active_popup)) {
            CapturePreMinimizeSnapshot(hwnd);
        }
    }

    if (is_valid_hwnd && skip_restore_anim) {
        if (window_tracker_) {
            window_tracker_->ClearWindowFlash(hwnd);
        }
        // When clicking a preview card (especially after hovering triggered maximized/full-size
        // Live Peek on a minimized window), restore & activate the window in-place with
        // DWMWA_TRANSITIONS_FORCEDISABLED BEFORE hiding the Live Peek overlay so the window
        // takes over seamlessly without playing the taskbar fly-out animation.
        os::ShellHooks::ActivateWindowWithModalFallback(hwnd, /*skip_restore_animation=*/true);
        StopLiveWindowPeek();
        DismissImmediately();
        return;
    }

    StopLiveWindowPeek();
    DismissImmediately();

    if (is_valid_hwnd) {
        if (window_tracker_) {
            window_tracker_->ClearWindowFlash(hwnd);
        }
        // Match taskbar icon left-click toggle behavior:
        // Restore & activate if minimized/inactive, or toggle/minimize if already foreground.
        os::ShellHooks::ActivateOrToggleWindow(hwnd, /*skip_restore_animation=*/false);
    }
}

void ThumbnailPeekFlyout::CloseCardWindow(size_t card_index) {
    if (card_index >= cards_.size()) {
        return;
    }

    const HWND target_hwnd = cards_[card_index].instance.hwnd;
    StopLiveWindowPeek();

    if (!target_hwnd || !::IsWindow(target_hwnd)) {
        OnTrackedWindowsChanged();
        return;
    }

    // Do not eagerly remove the card or dismiss the flyout before the window actually closes:
    // OnTrackedWindowsChanged() removes the card (and dismisses if empty) once WindowTracker
    // observes real destruction/hide, matching native Windows 11 Taskbar.dll so windows that
    // intercept SC_CLOSE with a confirmation prompt keep their preview card visible.
    SendCloseToWindowSafe(target_hwnd);
}

void ThumbnailPeekFlyout::InvokeThumbBarButton(size_t card_index, size_t btn_index) {
    if (card_index >= cards_.size()) {
        return;
    }
    const auto& card = cards_[card_index];
    if (btn_index >= card.instance.thumb_buttons.size()) {
        return;
    }
    const auto& btn = card.instance.thumb_buttons[btn_index];
    if (!btn.IsClickable()) {
        return;
    }

    const HWND target_hwnd =
        (card.instance.thumb_bar_target_hwnd != nullptr &&
         ::IsWindow(card.instance.thumb_bar_target_hwnd))
            ? card.instance.thumb_bar_target_hwnd
            : card.instance.hwnd;
    const uint32_t btn_id = btn.id;
    const bool dismiss_on_click = btn.IsDismissOnClick();

    if (target_hwnd != nullptr && ::IsWindow(target_hwnd)) {
        // Per ITaskbarList3::ThumbBarAddButtons spec:
        // WM_COMMAND with HIWORD(wParam) = THBN_CLICKED (0x1800), LOWORD(wParam) = iId
        const WPARAM wp = MAKEWPARAM(
            static_cast<WORD>(btn_id & 0xFFFFu),
            static_cast<WORD>(os::kThumbBarClickCommandCode));
        (void)os::uiaccess::PostMessageWithFallback(target_hwnd, WM_COMMAND, wp, 0);
    }

    if (dismiss_on_click) {
        DismissImmediately();
    }
}

void ThumbnailPeekFlyout::SendCloseToWindowSafe(HWND hwnd) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) {
        return;
    }
    // Match native Windows 11 Taskbar.dll (CTaskListWnd::_ProcessMenuCloseWindowSync):
    // SetForegroundWindow on non-cloaked targets brings un-minimized occluded windows forward
    // immediately for confirmation prompts without restoring minimized windows (no flash for
    // background apps like MATLAB), then post SC_CLOSE asynchronously to avoid UI stalls or
    // double-posting WM_CLOSE when a modal confirmation dialog blocks inside SC_CLOSE.
    if (!os::ShellHooks::IsWindowCloaked(hwnd)) {
        DWORD target_pid = 0;
        ::GetWindowThreadProcessId(hwnd, &target_pid);
        if (target_pid != 0) {
            (void)::AllowSetForegroundWindow(target_pid);
        }
        // Only bring un-minimized occluded windows to foreground; calling SetForegroundWindow
        // on an iconic window does not unminimize it and only causes a spurious active-pill flash
        // right before SC_CLOSE destroys it.
        if (!::IsIconic(hwnd) && !::SetForegroundWindow(hwnd)) {
            (void)os::uiaccess::ActivateWindowViaHelper(hwnd);
        }
    }
    if (!os::uiaccess::PostMessageWithFallback(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0)) {
        (void)os::uiaccess::PostMessageWithFallback(hwnd, WM_CLOSE, 0, 0);
    }
}

void ThumbnailPeekFlyout::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    icon_cache_.clear();

    if (ctx_.themeManager) {
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Flyout,
            true /* Rounded corners */);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (is_open_) {
        widget_host_.InvalidateAll();
        PaintFlyoutFrame();
    }
}

void ThumbnailPeekFlyout::OnDeviceLostRecovered() {
    icon_cache_.clear();
    for (auto& [hwnd, snap] : snapshot_cache_) {
        snap.gpu_bitmap.Reset();
    }
    if (peek_overlay_window_) {
        peek_overlay_window_->OnDeviceLostRecovered();
    }
    if (is_open_) {
        if (surface_.IsValid() && surface_.RecreateSurfaceResources()) {
            widget_host_.InvalidateAll();
            PaintFlyoutFrame();
        }
    } else {
        surface_.SuspendSurfaceResources();
    }
}

// ============================================================================
// Win32 Message Handling
// ============================================================================

void ThumbnailPeekFlyout::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    (void)suggested_rect;
    widget_host_.SetDpi(new_dpi);
    if (is_applying_geometry_) {
        return;
    }
    if (is_open_) {
        RebuildCardsAndThumbnails();
        PaintFlyoutFrame();
    }
}

void ThumbnailPeekFlyout::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_open_) {
        PaintFlyoutFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

std::optional<LRESULT> ThumbnailPeekFlyout::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }

    // Respond to DWM iconic thumbnail & live preview bitmap requests cleanly
    if (msg == WM_DWMSENDICONICTHUMBNAIL || msg == WM_DWMSENDICONICLIVEPREVIEWBITMAP) {
        return 0;
    }

    if (msg == WM_MOUSEMOVE) {
        if (!is_mouse_inside_) {
            is_mouse_inside_ = true;
            if (grace_dismiss_armed_) {
                ::KillTimer(GetHwnd(), kTimerIdGraceDismiss);
                grace_dismiss_armed_ = false;
            }
            if (hover_changed_cb_) {
                hover_changed_cb_(true);
            }
        }
    } else if (msg == WM_MOUSELEAVE) {
        auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        POINT pt{};
        const bool has_cursor = (::GetCursorPos(&pt) != FALSE);
        const PointI screen_pt = has_cursor ? PointI{pt.x, pt.y} : PointI{-32000, -32000};
        ClearCardHoverAndStopLivePeek(false);
        ReconcileHoverWithCursorScreenPoint(screen_pt);
        if (is_open_ && surface_.HasDirtyRegion()) {
            PaintFlyoutFrame();
        }
        if (ui_res.has_value()) {
            return ui_res;
        }
        return 0;
    } else if (msg == WM_KEYDOWN && wparam == VK_ESCAPE) {
        DismissImmediately();
        return 0;
    } else if (msg == WM_TIMER) {
        if (wparam == kTimerIdLivePeekDebounce) {
            TriggerPendingLiveWindowPeek();
            return 0;
        }
        if (wparam == kTimerIdGraceDismiss) {
            ::KillTimer(GetHwnd(), kTimerIdGraceDismiss);
            grace_dismiss_armed_ = false;
            POINT pt{};
            if (::GetCursorPos(&pt)) {
                const PointI screen_pt{pt.x, pt.y};
                if (!IsScreenPointInConnectedRegion(
                        GetWindowBounds(), anchor_button_rect_, screen_pt) &&
                    !IsCursorOnHotSwitchableTaskbarSlot(screen_pt)) {
                    DismissImmediately();
                }
            } else {
                DismissImmediately();
            }
            return 0;
        }
        if (wparam == kTimerIdOutsideWatch && is_open_) {
            const uint32_t input_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
            if ((input_mask & liteshell::uiaccess::AsyncInputBit::kEscape) != 0) {
                DismissImmediately();
                return 0;
            }
            const bool any_mouse_down =
                (input_mask & liteshell::uiaccess::AsyncInputBit::kPrimaryMouseMask) != 0;
            const bool mouse_newly_pressed = any_mouse_down && !outside_watch_mouse_was_down_;
            outside_watch_mouse_was_down_ = any_mouse_down;
            POINT pt{};
            if (::GetCursorPos(&pt)) {
                const PointI screen_pt{pt.x, pt.y};
                if (mouse_newly_pressed) {
                    if (!GetWindowBounds().Contains(screen_pt) &&
                        !anchor_button_rect_.Contains(screen_pt)) {
                        DismissImmediately();
                        return 0;
                    }
                }
                ReconcileHoverWithCursorScreenPoint(screen_pt);
            }
            PollProxyThumbnails();
            return 0;
        }
    }

    if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        ui_res.has_value()) {
        if (is_open_ && surface_.HasDirtyRegion()) {
            PaintFlyoutFrame();
        }
        return ui_res;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

} // namespace liteshell::modules::taskbar
