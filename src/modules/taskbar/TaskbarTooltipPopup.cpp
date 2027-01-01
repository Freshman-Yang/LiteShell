#include "os/pch.h"
#include "TaskbarTooltipPopup.h"

#include "core/config/ThemeManager.h"
#include "os/system/UiAccessClient.h"

namespace liteshell::modules::taskbar {

namespace {

inline constexpr wchar_t kTaskbarTooltipWindowClass[] = L"LiteShell_TaskbarTooltipWnd";
inline constexpr UINT_PTR kTimerIdShowDelay = 0x3401;
inline constexpr UINT_PTR kTimerIdFadeTick = 0x3402;

[[nodiscard]] constexpr float EaseOutCubic01(float t) noexcept {
    const float clamped = (t < 0.0f) ? 0.0f : ((t > 1.0f) ? 1.0f : t);
    const float inv = 1.0f - clamped;
    return 1.0f - inv * inv * inv;
}

} // namespace

TaskbarTooltipPopup::TaskbarTooltipPopup() = default;

TaskbarTooltipPopup::~TaskbarTooltipPopup() noexcept {
    Shutdown();
}

bool TaskbarTooltipPopup::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;

    if (ctx_.eventBus) {
        dismiss_all_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent&) {
                DismissImmediately();
            });

        flyout_vis_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
            [this](const events::FlyoutVisibilityChangedEvent& ev) {
                if (ev.isVisible) {
                    DismissImmediately();
                } else {
                    SuppressAtCurrentCursor();
                }
            });
    }
    return true;
}

bool TaskbarTooltipPopup::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }
    if (!ctx_.renderEngine || !ctx_.brushFontCache) {
        return false;
    }

    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kTaskbarTooltipWindowClass;
        params.window_name = L"";
        params.style = WS_POPUP;
        params.ex_style =
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
        params.bounds = RectI{0, 0, 120, 32};

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 120, 32, GetDpi())) {
            Destroy();
            return false;
        }
        ApplyThemeAndMaterial();
    }
    return true;
}

void TaskbarTooltipPopup::Shutdown() noexcept {
    DismissImmediately();
    suppressed_anchor_rect_ = {};
    suppress_next_hover_at_cursor_ = false;
    dismiss_all_sub_.Reset();
    flyout_vis_sub_.Reset();
    surface_.Shutdown();
    Destroy();
    ctx_ = {};
}

void TaskbarTooltipPopup::UpdateHoverTarget(const TaskbarHoverTooltipTarget& target) {
    if (!target.IsValid()) {
        POINT cursor_pt{};
        const bool has_cursor = (::GetCursorPos(&cursor_pt) != FALSE);
        const bool mouse_btn_down =
            (os::uiaccess::QueryAsyncInputMaskWithFallback() &
             (liteshell::uiaccess::AsyncInputBit::kLButton |
              liteshell::uiaccess::AsyncInputBit::kRButton)) != 0;
        if (current_target_.IsValid() && has_cursor && mouse_btn_down &&
            current_target_.anchor_screen_rect.Contains(PointI{cursor_pt.x, cursor_pt.y})) {
            suppressed_anchor_rect_ = current_target_.anchor_screen_rect;
        } else if (has_cursor) {
            const PointI pt{cursor_pt.x, cursor_pt.y};
            if (!suppressed_anchor_rect_.IsEmpty() && !suppressed_anchor_rect_.Contains(pt)) {
                suppressed_anchor_rect_ = {};
            }
            if (suppress_next_hover_at_cursor_ &&
                (std::abs(pt.x - suppress_cursor_pt_.x) > 4 ||
                 std::abs(pt.y - suppress_cursor_pt_.y) > 4)) {
                suppress_next_hover_at_cursor_ = false;
            }
        } else {
            suppressed_anchor_rect_ = {};
            suppress_next_hover_at_cursor_ = false;
        }
        DismissImmediately();
        return;
    }

    if (suppress_next_hover_at_cursor_) {
        suppress_next_hover_at_cursor_ = false;
        if (target.anchor_screen_rect.Contains(suppress_cursor_pt_)) {
            suppressed_anchor_rect_ = target.anchor_screen_rect;
            DismissImmediately();
            return;
        }
    }

    if (!suppressed_anchor_rect_.IsEmpty()) {
        if (target.anchor_screen_rect == suppressed_anchor_rect_) {
            return;
        }
        suppressed_anchor_rect_ = {};
    }

    if (current_target_.text == target.text &&
        current_target_.anchor_screen_rect == target.anchor_screen_rect &&
        (is_pending_ || is_visible_)) {
        if (is_pending_ && IsValid()) {
            // Re-arm debounce timer while the cursor is actively sliding inside the same target
            ::SetTimer(GetHwnd(), kTimerIdShowDelay, kShowDelayMs, nullptr);
        }
        return;
    }

    const bool was_already_visible = is_visible_;
    current_target_ = target;

    if (!EnsureWindowAndSurface()) {
        return;
    }

    if (was_already_visible && IsVisible()) {
        Hide();
    }

    is_pending_ = true;
    is_visible_ = false;
    opacity_ = 0.0f;
    ::KillTimer(GetHwnd(), kTimerIdFadeTick);
    ::SetTimer(
        GetHwnd(),
        kTimerIdShowDelay,
        was_already_visible ? kHotSwitchDelayMs : kShowDelayMs,
        nullptr);
}

