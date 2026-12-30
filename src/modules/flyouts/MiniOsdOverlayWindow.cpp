#include "os/pch.h"
#include "MiniOsdOverlayWindow.h"

namespace liteshell::modules {

namespace {

constexpr wchar_t kMiniOsdWindowClassName[] = L"LiteShell_MiniOsdOverlayWnd";
constexpr UINT_PTR kAutoHideTimerId = 0x3421;
constexpr UINT_PTR kVSyncAnimationTimerId = 0x3422;

constexpr uint64_t kValueAnimOwnerTag = 0x05D001ULL;
constexpr uint64_t kFadeAnimOwnerTag = 0x05D002ULL;

} // namespace

// ============================================================================
// OsdPillWidget: Renders the Capsule Pill (Numeric Progress or Toast Message)
// ============================================================================

class MiniOsdOverlayWindow::OsdPillWidget : public Widget {
public:
    explicit OsdPillWidget(MiniOsdOverlayWindow* owner)
        : owner_(owner) {
        SetHitTestVisible(false);
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        const RectF local = GetLocalBounds();
        const float radius = owner_->corner_radius_dip_;
        const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
            D2D1::RectF(local.left, local.top, local.right, local.bottom),
            radius,
            radius);
        const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
            D2D1::RectF(local.left + 0.5f, local.top + 0.5f, local.right - 0.5f, local.bottom - 0.5f),
            radius,
            radius);