void TaskbarTooltipPopup::RefreshTextIfVisible(std::wstring new_text) {
    if (new_text.empty()) {
        DismissImmediately();
        return;
    }
    if (!is_visible_ && !is_pending_) {
        return;
    }
    if (current_target_.text == new_text) {
        return;
    }
    current_target_.text = std::move(new_text);
    if (is_visible_ && IsValid()) {
        MeasureAndPositionPopup();
        PaintTooltipFrame();
    }
}

void TaskbarTooltipPopup::DismissImmediately() noexcept {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdShowDelay);
        ::KillTimer(GetHwnd(), kTimerIdFadeTick);
        if (IsVisible()) {
            Hide();
        }
    }
    surface_.SuspendSurfaceResources();
    is_pending_ = false;
    is_visible_ = false;
    opacity_ = 0.0f;
    current_target_ = {};
}

void TaskbarTooltipPopup::SuppressAtCurrentCursor() noexcept {
    DismissImmediately();
    POINT cursor_pt{};
    if (::GetCursorPos(&cursor_pt) != FALSE) {
        suppress_next_hover_at_cursor_ = true;
        suppress_cursor_pt_ = PointI{cursor_pt.x, cursor_pt.y};
    }
}

void TaskbarTooltipPopup::ShowResolvedTooltipNow() {
    if (!current_target_.IsValid() || !EnsureWindowAndSurface()) {
        return;
    }

    POINT cursor_pt{};
    if (::GetCursorPos(&cursor_pt)) {
        const RectI anchor_band{
            current_target_.anchor_screen_rect.left - 4,
            current_target_.anchor_screen_rect.top - 4,
            current_target_.anchor_screen_rect.right + 4,
            current_target_.anchor_screen_rect.bottom + 4,
        };
        if (!anchor_band.Contains(PointI{cursor_pt.x, cursor_pt.y})) {
            DismissImmediately();
            return;
        }
    }

    is_pending_ = false;
    is_visible_ = true;
    opacity_ = 0.08f;
    last_painted_alpha_byte_ = -1;
    fade_start_tick_ms_ = ::GetTickCount64();

    MeasureAndPositionPopup();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST);
    PaintTooltipFrame();

    ::SetTimer(GetHwnd(), kTimerIdFadeTick, 16, nullptr);
}

void TaskbarTooltipPopup::MeasureAndPositionPopup() {
    if (!IsValid() || !ctx_.brushFontCache || !current_target_.IsValid()) {
        return;
    }

    const HMONITOR mon =
        (current_target_.monitor != nullptr)
            ? current_target_.monitor
            : ::MonitorFromPoint(
                  POINT{current_target_.anchor_screen_rect.Center().x,
                        current_target_.anchor_screen_rect.top},
                  MONITOR_DEFAULTTOPRIMARY);
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(mon);

    float text_w_dip = static_cast<float>(current_target_.text.size()) * 7.5f;
    float text_h_dip = 16.0f;

    if (auto layout = ctx_.brushFontCache->CreateTextLayout(
            current_target_.text,
            core::TextFormatRole::Caption,
            kMaxWidthDip,
            320.0f,
            false)) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) {
            text_w_dip = std::ceil(metrics.widthIncludingTrailingWhitespace);
            text_h_dip = std::ceil(metrics.height);
        }
    }

    const float box_w_dip = (std::max)(36.0f, text_w_dip + kPadXDip * 2.0f);
    const float box_h_dip = (std::max)(26.0f, text_h_dip + kPadYDip * 2.0f);

    const int32_t w_px = (std::max)(36, DipToPhysical(box_w_dip, dpi));
    const int32_t h_px = (std::max)(26, DipToPhysical(box_h_dip, dpi));
    const int32_t gap_px = DipToPhysical(kGapAboveAnchorDip, dpi);

    int32_t x_px = current_target_.anchor_screen_rect.Center().x - w_px / 2;
    int32_t y_px = current_target_.anchor_screen_rect.top - gap_px - h_px;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
        const int32_t margin_px = DipToPhysical(6.0f, dpi);
        const int32_t min_x = static_cast<int32_t>(mi.rcMonitor.left) + margin_px;
        const int32_t max_x =
            (std::max)(min_x, static_cast<int32_t>(mi.rcMonitor.right) - w_px - margin_px);
        x_px = std::clamp(x_px, min_x, max_x);
        if (y_px < static_cast<int32_t>(mi.rcMonitor.top) + margin_px) {
            y_px = static_cast<int32_t>(mi.rcMonitor.top) + margin_px;
        }
    }

    const RectI bounds = RectI::FromXYWH(x_px, y_px, w_px, h_px);
    is_applying_geometry_ = true;
    SetBounds(bounds, SWP_NOACTIVATE | (is_visible_ ? SWP_SHOWWINDOW : 0));
    is_applying_geometry_ = false;
    surface_.Resize(w_px, h_px, dpi);
}

void TaskbarTooltipPopup::TickFadeAnimation() {
    if (!is_visible_ || !IsValid()) {
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kTimerIdFadeTick);
        }
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    const float elapsed = (now_ms >= fade_start_tick_ms_)
                              ? static_cast<float>(now_ms - fade_start_tick_ms_)
                              : kFadeInDurationMs;
    const float t = (kFadeInDurationMs > 0.0f) ? (elapsed / kFadeInDurationMs) : 1.0f;
    opacity_ = EaseOutCubic01(t);

    if (t >= 1.0f) {
        opacity_ = 1.0f;
        ::KillTimer(GetHwnd(), kTimerIdFadeTick);
    }
    const int32_t alpha_byte = static_cast<int32_t>(
        std::lround(std::clamp(opacity_, 0.0f, 1.0f) * 255.0f));
    if (alpha_byte != last_painted_alpha_byte_) {
        PaintTooltipFrame();
    }
}

void TaskbarTooltipPopup::PaintTooltipFrame() {
    if (!IsValid() || !is_visible_ || !surface_.IsValid() || !ctx_.brushFontCache) {
        return;
    }

    if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
        return;
    }

    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    const SizeF size_dip = surface_.GetSizeDip();
    const float op = std::clamp(opacity_, 0.0f, 1.0f);
    last_painted_alpha_byte_ = static_cast<int32_t>(std::lround(op * 255.0f));

    float corner_radius = kCornerRadiusDip;
    ColorRgba bg_col = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::BgElevated);
    if (ctx_.themeManager) {
        const auto theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
            theme, core::ShellSurfaceKind::Flyout, backdrop_active_, true);
        bg_col.a = (std::max)(bg_col.a, 0.88f);
    } else {
        bg_col.a = 0.94f;
    }
    bg_col.a *= op;

    const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
        D2D1::RectF(0.0f, 0.0f, size_dip.width, size_dip.height),
        corner_radius,
        corner_radius);
    if (auto* bg_br = ctx_.brushFontCache->GetOrCreateSolidBrush(bg_col)) {
        dc->FillRoundedRectangle(outer_rr, bg_br);
    }

    const float px_half = 0.5f / surface_.GetScaleFactor();
    const float px_stroke = 1.0f / surface_.GetScaleFactor();
    ColorRgba border_col = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
    border_col.a *= op;
    if (auto* border_br = ctx_.brushFontCache->GetOrCreateSolidBrush(border_col)) {
        const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
            D2D1::RectF(
                px_half,
                px_half,
                size_dip.width - px_half,
                size_dip.height - px_half),
            corner_radius,
            corner_radius);
        dc->DrawRoundedRectangle(border_rr, border_br, px_stroke);
    }

    const float text_w = (std::max)(1.0f, size_dip.width - kPadXDip * 2.0f);
    const float text_h = (std::max)(1.0f, size_dip.height - kPadYDip * 2.0f);
    if (auto layout = ctx_.brushFontCache->CreateTextLayout(
            current_target_.text,
            core::TextFormatRole::Caption,
            text_w,
            text_h,
            false)) {
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ColorRgba txt_col =
            ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::TextPrimary).WithAlpha(op);
        if (auto* txt_br = ctx_.brushFontCache->GetOrCreateSolidBrush(txt_col)) {
            dc->DrawTextLayout(
                D2D1::Point2F(kPadXDip, kPadYDip),
                layout.Get(),
                txt_br,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }

    (void)surface_.EndDrawAndPresent(false);
}

void TaskbarTooltipPopup::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    if (ctx_.themeManager) {
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Flyout,
            true /* 8 DIP rounded corners */);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (is_visible_) {
        PaintTooltipFrame();
    }
}

void TaskbarTooltipPopup::OnDeviceLostRecovered() {
    if (surface_.IsValid() && surface_.RecreateSurfaceResources() && is_visible_) {
        PaintTooltipFrame();
    }
}

void TaskbarTooltipPopup::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    (void)new_dpi;
    (void)suggested_rect;
    if (is_applying_geometry_) {
        return;
    }
    if (is_visible_) {
        MeasureAndPositionPopup();
        PaintTooltipFrame();
    }
}

void TaskbarTooltipPopup::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_visible_) {
        PaintTooltipFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

std::optional<LRESULT> TaskbarTooltipPopup::HandleMessage(
    UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    if (msg == WM_TIMER) {
        if (wparam == kTimerIdShowDelay) {
            ::KillTimer(GetHwnd(), kTimerIdShowDelay);
            if (is_pending_) {
                ShowResolvedTooltipNow();
            }
            return 0;
        }
        if (wparam == kTimerIdFadeTick) {
            TickFadeAnimation();
            return 0;
        }
    }
    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

} // namespace liteshell::modules::taskbar