        const float op = ctx.accumulated_opacity;
        ColorRgba bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated);
        if (owner_->ctx_.themeManager != nullptr) {
            const ResolvedTheme theme = owner_->ctx_.themeManager->GetResolvedTheme();
            bg_col = ThemeManager::ResolveWindowSurfaceTint(
                theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, true);
        }
        bg_col.a *= op;
        if (ID2D1SolidColorBrush* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            ctx.dc->FillRoundedRectangle(outer_rr, bg_brush);
        }

        ColorRgba border_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        if (ID2D1SolidColorBrush* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            ctx.dc->DrawRoundedRectangle(pill_rr, border_brush, 1.0f);
        }

        auto mod_brush = [&](ThemeBrushRole role) -> ID2D1SolidColorBrush* {
            if (op >= 0.999f) {
                return ctx.brushes->GetBrush(role);
            }
            ColorRgba c = ctx.brushes->GetBrushColor(role);
            c.a *= op;
            return ctx.brushes->GetOrCreateSolidBrush(c);
        };

        ID2D1SolidColorBrush* text_primary = mod_brush(ThemeBrushRole::TextPrimary);
        ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::Accent);
        ID2D1SolidColorBrush* track_bg_brush = mod_brush(ThemeBrushRole::BorderSubtle);

        const MiniOsdKind kind = owner_->current_kind_;
        const bool is_toast =
            (kind == MiniOsdKind::ToastSuccess ||
             kind == MiniOsdKind::ToastWarning ||
             kind == MiniOsdKind::ToastError ||
             kind == MiniOsdKind::Workspace);

        if (!is_toast) {
            // Mode A: Numeric Hardware Feedback ([Icon] + [Smooth Progress Bar] + [0~100])
            const RectF icon_rc = RectF::FromXYWH(14.0f, 0.0f, 24.0f, local.Height());
            if (text_primary != nullptr) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    owner_->ResolveCurrentGlyph(),
                    icon_rc,
                    text_primary,
                    17.0f);
            }

            const float bar_left = 46.0f;
            const float num_width = 36.0f;
            const float bar_right = (std::max)(bar_left + 30.0f, local.Width() - num_width - 14.0f);
            const float bar_w = bar_right - bar_left;
            const float bar_h = 4.0f;
            const float bar_y = (local.Height() - bar_h) * 0.5f;

            // Track background
            if (track_bg_brush != nullptr) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(bar_left, bar_y, bar_right, bar_y + bar_h),
                        2.0f,
                        2.0f),
                    track_bg_brush);
            }

            // Smoothly interpolated active fill
            const float norm = (kind == MiniOsdKind::Muted)
                ? 0.0f
                : std::clamp(owner_->displayed_value_percent_ / 100.0f, 0.0f, 1.0f);
            if (norm > 0.005f && accent_brush != nullptr) {
                const float fill_w = (std::max)(bar_h, bar_w * norm);
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(bar_left, bar_y, bar_left + fill_w, bar_y + bar_h),
                        2.0f,
                        2.0f),
                    accent_brush);
            }

            // Right numeric text (0~100)
            if (text_primary != nullptr) {
                const std::wstring val_str = std::format(
                    L"{}",
                    std::clamp(static_cast<int32_t>(std::lround(owner_->displayed_value_percent_)), 0, 100));
                if (auto val_layout = ctx.brushes->CreateTextLayout(
                        val_str, TextFormatRole::BodyStrong, num_width, local.Height(), false)) {
                    val_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(bar_right + 2.0f, 0.0f),
                        val_layout.Get(),
                        text_primary);
                }
            }
        } else {
            // Mode B: Shell Status / Config Syntax Error Toast ([Status Icon] + [Message])
            ThemeBrushRole badge_role = ThemeBrushRole::Warning;
            if (kind == MiniOsdKind::ToastError) {
                badge_role = ThemeBrushRole::Danger;
            } else if (kind == MiniOsdKind::ToastSuccess) {
                badge_role = ThemeBrushRole::Success;
            } else if (kind == MiniOsdKind::Workspace) {
                badge_role = ThemeBrushRole::Accent;
            }
            ID2D1SolidColorBrush* badge_brush = mod_brush(badge_role);
            if (badge_brush == nullptr) {
                badge_brush = text_primary;
            }

            constexpr float kPadX = 16.0f;
            constexpr float kIconW = 20.0f;
            constexpr float kIconGap = 6.0f;
            const float max_text_w = (std::max)(60.0f, local.Width() - kPadX * 2.0f - kIconW - kIconGap);

            Microsoft::WRL::ComPtr<IDWriteTextLayout> msg_layout;
            float text_visual_w = 0.0f;
            if (text_primary != nullptr && !owner_->message_text_.empty()) {
                msg_layout = ctx.brushes->CreateTextLayout(
                    owner_->message_text_,
                    TextFormatRole::Body,
                    max_text_w,
                    local.Height(),
                    true);
                if (msg_layout) {
                    DWRITE_TEXT_METRICS metrics{};
                    if (SUCCEEDED(msg_layout->GetMetrics(&metrics))) {
                        text_visual_w = (std::min)(max_text_w, metrics.widthIncludingTrailingWhitespace);
                    }
                }
            }

            const float content_w = msg_layout ? (kIconW + kIconGap + text_visual_w) : kIconW;
            const float start_x = (std::max)(kPadX, std::floor((local.Width() - content_w) * 0.5f));

            const RectF icon_rc = RectF::FromXYWH(start_x, 0.0f, kIconW, local.Height());
            if (badge_brush != nullptr) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    owner_->ResolveCurrentGlyph(),
                    icon_rc,
                    badge_brush,
                    16.0f);
            }

            if (msg_layout && text_primary != nullptr) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(start_x + kIconW + kIconGap, 0.0f),
                    msg_layout.Get(),
                    text_primary);
            }
        }
    }

private:
    MiniOsdOverlayWindow* owner_ = nullptr;
};

// ============================================================================
// MiniOsdOverlayWindow Implementation
// ============================================================================

MiniOsdOverlayWindow::MiniOsdOverlayWindow() = default;

MiniOsdOverlayWindow::~MiniOsdOverlayWindow() noexcept {
    Shutdown();
}

bool MiniOsdOverlayWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;

    if (ctx_.configCenter != nullptr) {
        const AppConfig app_cfg = ctx_.configCenter->GetConfig();
        SetDefaultTimeouts(app_cfg.flyouts.osd_timeout_ms, app_cfg.flyouts.osd_toast_timeout_ms);
    }

    // Defer HWND, SwapChainSurface, and OsdPillWidget creation until first ShowOsd()!
    return true;
}

bool MiniOsdOverlayWindow::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kMiniOsdWindowClassName;
        params.window_name = L"LiteShell Mini OSD";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT |
                          WS_EX_TOPMOST;
        params.bounds = RectI::FromXYWH(
            0, 0,
            DipToPhysical(kNumericPillWidthDip, kDefaultSystemDpi),
            DipToPhysical(kPillHeightDip, kDefaultSystemDpi));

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

        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);

        widget_host_.SetInvalidateCallback([this](const RectF&) {
            ArmVSyncTimerIfNeeded();
            if (IsValid() && is_osd_visible_) {
                ::InvalidateRect(GetHwnd(), nullptr, FALSE);
            }
        });

        if (!pill_widget_) {
            pill_widget_ = std::make_shared<OsdPillWidget>(this);
        }
        widget_host_.SetRootWidget(pill_widget_);
        widget_host_.UpdateLayout(surface_.GetSizeDip());

        RefreshThemeAndMaterial();
    }
    return true;
}

void MiniOsdOverlayWindow::Shutdown() noexcept {
    DisarmAutoHideTimer();
    DisarmVSyncTimer();
    is_osd_visible_ = false;
    is_fading_out_ = false;
    widget_host_.SetRootWidget(nullptr);
    pill_widget_.reset();
    surface_.Shutdown();
    Destroy();
}

void MiniOsdOverlayWindow::ShowOsd(const ShowMiniOsdEvent& event) {
    if (!EnsureWindowAndSurface()) {
        return;
    }

    const bool was_visible = is_osd_visible_ && !is_fading_out_;
    const MiniOsdKind prev_kind = current_kind_;

    current_kind_ = event.kind;
    target_value_percent_ = std::clamp(event.valuePercent, 0, 100);
    message_text_ = event.messageText;

    const bool is_toast =
        (current_kind_ == MiniOsdKind::ToastSuccess ||
         current_kind_ == MiniOsdKind::ToastWarning ||
         current_kind_ == MiniOsdKind::ToastError ||
         current_kind_ == MiniOsdKind::Workspace);
    if ((current_kind_ == MiniOsdKind::ToastWarning || current_kind_ == MiniOsdKind::ToastError) &&
        message_text_.empty()) {
        message_text_ = std::wstring(Tr(StringId::OsdConfigReloadError));
    }

    // Cancel any ongoing fade-out animation and restore full opacity
    widget_host_.GetAnimations().CancelByOwnerTag(kFadeAnimOwnerTag);
    is_fading_out_ = false;
    if (pill_widget_) {
        pill_widget_->SetOpacity(1.0f);
    }

    // Smoothly interpolate numeric value when already visible in the same numeric domain
    widget_host_.GetAnimations().CancelByOwnerTag(kValueAnimOwnerTag);
    const bool same_numeric_domain =
        was_visible && !is_toast &&
        ((prev_kind == current_kind_) ||
         ((prev_kind == MiniOsdKind::Volume || prev_kind == MiniOsdKind::Muted) &&
          (current_kind_ == MiniOsdKind::Volume || current_kind_ == MiniOsdKind::Muted)));

    if (same_numeric_domain) {
        const float start_val = displayed_value_percent_;
        const float end_val = static_cast<float>(target_value_percent_);
        if (std::abs(end_val - start_val) > 0.25f) {
            widget_host_.GetAnimations().StartPacedFloat(
                start_val,
                end_val,
                90.0f,
                EasingType::EaseOutCubic,
                0.5f,
                [this](float v) {
                    displayed_value_percent_ = v;
                    if (pill_widget_) {
                        pill_widget_->Invalidate();
                    }
                },
                nullptr,
                0.0f,
                kValueAnimOwnerTag);
        } else {
            displayed_value_percent_ = end_val;
        }
    } else {
        displayed_value_percent_ = static_cast<float>(target_value_percent_);
    }

    active_monitor_ = ResolveActiveMonitor();
    uint32_t target_dpi = GetDpi();
    const float desired_w_dip = ComputeDesiredPillWidthDip();
    const RectI bounds_px = ComputePillBoundsPx(active_monitor_, desired_w_dip, target_dpi);

    is_applying_geometry_ = true;
    SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    is_applying_geometry_ = false;

    if (surface_.IsSuspended() || surface_.GetSizePx() != bounds_px.Size() ||
        surface_.GetDpi() != target_dpi) {
        surface_.Resize(bounds_px.Width(), bounds_px.Height(), target_dpi);
        widget_host_.SetDpi(target_dpi);
        widget_host_.UpdateLayout(surface_.GetSizeDip());
    }

    if (pill_widget_) {
        pill_widget_->Invalidate();
    }
    surface_.Invalidate();
    widget_host_.RenderToSurface();

    if (!is_osd_visible_) {
        is_osd_visible_ = true;
        Show(SW_SHOWNOACTIVATE);
    }

    const uint32_t timeout_ms = (event.durationMs > 0)
        ? event.durationMs
        : (is_toast ? default_toast_timeout_ms_ : default_numeric_timeout_ms_);
    ArmAutoHideTimer(timeout_ms);
    ArmVSyncTimerIfNeeded();
}

void MiniOsdOverlayWindow::HideImmediate() noexcept {
    DisarmAutoHideTimer();
    DisarmVSyncTimer();
    widget_host_.GetAnimations().CancelAll();
    is_fading_out_ = false;
    if (is_osd_visible_) {
        is_osd_visible_ = false;
        Hide();
    }
    surface_.SuspendSurfaceResources();
}

void MiniOsdOverlayWindow::StartFadeOutAndDismiss() {
    HideImmediate();
}

void MiniOsdOverlayWindow::RefreshThemeAndMaterial() {
    if (!IsValid() || ctx_.themeManager == nullptr) {
        return;
    }
    const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
    corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 20.0f);
    backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
        GetHwnd(), core::ShellSurfaceKind::Flyout, true);

    if (pill_widget_) {
        pill_widget_->Invalidate();
    }
    if (is_osd_visible_) {
        widget_host_.RenderToSurface();
    }
}

void MiniOsdOverlayWindow::OnDeviceLostRecovered() {
    if (!is_osd_visible_) {
        surface_.SuspendSurfaceResources();
        return;
    }
    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void MiniOsdOverlayWindow::RepositionOnActiveMonitor(uint32_t dpi_override) {
    if (!is_osd_visible_ || !IsValid()) {
        return;
    }
    bool monitor_valid = false;
    if (active_monitor_ != nullptr) {
        if (ctx_.workAreaMgr != nullptr && ctx_.workAreaMgr->FindMonitor(active_monitor_) != nullptr) {
            monitor_valid = true;
        } else {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            monitor_valid = (::GetMonitorInfoW(active_monitor_, &mi) != FALSE);
        }
    }
    if (!monitor_valid) {
        active_monitor_ = ResolveActiveMonitor();
    }
    uint32_t target_dpi = (dpi_override != 0) ? dpi_override : GetDpi();
    const float desired_w_dip = ComputeDesiredPillWidthDip();
    const RectI bounds_px =
        ComputePillBoundsPx(active_monitor_, desired_w_dip, target_dpi, dpi_override);
    is_applying_geometry_ = true;
    SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    is_applying_geometry_ = false;
    if (surface_.GetSizePx() != bounds_px.Size() || surface_.GetDpi() != target_dpi) {
        surface_.Resize(bounds_px.Width(), bounds_px.Height(), target_dpi);
        widget_host_.SetDpi(target_dpi);
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void MiniOsdOverlayWindow::TrimResources() {
    if (!is_osd_visible_) {
        DisarmAutoHideTimer();
        DisarmVSyncTimer();
        surface_.SuspendSurfaceResources();
    }
}

void MiniOsdOverlayWindow::ArmAutoHideTimer(uint32_t duration_ms) noexcept {
    if (!IsValid()) {
        return;
    }
    ::SetTimer(GetHwnd(), kAutoHideTimerId, static_cast<UINT>(duration_ms), nullptr);
    auto_hide_timer_armed_ = true;
}

void MiniOsdOverlayWindow::DisarmAutoHideTimer() noexcept {
    if (auto_hide_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kAutoHideTimerId);
    }
    auto_hide_timer_armed_ = false;
}

void MiniOsdOverlayWindow::ArmVSyncTimerIfNeeded() noexcept {
    if (!IsValid() || !is_osd_visible_) {
        return;
    }
    if (widget_host_.GetAnimations().HasActiveAnimations() && !vsync_timer_armed_) {
        ::SetTimer(GetHwnd(), kVSyncAnimationTimerId, 16, nullptr);
        vsync_timer_armed_ = true;
    }
}

void MiniOsdOverlayWindow::DisarmVSyncTimer() noexcept {
    if (vsync_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kVSyncAnimationTimerId);
    }
    vsync_timer_armed_ = false;
}

float MiniOsdOverlayWindow::ComputeDesiredPillWidthDip() const noexcept {
    if (current_kind_ != MiniOsdKind::ToastSuccess &&
        current_kind_ != MiniOsdKind::ToastWarning &&
        current_kind_ != MiniOsdKind::ToastError &&
        current_kind_ != MiniOsdKind::Workspace) {
        return kNumericPillWidthDip;
    }

    // Matches Mode B layout: 16 DIP left + 20 DIP icon + 6 DIP gap + text + 16 DIP right + 2 DIP slack
    constexpr float kToastChromeWidthDip = 60.0f;
    const float max_text_w = (std::max)(60.0f, kToastMaxWidthDip - kToastChromeWidthDip);

    if (ctx_.brushFontCache != nullptr && !message_text_.empty()) {
        if (auto layout = ctx_.brushFontCache->CreateTextLayout(
                message_text_, TextFormatRole::Body, max_text_w, kPillHeightDip, true)) {
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                const float text_w = std::ceil(metrics.widthIncludingTrailingWhitespace);
                return std::clamp(text_w + kToastChromeWidthDip, kToastMinWidthDip, kToastMaxWidthDip);
            }
        }
    }

    float est_w = 0.0f;
    for (const wchar_t ch : message_text_) {
        if (ch >= 0x2E80) {
            est_w += 14.0f;
        } else if (ch == L'W' || ch == L'M' || ch == L'w' || ch == L'm') {
            est_w += 11.5f;
        } else if (ch == L'i' || ch == L'l' || ch == L'I' || ch == L'1' ||
                   ch == L't' || ch == L'f' || ch == L'r' || ch == L'j' ||
                   ch == L' ' || ch == L'.' || ch == L',' || ch == L'(' || ch == L')') {
            est_w += 4.8f;
        } else if (ch >= L'A' && ch <= L'Z') {
            est_w += 9.2f;
        } else {
            est_w += 7.6f;
        }
    }
    return std::clamp(std::ceil(est_w) + kToastChromeWidthDip, kToastMinWidthDip, kToastMaxWidthDip);
}

HMONITOR MiniOsdOverlayWindow::ResolveActiveMonitor() const noexcept {
    HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd != nullptr && ::IsWindow(fg_hwnd) &&
        ::IsWindowVisible(fg_hwnd) && !::IsIconic(fg_hwnd)) {
        HMONITOR mon = ::MonitorFromWindow(fg_hwnd, MONITOR_DEFAULTTONEAREST);
        if (mon != nullptr) {
            return mon;
        }
    }
    POINT pt{};
    ::GetCursorPos(&pt);
    return ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
}

RectI MiniOsdOverlayWindow::ComputePillBoundsPx(
    HMONITOR target_monitor,
    float pill_width_dip,
    uint32_t& out_dpi,
    uint32_t dpi_override) const noexcept {
    out_dpi = (dpi_override != 0) ? dpi_override : GetDpiForMonitorSafe(target_monitor);

    RectI mon_rect{};
    int32_t expanded_taskbar_top = 0;

    if (ctx_.workAreaMgr != nullptr && target_monitor != nullptr) {
        if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(target_monitor)) {
            mon_rect = mon->monitor_rect;
            if (dpi_override == 0 && mon->dpi > 0) {
                out_dpi = mon->dpi;
            }
            const int32_t work_bottom =
                !mon->work_area_rect.IsEmpty() ? mon->work_area_rect.bottom : mon_rect.bottom;
            if (mon->taskbar_full_rect.IsEmpty()) {
                expanded_taskbar_top = work_bottom;
            } else if (dpi_override != 0 && mon->dpi != out_dpi) {
                expanded_taskbar_top = (std::min)(
                    mon_rect.bottom -
                        DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi),
                    work_bottom);
            } else {
                expanded_taskbar_top = (std::min)(mon->taskbar_full_rect.top, work_bottom);
            }
        }
    }
    if (mon_rect.IsEmpty() && target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            mon_rect = FromWin32Rect(mi.rcMonitor);
            expanded_taskbar_top = mi.rcWork.bottom;
        }
    }
    if (mon_rect.IsEmpty()) {
        mon_rect = RectI{0, 0, 1920, 1080};
        expanded_taskbar_top =
            mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi);
    }

    const int32_t max_mon_w = (std::max)(180, mon_rect.Width() - DipToPhysical(32.0f, out_dpi));
    const int32_t width_px = (std::min)(DipToPhysical(pill_width_dip, out_dpi), max_mon_w);
    const int32_t height_px = DipToPhysical(kPillHeightDip, out_dpi);
    const int32_t gap_px = DipToPhysical(kBottomAboveTaskbarGapDip, out_dpi);

    // Bottom horizontally centered, 24 DIP above expanded taskbar top edge
    const int32_t left_px = mon_rect.left + (mon_rect.Width() - width_px) / 2;
    const int32_t bottom_px = expanded_taskbar_top - gap_px;
    return RectI{left_px, bottom_px - height_px, left_px + width_px, bottom_px};
}

FluentIconGlyph MiniOsdOverlayWindow::ResolveCurrentGlyph() const noexcept {
    switch (current_kind_) {
        case MiniOsdKind::Muted:
            return FluentIconGlyph::VolumeMute;
        case MiniOsdKind::Volume: {
            const int32_t v = static_cast<int32_t>(std::lround(displayed_value_percent_));
            if (v <= 0) return FluentIconGlyph::VolumeMute;
            if (v < 33) return FluentIconGlyph::Volume1;
            if (v < 66) return FluentIconGlyph::Volume2;
            return FluentIconGlyph::Volume3;
        }
        case MiniOsdKind::Brightness:
            return FluentIconGlyph::Brightness;
        case MiniOsdKind::ToastSuccess:
            return FluentIconGlyph::CheckMark;
        case MiniOsdKind::ToastWarning:
            return FluentIconGlyph::Warning;
        case MiniOsdKind::ToastError:
            return FluentIconGlyph::ErrorBadge;
        case MiniOsdKind::Workspace:
            return FluentIconGlyph::TaskView;
        default:
            return FluentIconGlyph::Info;
    }
}

std::optional<LRESULT> MiniOsdOverlayWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST:
            return HTTRANSPARENT;

        case WM_CLOSE:
            HideImmediate();
            return 0;

        case WM_TIMER: {
            if (wparam == kAutoHideTimerId) {
                StartFadeOutAndDismiss();
                return 0;
            }
            if (wparam == kVSyncAnimationTimerId) {
                if (widget_host_.TickVSyncFrame()) {
                    widget_host_.RenderToSurface();
                }
                if (!widget_host_.GetAnimations().HasActiveAnimations()) {
                    DisarmVSyncTimer();
                }
                return 0;
            }
            break;
        }

        default:
            break;
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void MiniOsdOverlayWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    (void)suggested_rect;
    if (is_applying_geometry_) {
        widget_host_.SetDpi(new_dpi);
        return;
    }
    if (is_osd_visible_) {
        RepositionOnActiveMonitor(new_dpi);
    }
}

void MiniOsdOverlayWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_osd_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
