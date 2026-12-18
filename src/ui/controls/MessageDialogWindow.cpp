#include "os/pch.h"
#include "ui/controls/MessageDialogWindow.h"
#include "ui/controls/ItemCheckboxPainter.h"
#include "os/window/Win32Window.h"
#include "core/render/SwapChainSurface.h"
#include "common/I18n.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace liteshell::ui {

namespace {

constexpr wchar_t kMessageDialogWindowClassName[] = L"LiteShell_MessageDialogWnd";

constexpr float kDefaultDialogWidthDip = 424.0f;
constexpr float kWideDialogWidthDip = 460.0f;
constexpr float kMinDialogWidthDip = 320.0f;
constexpr float kOuterPadXDip = 24.0f;
constexpr float kTopPadDip = 20.0f;
constexpr float kContentBottomPadDip = 20.0f;
constexpr float kFooterHeightDip = 64.0f;

constexpr float kToneBadgeSizeDip = 32.0f;
constexpr float kToneBadgeRadiusDip = 8.0f;
constexpr float kTitleIconGapDip = 12.0f;
constexpr float kCloseBtnSizeDip = 30.0f;
constexpr float kCloseBtnInsetDip = 10.0f;

constexpr float kSectionGapDip = 12.0f;
constexpr float kSubtitleGapDip = 8.0f;
constexpr float kDetailPadXDip = 12.0f;
constexpr float kDetailPadYDip = 10.0f;
constexpr float kDetailCornerRadiusDip = 6.0f;
constexpr float kMaxBodyHeightDip = 260.0f;
constexpr float kMaxDetailHeightDip = 168.0f;

constexpr float kCheckboxRowHeightDip = 24.0f;
constexpr float kCheckboxBoxSizeDip = 16.0f;
constexpr float kCheckboxLabelGapDip = 8.0f;

constexpr float kButtonHeightDip = 32.0f;
constexpr float kButtonCornerRadiusDip = 5.0f;
constexpr float kButtonGapDip = 8.0f;
constexpr float kButtonPadXDip = 18.0f;
constexpr float kButtonMinWidthDip = 88.0f;
constexpr float kButtonMinWidthTwoDip = 96.0f;

struct SharedDialogState {
    std::mutex mutex;
    MessageDialogServices services{};
    bool shutting_down = false;
    std::vector<HWND> active_hwnds;
};

[[nodiscard]] SharedDialogState& GetSharedState() {
    static SharedDialogState state;
    return state;
}

[[nodiscard]] bool IsSharedAvailable(MessageDialogServices& out_services) noexcept {
    auto& st = GetSharedState();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.shutting_down ||
        st.services.render_engine == nullptr ||
        st.services.brush_cache == nullptr ||
        st.services.theme_manager == nullptr) {
        return false;
    }
    out_services = st.services;
    return true;
}

void RegisterActiveDialogHwnd(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    auto& st = GetSharedState();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.active_hwnds.push_back(hwnd);
}

void UnregisterActiveDialogHwnd(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    auto& st = GetSharedState();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::erase(st.active_hwnds, hwnd);
}

[[nodiscard]] ColorRgba ResolveHighContrastForeground(const ColorRgba& bg) noexcept {
    const float lum = 0.2126f * bg.r + 0.7152f * bg.g + 0.0722f * bg.b;
    return (lum > 0.60f) ? ColorRgba{0.08f, 0.08f, 0.08f, 1.0f}
                         : ColorRgba{1.0f, 1.0f, 1.0f, 1.0f};
}

[[nodiscard]] ColorRgba AdjustBrightness(const ColorRgba& c, float delta) noexcept {
    return ColorRgba{
        std::clamp(c.r + delta, 0.0f, 1.0f),
        std::clamp(c.g + delta, 0.0f, 1.0f),
        std::clamp(c.b + delta, 0.0f, 1.0f),
        c.a,
    };
}

[[nodiscard]] core::FluentIconGlyph ResolveToneGlyph(
    MessageDialogTone tone,
    core::FluentIconGlyph custom_icon) noexcept {
    if (custom_icon != core::FluentIconGlyph::None) {
        return custom_icon;
    }
    switch (tone) {
        case MessageDialogTone::Warning:
            return core::FluentIconGlyph::Warning;
        case MessageDialogTone::Danger:
            return core::FluentIconGlyph::ErrorBadge;
        case MessageDialogTone::Question:
        case MessageDialogTone::Info:
        default:
            return core::FluentIconGlyph::Info;
    }
}

[[nodiscard]] MessageDialogResult RunNativeFallback(const MessageDialogRequest& req) {
    UINT flags = MB_SETFOREGROUND;
    switch (req.tone) {
        case MessageDialogTone::Warning:
            flags |= MB_ICONWARNING;
            break;
        case MessageDialogTone::Danger:
            flags |= MB_ICONERROR;
            break;
        case MessageDialogTone::Question:
            flags |= MB_ICONQUESTION;
            break;
        case MessageDialogTone::Info:
        default:
            flags |= MB_ICONINFORMATION;
            break;
    }

    const size_t btn_count = req.buttons.size();
    if (btn_count >= 3) {
        flags |= MB_YESNOCANCEL;
    } else if (btn_count == 2) {
        flags |= MB_YESNO;
        if (req.default_button_id == req.buttons[1].id) {
            flags |= MB_DEFBUTTON2;
        }
    } else {
        flags |= MB_OK;
    }

    std::wstring body;
    if (!req.subtitle.empty()) {
        body += req.subtitle;
        body += L"\n\n";
    }
    body += req.message;
    if (!req.detail_box.empty()) {
        body += L"\n\n";
        body += req.detail_box;
    }

    const HWND parent = (req.owner_hwnd != nullptr && ::IsWindow(req.owner_hwnd) != FALSE)
                            ? req.owner_hwnd
                            : nullptr;
    const int mb = ::MessageBoxW(parent, body.c_str(), req.title.c_str(), flags);

    MessageDialogResult res{};
    res.checkbox_checked = req.checkbox_initial;
    if (btn_count >= 3) {
        if (mb == IDYES) res.button_id = req.buttons[0].id;
        else if (mb == IDNO) res.button_id = req.buttons[1].id;
        else res.button_id = req.buttons[2].id;
    } else if (btn_count == 2) {
        res.button_id = (mb == IDYES) ? req.buttons[0].id : req.buttons[1].id;
    } else if (btn_count == 1) {
        res.button_id = req.buttons[0].id;
    } else {
        res.button_id = req.cancel_button_id;
    }
    return res;
}

class ScopedOwnerDisable {
public:
    explicit ScopedOwnerDisable(HWND owner) noexcept {
        if (owner == nullptr || ::IsWindow(owner) == FALSE || ::IsWindowVisible(owner) == FALSE) {
            return;
        }
        // Only disable a visible, top-level enabled owner window belonging to the current UI thread,
        // and never disable the shell taskbar window.
        if (::GetWindowThreadProcessId(owner, nullptr) != ::GetCurrentThreadId()) {
            return;
        }
        if (os::Win32Window::IsTaskbarWindowHandle(owner)) {
            return;
        }
        if (::IsWindowEnabled(owner) != FALSE) {
            owner_ = owner;
            ::EnableWindow(owner_, FALSE);
        }
    }

    ~ScopedOwnerDisable() noexcept {
        Restore();
    }

    void Restore() noexcept {
        if (owner_ != nullptr) {
            if (::IsWindow(owner_) != FALSE) {
                ::EnableWindow(owner_, TRUE);
            }
            owner_ = nullptr;
        }
    }

    ScopedOwnerDisable(const ScopedOwnerDisable&) = delete;
    ScopedOwnerDisable& operator=(const ScopedOwnerDisable&) = delete;

private:
    HWND owner_ = nullptr;
};

class ModalDialogInstance final : public os::Win32Window {
public:
    ModalDialogInstance(const MessageDialogServices& services, MessageDialogRequest request)
        : services_(services), req_(std::move(request)) {
        if (req_.buttons.empty()) {
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            req_.buttons.push_back(MessageDialogButton{
                IDOK,
                is_en ? L"OK" : std::wstring(ZhUiC(L"确定")),
                MessageDialogButtonStyle::Primary,
            });
            req_.default_button_id = IDOK;
            req_.cancel_button_id = IDOK;
        }
        checkbox_checked_ = req_.checkbox_initial;

        // Resolve initial focused button index from default_button_id
        focused_slot_ = ResolveButtonSlotById(req_.default_button_id);
        if (focused_slot_ < 0 && !req_.buttons.empty()) {
            focused_slot_ = static_cast<int>(req_.buttons.size()) - 1;
        }
    }

    ~ModalDialogInstance() noexcept override {
        CleanupWindowAndSurface();
    }

    [[nodiscard]] bool CreateAndShow() {
        HMONITOR target_monitor = ResolveTargetMonitor();
        const uint32_t target_dpi = GetDpiForMonitorSafe(target_monitor);

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT work_rc{0, 0, 1920, 1080};
        if (target_monitor != nullptr && ::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            work_rc = mi.rcWork;
        }

        const float work_w_dip = PhysicalToDip(work_rc.right - work_rc.left, target_dpi);
        const float work_h_dip = PhysicalToDip(work_rc.bottom - work_rc.top, target_dpi);

        float preferred_w = (req_.buttons.size() >= 3 || !req_.detail_box.empty())
                                ? kWideDialogWidthDip
                                : kDefaultDialogWidthDip;
        dialog_width_dip_ = std::clamp(preferred_w, kMinDialogWidthDip, (std::max)(kMinDialogWidthDip, work_w_dip - 48.0f));

        BuildTextLayoutsAndGeometry();
        dialog_height_dip_ = (std::min)(dialog_height_dip_, (std::max)(180.0f, work_h_dip - 48.0f));

        const int32_t w_px = DipToPhysical(dialog_width_dip_, target_dpi);
        const int32_t h_px = DipToPhysical(dialog_height_dip_, target_dpi);
        const RectI bounds_px = ComputeCenteredBoundsPx(work_rc, w_px, h_px, target_dpi);

        HWND valid_owner = nullptr;
        if (req_.owner_hwnd != nullptr &&
            ::IsWindow(req_.owner_hwnd) != FALSE &&
            ::IsWindowVisible(req_.owner_hwnd) != FALSE &&
            ::IsIconic(req_.owner_hwnd) == FALSE &&
            ::GetWindowThreadProcessId(req_.owner_hwnd, nullptr) == ::GetCurrentThreadId()) {
            valid_owner = req_.owner_hwnd;
        }

        WindowCreateParams params{};
        params.class_name = kMessageDialogWindowClassName;
        params.window_name = req_.title.empty() ? L"LiteShell" : req_.title;
        params.style = WS_POPUP | WS_CLIPCHILDREN;
        params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        params.bounds = bounds_px;
        params.parent = valid_owner;

        if (!Create(params)) {
            return false;
        }

        RegisterActiveDialogHwnd(GetHwnd());
        (void)SetCornerPreference(os::WindowCornerMode::Round);

        if (services_.theme_manager != nullptr) {
            const core::ResolvedTheme theme = services_.theme_manager->GetResolvedTheme();
            corner_radius_dip_ = (std::max)(8.0f, theme.corner_radius_dip);
            backdrop_active_ = services_.theme_manager->ApplyWindowMaterial(
                GetHwnd(),
                core::ShellSurfaceKind::Flyout,
                /*apply_rounded_corners=*/true,
                /*extend_glass_frame=*/true);
        }

        const SizeI client_px = GetClientSizePx();
        if (!surface_.Initialize(
                services_.render_engine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                GetDpi())) {
            CleanupWindowAndSurface();
            return false;
        }

        // Render initial frame before showing to guarantee zero flash.
        RenderFrame();

        Show(SW_SHOW);
        (void)ForceActivateWindow();
        ::SetFocus(GetHwnd());
        return true;
    }

    [[nodiscard]] bool IsFinished() const noexcept { return finished_; }

    void CancelImmediate() noexcept {
        if (!finished_) {
            result_.button_id = req_.cancel_button_id;
            result_.checkbox_checked = checkbox_checked_;
            finished_ = true;
        }
    }

    [[nodiscard]] MessageDialogResult GetResult() const noexcept { return result_; }

    void CleanupWindowAndSurface() noexcept {
        if (IsValid()) {
            UnregisterActiveDialogHwnd(GetHwnd());
        }
        title_layout_.Reset();
        subtitle_layout_.Reset();
        body_layout_.Reset();
        detail_layout_.Reset();
        checkbox_layout_.Reset();
        button_layouts_.clear();
        surface_.Shutdown();
        Destroy();
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        switch (msg) {
            case WM_NCLBUTTONDBLCLK:
                // Never maximize a modal popup when double-clicking its caption area.
                return 0;

            case WM_NCHITTEST: {
                const POINT screen_pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                POINT client_pt = screen_pt;
                ::ScreenToClient(GetHwnd(), &client_pt);
                const PointF dip{PxToDip(client_pt.x), PxToDip(client_pt.y)};
                if (HitTestInteractive(dip).kind != HitKind::None) {
                    return HTCLIENT;
                }
                return HTCAPTION;
            }

            case WM_SETCURSOR: {
                if (LOWORD(lparam) == HTCLIENT) {
                    POINT pt{};
                    if (::GetCursorPos(&pt) != FALSE) {
                        ::ScreenToClient(GetHwnd(), &pt);
                        const PointF dip{PxToDip(pt.x), PxToDip(pt.y)};
                        const bool is_interactive = (HitTestInteractive(dip).kind != HitKind::None);
                        ::SetCursor(::LoadCursorW(nullptr, is_interactive ? IDC_HAND : IDC_ARROW));
                        return TRUE;
                    }
                }
                break;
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
                const PointF dip{PxToDip(GET_X_LPARAM(lparam)), PxToDip(GET_Y_LPARAM(lparam))};
                const HitTarget hit = HitTestInteractive(dip);
                if (hit != hovered_) {
                    hovered_ = hit;
                    RequestRepaint();
                }
                return 0;
            }

            case WM_MOUSELEAVE: {
                tracking_mouse_leave_ = false;
                if (hovered_.kind != HitKind::None) {
                    hovered_ = {};
                    RequestRepaint();
                }
                return 0;
            }

            case WM_LBUTTONDOWN: {
                const PointF dip{PxToDip(GET_X_LPARAM(lparam)), PxToDip(GET_Y_LPARAM(lparam))};
                const HitTarget hit = HitTestInteractive(dip);
                if (hit.kind != HitKind::None) {
                    pressed_ = hit;
                    hovered_ = hit;
                    ::SetCapture(GetHwnd());
                    RequestRepaint();
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                // Snapshot & clear pressed state BEFORE ::ReleaseCapture(), because ReleaseCapture()
                // synchronously dispatches WM_CAPTURECHANGED which clears pressed_.
                const HitTarget prev_pressed = pressed_;
                pressed_ = {};
                if (::GetCapture() == GetHwnd()) {
                    ::ReleaseCapture();
                }

                const PointF dip{PxToDip(GET_X_LPARAM(lparam)), PxToDip(GET_Y_LPARAM(lparam))};
                const HitTarget hit = HitTestInteractive(dip);
                hovered_ = hit;

                if (prev_pressed.kind != HitKind::None && prev_pressed == hit) {
                    ActivateHitTarget(hit);
                } else {
                    RequestRepaint();
                }
                return 0;
            }

            case WM_CAPTURECHANGED: {
                if (pressed_.kind != HitKind::None) {
                    pressed_ = {};
                    RequestRepaint();
                }
                return 0;
            }

            case WM_KEYDOWN: {
                HandleKeyDown(static_cast<UINT>(wparam));
                return 0;
            }

            case WM_ACTIVATE: {
                is_window_active_ = (LOWORD(wparam) != WA_INACTIVE);
                RequestRepaint();
                return 0;
            }

            case WM_CLOSE: {
                FinishWithButton(req_.cancel_button_id);
                return 0;
            }

            default:
                break;
        }
        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override {
        const int32_t w_px = DipToPhysical(dialog_width_dip_, new_dpi);
        const int32_t h_px = DipToPhysical(dialog_height_dip_, new_dpi);
        const RectI new_bounds = RectI::FromXYWH(suggested_rect.left, suggested_rect.top, w_px, h_px);
        SetBounds(new_bounds, SWP_NOZORDER | SWP_NOACTIVATE);
        if (surface_.IsValid()) {
            const SizeI client_px = GetClientSizePx();
            (void)surface_.Resize((std::max)(1, client_px.width), (std::max)(1, client_px.height), new_dpi);
        }
        RequestRepaint();
    }

    void OnPaint() override {
        PAINTSTRUCT ps{};
        ::BeginPaint(GetHwnd(), &ps);
        RenderFrame();
        ::EndPaint(GetHwnd(), &ps);
    }

private:
    enum class HitKind : uint8_t {
        None = 0,
        CloseButton,
        Checkbox,
        ActionButton,
    };

    struct HitTarget {
        HitKind kind = HitKind::None;
        int index = -1;

        bool operator==(const HitTarget&) const noexcept = default;
    };

    [[nodiscard]] HMONITOR ResolveTargetMonitor() const noexcept {
        if (req_.owner_hwnd != nullptr && ::IsWindow(req_.owner_hwnd) != FALSE) {
            if (HMONITOR mon = ::MonitorFromWindow(req_.owner_hwnd, MONITOR_DEFAULTTONEAREST)) {
                return mon;
            }
        }
        POINT cursor_pt{};
        if (::GetCursorPos(&cursor_pt) != FALSE) {
            if (HMONITOR mon = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST)) {
                return mon;
            }
        }
        return ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }

    [[nodiscard]] RectI ComputeCenteredBoundsPx(
        const RECT& work_rc,
        int32_t width_px,
        int32_t height_px,
        uint32_t dpi) const noexcept {
        RECT anchor_rc = work_rc;
        if (req_.owner_hwnd != nullptr &&
            ::IsWindow(req_.owner_hwnd) != FALSE &&
            ::IsWindowVisible(req_.owner_hwnd) != FALSE &&
            ::IsIconic(req_.owner_hwnd) == FALSE) {
            RECT owner_rc{};
            if (::GetWindowRect(req_.owner_hwnd, &owner_rc) != FALSE &&
                (owner_rc.right - owner_rc.left) >= 120 &&
                (owner_rc.bottom - owner_rc.top) >= 80) {
                anchor_rc = owner_rc;
            }
        }

        const int32_t margin_px = DipToPhysical(16.0f, dpi);
        int32_t x = anchor_rc.left + ((anchor_rc.right - anchor_rc.left) - width_px) / 2;
        int32_t y = anchor_rc.top + ((anchor_rc.bottom - anchor_rc.top) - height_px) / 2;

        const int32_t min_x = work_rc.left + margin_px;
        const int32_t max_x = (std::max)(min_x, static_cast<int32_t>(work_rc.right) - width_px - margin_px);
        const int32_t min_y = work_rc.top + margin_px;
        const int32_t max_y = (std::max)(min_y, static_cast<int32_t>(work_rc.bottom) - height_px - margin_px);

        x = std::clamp(x, min_x, max_x);
        y = std::clamp(y, min_y, max_y);
        return RectI::FromXYWH(x, y, width_px, height_px);
    }

    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> MakeWrappedLayout(
        std::wstring_view text,
        core::TextFormatRole role,
        float max_width_dip,
        float max_height_dip,
        bool emergency_break,
        bool ellipsis_trim,
        float* out_measured_height_dip) const {
        if (out_measured_height_dip != nullptr) {
            *out_measured_height_dip = 0.0f;
        }
        if (text.empty() || services_.brush_cache == nullptr) {
            return nullptr;
        }

        auto layout = services_.brush_cache->CreateTextLayout(
            text,
            role,
            (std::max)(16.0f, max_width_dip),
            (std::max)(16.0f, max_height_dip),
            ellipsis_trim);
        if (!layout) {
            return nullptr;
        }

        (void)layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        (void)layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        (void)layout->SetWordWrapping(
            emergency_break ? DWRITE_WORD_WRAPPING_EMERGENCY_BREAK : DWRITE_WORD_WRAPPING_WRAP);

        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)) && out_measured_height_dip != nullptr) {
            *out_measured_height_dip = (std::min)(max_height_dip, std::ceil(metrics.height));
        }
        return layout;
    }

    void BuildTextLayoutsAndGeometry() {
        const float content_left = kOuterPadXDip;
        const float content_right = dialog_width_dip_ - kOuterPadXDip;
        const float content_width = (std::max)(120.0f, content_right - content_left);

        // Close button at top-right
        close_btn_rect_ = RectF::FromXYWH(
            dialog_width_dip_ - kCloseBtnInsetDip - kCloseBtnSizeDip,
            kCloseBtnInsetDip,
            kCloseBtnSizeDip,
            kCloseBtnSizeDip);

        // Header: Tone badge + Title
        float cur_y = kTopPadDip;
        tone_badge_rect_ = RectF::FromXYWH(content_left, cur_y, kToneBadgeSizeDip, kToneBadgeSizeDip);

        const float title_left = tone_badge_rect_.right + kTitleIconGapDip;
        const float title_right = close_btn_rect_.left - 8.0f;
        const float title_width = (std::max)(80.0f, title_right - title_left);

        float title_h = 22.0f;
        title_layout_ = MakeWrappedLayout(
            req_.title,
            core::TextFormatRole::Subtitle,
            title_width,
            48.0f,
            /*emergency_break=*/false,
            /*ellipsis_trim=*/true,
            &title_h);
        if (title_h < 22.0f) {
            title_h = 22.0f;
        }

        const float header_h = (std::max)(kToneBadgeSizeDip, title_h);
        const float title_y = cur_y + (header_h - title_h) * 0.5f;
        title_rect_ = RectF::FromXYWH(title_left, title_y, title_width, title_h);
        // Vertically center the badge with the first line of the title when title wraps to 2 lines
        if (title_h > kToneBadgeSizeDip) {
            tone_badge_rect_ = RectF::FromXYWH(content_left, cur_y + 2.0f, kToneBadgeSizeDip, kToneBadgeSizeDip);
        }

        cur_y += header_h;

        // Optional bold subtitle / lead line
        subtitle_rect_ = {};
        subtitle_layout_.Reset();
        if (!req_.subtitle.empty()) {
            cur_y += kSectionGapDip;
            float sub_h = 0.0f;
            subtitle_layout_ = MakeWrappedLayout(
                req_.subtitle,
                core::TextFormatRole::BodyStrong,
                content_width,
                64.0f,
                /*emergency_break=*/false,
                /*ellipsis_trim=*/true,
                &sub_h);
            subtitle_rect_ = RectF::FromXYWH(content_left, cur_y, content_width, sub_h);
            cur_y += sub_h;
        }

        // Main body text
        body_rect_ = {};
        body_layout_.Reset();
        if (!req_.message.empty()) {
            cur_y += req_.subtitle.empty() ? kSectionGapDip : kSubtitleGapDip;
            float body_h = 0.0f;
            body_layout_ = MakeWrappedLayout(
                req_.message,
                core::TextFormatRole::Body,
                content_width,
                kMaxBodyHeightDip,
                /*emergency_break=*/true,
                /*ellipsis_trim=*/true,
                &body_h);
            body_rect_ = RectF::FromXYWH(content_left, cur_y, content_width, body_h);
            cur_y += body_h;
        }

        // Optional recessed detail box (e.g., broken shortcut path / remote UNC / item properties)
        detail_box_rect_ = {};
        detail_text_rect_ = {};
        detail_layout_.Reset();
        if (!req_.detail_box.empty()) {
            cur_y += kSectionGapDip;
            const float inner_w = (std::max)(80.0f, content_width - kDetailPadXDip * 2.0f);
            float detail_h = 0.0f;
            const core::TextFormatRole detail_role =
                req_.detail_monospace ? core::TextFormatRole::Monospace : core::TextFormatRole::Body;
            detail_layout_ = MakeWrappedLayout(
                req_.detail_box,
                detail_role,
                inner_w,
                kMaxDetailHeightDip,
                /*emergency_break=*/true,
                /*ellipsis_trim=*/true,
                &detail_h);
            const float box_h = detail_h + kDetailPadYDip * 2.0f;
            detail_box_rect_ = RectF::FromXYWH(content_left, cur_y, content_width, box_h);
            detail_text_rect_ = RectF::FromXYWH(
                content_left + kDetailPadXDip,
                cur_y + kDetailPadYDip,
                inner_w,
                detail_h);
            cur_y += box_h;
        }

        // Optional checkbox ("Do not show again")
        checkbox_hit_rect_ = {};
        checkbox_box_rect_ = {};
        checkbox_text_rect_ = {};
        checkbox_layout_.Reset();
        if (!req_.checkbox_label.empty()) {
            cur_y += 14.0f;
            const float text_left = content_left + kCheckboxBoxSizeDip + kCheckboxLabelGapDip;
            const float text_max_w = (std::max)(80.0f, content_right - text_left);
            float cb_text_h = 18.0f;
            checkbox_layout_ = MakeWrappedLayout(
                req_.checkbox_label,
                core::TextFormatRole::Body,
                text_max_w,
                40.0f,
                /*emergency_break=*/false,
                /*ellipsis_trim=*/true,
                &cb_text_h);

            float cb_text_w = text_max_w;
            if (checkbox_layout_) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(checkbox_layout_->GetMetrics(&m))) {
                    cb_text_w = (std::min)(text_max_w, std::ceil(m.widthIncludingTrailingWhitespace) + 2.0f);
                }
            }
            const float row_h = (std::max)(kCheckboxRowHeightDip, cb_text_h);
            const float box_y = cur_y + (row_h - kCheckboxBoxSizeDip) * 0.5f;
            const float txt_y = cur_y + (row_h - cb_text_h) * 0.5f;
            checkbox_box_rect_ = RectF::FromXYWH(content_left, box_y, kCheckboxBoxSizeDip, kCheckboxBoxSizeDip);
            checkbox_text_rect_ = RectF::FromXYWH(text_left, txt_y, cb_text_w, cb_text_h);
            checkbox_hit_rect_ = RectF::FromXYWH(
                content_left - 2.0f,
                cur_y - 2.0f,
                kCheckboxBoxSizeDip + kCheckboxLabelGapDip + cb_text_w + 6.0f,
                row_h + 4.0f);
            cur_y += row_h;
        }

        cur_y += kContentBottomPadDip;
        footer_top_dip_ = cur_y;
        dialog_height_dip_ = footer_top_dip_ + kFooterHeightDip;

        // Measure and arrange footer buttons (right-aligned)
        const size_t n = req_.buttons.size();
        button_rects_.assign(n, RectF{});
        button_layouts_.clear();
        button_layouts_.resize(n);

        const float min_btn_w = (n == 2) ? kButtonMinWidthTwoDip : kButtonMinWidthDip;
        std::vector<float> desired_widths(n, min_btn_w);
        float total_w = 0.0f;

        for (size_t i = 0; i < n; ++i) {
            float label_w = 48.0f;
            if (services_.brush_cache != nullptr) {
                auto measure_layout = services_.brush_cache->CreateTextLayout(
                    req_.buttons[i].label,
                    core::TextFormatRole::Body,
                    220.0f,
                    kButtonHeightDip,
                    /*enable_ellipsis_trimming=*/false);
                if (measure_layout) {
                    DWRITE_TEXT_METRICS m{};
                    if (SUCCEEDED(measure_layout->GetMetrics(&m))) {
                        label_w = std::ceil(m.widthIncludingTrailingWhitespace);
                    }
                }
            }
            desired_widths[i] = (std::max)(min_btn_w, label_w + kButtonPadXDip * 2.0f);
            total_w += desired_widths[i];
        }
        if (n > 1) {
            total_w += kButtonGapDip * static_cast<float>(n - 1);
        }

        const float max_footer_w = content_width;
        if (total_w > max_footer_w && total_w > 1.0f) {
            const float gaps = (n > 1) ? (kButtonGapDip * static_cast<float>(n - 1)) : 0.0f;
            const float avail_btns = (std::max)(60.0f, max_footer_w - gaps);
            const float raw_btns = total_w - gaps;
            const float scale = avail_btns / (std::max)(1.0f, raw_btns);
            total_w = gaps;
            for (size_t i = 0; i < n; ++i) {
                desired_widths[i] = (std::max)(56.0f, std::floor(desired_widths[i] * scale));
                total_w += desired_widths[i];
            }
        }

        const float btn_y = footer_top_dip_ + (kFooterHeightDip - kButtonHeightDip) * 0.5f;
        float btn_x = content_right - total_w;
        for (size_t i = 0; i < n; ++i) {
            button_rects_[i] = RectF::FromXYWH(btn_x, btn_y, desired_widths[i], kButtonHeightDip);
            if (services_.brush_cache != nullptr) {
                const bool is_strong = (req_.buttons[i].style != MessageDialogButtonStyle::Secondary);
                auto btn_layout = services_.brush_cache->CreateTextLayout(
                    req_.buttons[i].label,
                    is_strong ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body,
                    (std::max)(24.0f, desired_widths[i] - 12.0f),
                    kButtonHeightDip,
                    /*enable_ellipsis_trimming=*/true);
                if (btn_layout) {
                    (void)btn_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    (void)btn_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    (void)btn_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                }
                button_layouts_[i] = std::move(btn_layout);
            }
            btn_x += desired_widths[i] + kButtonGapDip;
        }
    }

    [[nodiscard]] HitTarget HitTestInteractive(PointF dip) const noexcept {
        if (close_btn_rect_.Contains(dip)) {
            return HitTarget{HitKind::CloseButton, 0};
        }
        if (!req_.checkbox_label.empty() && checkbox_hit_rect_.Contains(dip)) {
            return HitTarget{HitKind::Checkbox, 0};
        }
        for (size_t i = 0; i < button_rects_.size(); ++i) {
            if (button_rects_[i].Contains(dip)) {
                return HitTarget{HitKind::ActionButton, static_cast<int>(i)};
            }
        }
        return HitTarget{};
    }

    [[nodiscard]] int ResolveButtonSlotById(int button_id) const noexcept {
        for (size_t i = 0; i < req_.buttons.size(); ++i) {
            if (req_.buttons[i].id == button_id) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    [[nodiscard]] int TotalFocusableSlots() const noexcept {
        return static_cast<int>(req_.buttons.size()) + (req_.checkbox_label.empty() ? 0 : 1);
    }

    [[nodiscard]] int CheckboxFocusSlot() const noexcept {
        return req_.checkbox_label.empty() ? -1 : static_cast<int>(req_.buttons.size());
    }

    void ActivateHitTarget(const HitTarget& hit) {
        switch (hit.kind) {
            case HitKind::CloseButton:
                FinishWithButton(req_.cancel_button_id);
                break;
            case HitKind::Checkbox:
                checkbox_checked_ = !checkbox_checked_;
                RequestRepaint();
                break;
            case HitKind::ActionButton:
                if (hit.index >= 0 && static_cast<size_t>(hit.index) < req_.buttons.size()) {
                    FinishWithButton(req_.buttons[static_cast<size_t>(hit.index)].id);
                }
                break;
            case HitKind::None:
            default:
                break;
        }
    }

    void HandleKeyDown(UINT vk) {
        const int total_slots = TotalFocusableSlots();
        const int cb_slot = CheckboxFocusSlot();
        const int btn_count = static_cast<int>(req_.buttons.size());

        switch (vk) {
            case VK_ESCAPE:
                FinishWithButton(req_.cancel_button_id);
                return;

            case VK_RETURN: {
                if (focused_slot_ >= 0 && focused_slot_ < btn_count) {
                    FinishWithButton(req_.buttons[static_cast<size_t>(focused_slot_)].id);
                } else {
                    const int def_slot = ResolveButtonSlotById(req_.default_button_id);
                    if (def_slot >= 0 && def_slot < btn_count) {
                        FinishWithButton(req_.buttons[static_cast<size_t>(def_slot)].id);
                    } else if (btn_count > 0) {
                        FinishWithButton(req_.buttons.back().id);
                    }
                }
                return;
            }

            case VK_SPACE: {
                if (cb_slot >= 0 && focused_slot_ == cb_slot) {
                    checkbox_checked_ = !checkbox_checked_;
                    keyboard_focus_visible_ = true;
                    RequestRepaint();
                } else if (focused_slot_ >= 0 && focused_slot_ < btn_count) {
                    FinishWithButton(req_.buttons[static_cast<size_t>(focused_slot_)].id);
                }
                return;
            }

            case VK_TAB: {
                if (total_slots > 0) {
                    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    const int step = shift ? -1 : 1;
                    if (focused_slot_ < 0) {
                        focused_slot_ = 0;
                    } else {
                        focused_slot_ = (focused_slot_ + step + total_slots) % total_slots;
                    }
                    keyboard_focus_visible_ = true;
                    RequestRepaint();
                }
                return;
            }

            case VK_LEFT:
            case VK_UP: {
                if (btn_count > 0) {
                    if (focused_slot_ < 0 || focused_slot_ >= btn_count) {
                        focused_slot_ = btn_count - 1;
                    } else {
                        focused_slot_ = (focused_slot_ - 1 + btn_count) % btn_count;
                    }
                    keyboard_focus_visible_ = true;
                    RequestRepaint();
                }
                return;
            }

            case VK_RIGHT:
            case VK_DOWN: {
                if (btn_count > 0) {
                    if (focused_slot_ < 0 || focused_slot_ >= btn_count) {
                        focused_slot_ = 0;
                    } else {
                        focused_slot_ = (focused_slot_ + 1) % btn_count;
                    }
                    keyboard_focus_visible_ = true;
                    RequestRepaint();
                }
                return;
            }

            default:
                break;
        }
    }

    void FinishWithButton(int button_id) noexcept {
        if (finished_) {
            return;
        }
        result_.button_id = button_id;
        result_.checkbox_checked = checkbox_checked_;
        finished_ = true;
        // Post a harmless WM_NULL to guarantee GetMessageW wakes immediately.
        if (IsValid()) {
            ::PostMessageW(GetHwnd(), WM_NULL, 0, 0);
        }
    }

    void RequestRepaint() noexcept {
        if (IsValid()) {
            surface_.Invalidate();
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    }

    void RenderFrame() {
        if (!surface_.IsValid() || services_.brush_cache == nullptr || services_.theme_manager == nullptr) {
            return;
        }
        if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
            return;
        }

        ID2D1DeviceContext* dc = surface_.GetDeviceContext();
        auto* brushes = services_.brush_cache;
        const core::ResolvedTheme theme = services_.theme_manager->GetResolvedTheme();
        const bool is_dark = theme.is_dark_mode;
        const SizeF sz = surface_.GetSizeDip();
        const RectF local = RectF::FromXYWH(0.0f, 0.0f, sz.width, sz.height);

        // 1. Frosted glass / Acrylic dialog surface fill
        const ColorRgba bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
            theme,
            core::ShellSurfaceKind::Flyout,
            backdrop_active_,
            /*elevated_flyout=*/true);
        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
            D2D1::RectF(local.left, local.top, local.right, local.bottom),
            corner_radius_dip_,
            corner_radius_dip_);
        if (auto* bg_brush = brushes->GetOrCreateSolidBrush(bg_col)) {
            dc->FillRoundedRectangle(card_rr, bg_brush);
        }

        // Clip interior to rounded card bounds (clean footer strip edges)
        core::PushPixelSnappedClip(
            dc,
            D2D1::RectF(local.left + 1.0f, local.top + 1.0f, local.right - 1.0f, local.bottom - 1.0f),
            surface_.GetScaleFactor());

        // 2. Subtle Win11 ContentDialog recessed footer band
        const ColorRgba footer_bg = is_dark
            ? ColorRgba{0.0f, 0.0f, 0.0f, 0.22f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.038f};
        if (auto* footer_brush = brushes->GetOrCreateSolidBrush(footer_bg)) {
            dc->FillRectangle(
                D2D1::RectF(local.left + 1.0f, footer_top_dip_, local.right - 1.0f, local.bottom - 1.0f),
                footer_brush);
        }

        const ColorRgba border_col = brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
        if (auto* sep_brush = brushes->GetOrCreateSolidBrush(border_col)) {
            dc->DrawLine(
                D2D1::Point2F(local.left + 1.0f, footer_top_dip_ + 0.5f),
                D2D1::Point2F(local.right - 1.0f, footer_top_dip_ + 0.5f),
                sep_brush,
                1.0f);
        }

        // 3. Tone badge icon (left of title)
        ColorRgba tone_color = brushes->GetBrushColor(core::ThemeBrushRole::Accent);
        switch (req_.tone) {
            case MessageDialogTone::Warning:
                tone_color = brushes->GetBrushColor(core::ThemeBrushRole::Warning);
                break;
            case MessageDialogTone::Danger:
                tone_color = brushes->GetBrushColor(core::ThemeBrushRole::Danger);
                break;
            case MessageDialogTone::Info:
            case MessageDialogTone::Question:
            default:
                tone_color = is_dark
                    ? brushes->GetBrushColor(core::ThemeBrushRole::AccentTextFill)
                    : brushes->GetBrushColor(core::ThemeBrushRole::Accent);
                break;
        }

        const ColorRgba badge_bg = tone_color.WithAlpha(is_dark ? 0.16f : 0.12f);
        if (auto* badge_bg_brush = brushes->GetOrCreateSolidBrush(badge_bg)) {
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(
                        tone_badge_rect_.left,
                        tone_badge_rect_.top,
                        tone_badge_rect_.right,
                        tone_badge_rect_.bottom),
                    kToneBadgeRadiusDip,
                    kToneBadgeRadiusDip),
                badge_bg_brush);
        }
        if (auto* badge_glyph_brush = brushes->GetOrCreateSolidBrush(tone_color)) {
            brushes->DrawIconGlyph(
                dc,
                ResolveToneGlyph(req_.tone, req_.custom_icon),
                tone_badge_rect_,
                badge_glyph_brush,
                16.0f);
        }

        // 4. Top-right Close (X) button
        {
            const bool close_pressed = (pressed_.kind == HitKind::CloseButton);
            const bool close_hovered = (hovered_.kind == HitKind::CloseButton);
            if (close_pressed || close_hovered) {
                const auto role = close_pressed ? core::ThemeBrushRole::PressedOverlay
                                                : core::ThemeBrushRole::HoverOverlay;
                if (auto* hb = brushes->GetBrush(role)) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(
                                close_btn_rect_.left,
                                close_btn_rect_.top,
                                close_btn_rect_.right,
                                close_btn_rect_.bottom),
                            5.0f,
                            5.0f),
                        hb);
                }
            }
            const auto icon_role = (close_hovered || close_pressed)
                ? core::ThemeBrushRole::TextPrimary
                : core::ThemeBrushRole::TextSecondary;
            brushes->DrawIconGlyph(dc, core::FluentIconGlyph::ChromeClose, close_btn_rect_, icon_role, 10.5f);
        }

        // 5. Title, Optional Subtitle, Main Body
        const ColorRgba txt_primary = brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
        auto* title_brush = brushes->GetOrCreateSolidBrush(txt_primary);
        auto* body_brush = brushes->GetOrCreateSolidBrush(txt_primary.WithAlpha(is_dark ? 0.86f : 0.84f));

        if (title_layout_ && title_brush != nullptr) {
            dc->DrawTextLayout(
                D2D1::Point2F(title_rect_.left, title_rect_.top),
                title_layout_.Get(),
                title_brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        if (subtitle_layout_ && title_brush != nullptr) {
            dc->DrawTextLayout(
                D2D1::Point2F(subtitle_rect_.left, subtitle_rect_.top),
                subtitle_layout_.Get(),
                title_brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        if (body_layout_ && body_brush != nullptr) {
            dc->DrawTextLayout(
                D2D1::Point2F(body_rect_.left, body_rect_.top),
                body_layout_.Get(),
                body_brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }

        // 6. Optional Recessed Detail Card
        if (detail_layout_ && !detail_box_rect_.IsEmpty()) {
            const ColorRgba card_fill = is_dark
                ? ColorRgba{0.0f, 0.0f, 0.0f, 0.24f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.045f};
            const D2D1_ROUNDED_RECT detail_rr = D2D1::RoundedRect(
                D2D1::RectF(
                    detail_box_rect_.left,
                    detail_box_rect_.top,
                    detail_box_rect_.right,
                    detail_box_rect_.bottom),
                kDetailCornerRadiusDip,
                kDetailCornerRadiusDip);
            if (auto* fill_b = brushes->GetOrCreateSolidBrush(card_fill)) {
                dc->FillRoundedRectangle(detail_rr, fill_b);
            }
            if (auto* bdr_b = brushes->GetOrCreateSolidBrush(border_col)) {
                dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            detail_box_rect_.left + 0.5f,
                            detail_box_rect_.top + 0.5f,
                            detail_box_rect_.right - 0.5f,
                            detail_box_rect_.bottom - 0.5f),
                        kDetailCornerRadiusDip - 0.5f,
                        kDetailCornerRadiusDip - 0.5f),
                    bdr_b,
                    1.0f);
            }
            if (title_brush != nullptr) {
                core::PushPixelSnappedClip(
                    dc,
                    D2D1::RectF(
                        detail_text_rect_.left,
                        detail_text_rect_.top,
                        detail_text_rect_.right,
                        detail_text_rect_.bottom),
                    surface_.GetScaleFactor());
                dc->DrawTextLayout(
                    D2D1::Point2F(detail_text_rect_.left, detail_text_rect_.top),
                    detail_layout_.Get(),
                    title_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
                dc->PopAxisAlignedClip();
            }
        }

        // 7. Optional Checkbox
        if (checkbox_layout_ && !checkbox_box_rect_.IsEmpty()) {
            PaintContext pctx{};
            pctx.dc = dc;
            pctx.brushes = brushes;
            pctx.scale_factor = surface_.GetScaleFactor();
            pctx.accumulated_opacity = 1.0f;

            const bool cb_hover = (hovered_.kind == HitKind::Checkbox);
            DrawItemCheckBox(
                pctx,
                checkbox_box_rect_,
                checkbox_checked_ ? ItemCheckBoxState::Checked : ItemCheckBoxState::Unchecked,
                cb_hover,
                1.0f);

            if (body_brush != nullptr) {
                dc->DrawTextLayout(
                    D2D1::Point2F(checkbox_text_rect_.left, checkbox_text_rect_.top),
                    checkbox_layout_.Get(),
                    body_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }

            const int cb_slot = CheckboxFocusSlot();
            if (keyboard_focus_visible_ && cb_slot >= 0 && focused_slot_ == cb_slot) {
                if (auto* focus_b = brushes->GetBrush(core::ThemeBrushRole::BorderFocus)) {
                    dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(
                                checkbox_hit_rect_.left + 0.5f,
                                checkbox_hit_rect_.top + 0.5f,
                                checkbox_hit_rect_.right - 0.5f,
                                checkbox_hit_rect_.bottom - 0.5f),
                            4.0f,
                            4.0f),
                        focus_b,
                        1.5f);
                }
            }
        }

        // 8. Footer Action Buttons
        const ColorRgba accent_col = brushes->GetBrushColor(core::ThemeBrushRole::Accent);
        const ColorRgba danger_col = brushes->GetBrushColor(core::ThemeBrushRole::Danger);

        for (size_t i = 0; i < req_.buttons.size(); ++i) {
            const RectF& rc = button_rects_[i];
            const auto& btn = req_.buttons[i];
            const int idx = static_cast<int>(i);
            const bool is_hovered = (hovered_.kind == HitKind::ActionButton && hovered_.index == idx);
            const bool is_pressed = (pressed_.kind == HitKind::ActionButton && pressed_.index == idx);
            const bool is_focused = (focused_slot_ == idx);

            ColorRgba fill_col{};
            ColorRgba text_col = txt_primary;
            std::optional<ColorRgba> stroke_col;

            if (btn.style == MessageDialogButtonStyle::Primary) {
                fill_col = accent_col;
                if (is_pressed) {
                    fill_col = AdjustBrightness(fill_col, is_dark ? -0.09f : -0.08f);
                } else if (is_hovered) {
                    fill_col = AdjustBrightness(fill_col, is_dark ? 0.06f : -0.04f);
                }
                text_col = ResolveHighContrastForeground(fill_col);
            } else if (btn.style == MessageDialogButtonStyle::Danger) {
                fill_col = danger_col;
                if (is_pressed) {
                    fill_col = AdjustBrightness(fill_col, -0.10f);
                } else if (is_hovered) {
                    fill_col = AdjustBrightness(fill_col, 0.05f);
                }
                text_col = ColorRgba{1.0f, 1.0f, 1.0f, 1.0f};
            } else {
                if (is_dark) {
                    const float alpha = is_pressed ? 0.045f : (is_hovered ? 0.115f : 0.068f);
                    fill_col = ColorRgba{1.0f, 1.0f, 1.0f, alpha};
                    stroke_col = ColorRgba{1.0f, 1.0f, 1.0f, is_hovered ? 0.18f : 0.11f};
                } else {
                    const float alpha = is_pressed ? 0.50f : (is_hovered ? 0.90f : 0.72f);
                    fill_col = ColorRgba{1.0f, 1.0f, 1.0f, alpha};
                    stroke_col = ColorRgba{0.0f, 0.0f, 0.0f, is_hovered ? 0.16f : 0.10f};
                }
                text_col = txt_primary;
            }

            const D2D1_ROUNDED_RECT btn_rr = D2D1::RoundedRect(
                D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom),
                kButtonCornerRadiusDip,
                kButtonCornerRadiusDip);
            if (auto* fill_b = brushes->GetOrCreateSolidBrush(fill_col)) {
                dc->FillRoundedRectangle(btn_rr, fill_b);
            }

            if (stroke_col.has_value()) {
                if (auto* st_b = brushes->GetOrCreateSolidBrush(*stroke_col)) {
                    dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(rc.left + 0.5f, rc.top + 0.5f, rc.right - 0.5f, rc.bottom - 0.5f),
                            kButtonCornerRadiusDip - 0.5f,
                            kButtonCornerRadiusDip - 0.5f),
                        st_b,
                        1.0f);
                }
            }

            // Show crisp Win11 focus ring when navigated via keyboard, or subtle cue on focused Secondary default button
            if (is_focused && (keyboard_focus_visible_ || btn.style == MessageDialogButtonStyle::Secondary)) {
                const ColorRgba ring_col = keyboard_focus_visible_
                    ? brushes->GetBrushColor(core::ThemeBrushRole::BorderFocus)
                    : accent_col.WithAlpha(is_dark ? 0.55f : 0.65f);
                if (auto* ring_b = brushes->GetOrCreateSolidBrush(ring_col)) {
                    const float inset = keyboard_focus_visible_ ? -1.5f : 0.75f;
                    dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(
                                rc.left + inset,
                                rc.top + inset,
                                rc.right - inset,
                                rc.bottom - inset),
                            kButtonCornerRadiusDip + (keyboard_focus_visible_ ? 1.5f : -0.5f),
                            kButtonCornerRadiusDip + (keyboard_focus_visible_ ? 1.5f : -0.5f)),
                        ring_b,
                        keyboard_focus_visible_ ? 1.8f : 1.25f);
                }
            }

            if (i < button_layouts_.size() && button_layouts_[i]) {
                if (auto* txt_b = brushes->GetOrCreateSolidBrush(text_col)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(rc.left + 6.0f, rc.top),
                        button_layouts_[i].Get(),
                        txt_b,
                        D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
        }

        dc->PopAxisAlignedClip();

        // 9. Crisp outer 1 DIP border
        const ColorRgba outer_border = is_window_active_
            ? border_col
            : border_col.WithAlpha(border_col.a * 0.75f);
        if (auto* ob = brushes->GetOrCreateSolidBrush(outer_border)) {
            const float stroke_r = (std::max)(0.0f, corner_radius_dip_ - 0.5f);
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(
                        local.left + 0.5f,
                        local.top + 0.5f,
                        local.right - 0.5f,
                        local.bottom - 0.5f),
                    stroke_r,
                    stroke_r),
                ob,
                1.0f);
        }

        (void)surface_.EndDrawAndPresent(false);
    }

    MessageDialogServices services_{};
    MessageDialogRequest req_{};
    core::SwapChainSurface surface_;

    bool backdrop_active_ = false;
    bool is_window_active_ = true;
    bool tracking_mouse_leave_ = false;
    bool keyboard_focus_visible_ = false;
    bool checkbox_checked_ = false;
    bool finished_ = false;

    float corner_radius_dip_ = 8.0f;
    float dialog_width_dip_ = kDefaultDialogWidthDip;
    float dialog_height_dip_ = 220.0f;
    float footer_top_dip_ = 156.0f;

    RectF close_btn_rect_{};
    RectF tone_badge_rect_{};
    RectF title_rect_{};
    RectF subtitle_rect_{};
    RectF body_rect_{};
    RectF detail_box_rect_{};
    RectF detail_text_rect_{};
    RectF checkbox_hit_rect_{};
    RectF checkbox_box_rect_{};
    RectF checkbox_text_rect_{};
    std::vector<RectF> button_rects_;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> title_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> subtitle_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> body_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> detail_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> checkbox_layout_;
    std::vector<Microsoft::WRL::ComPtr<IDWriteTextLayout>> button_layouts_;

    HitTarget hovered_{};
    HitTarget pressed_{};
    int focused_slot_ = -1;
    MessageDialogResult result_{};
};

[[nodiscard]] MessageDialogResult ShowModalOnUiThread(
    const MessageDialogServices& services,
    const MessageDialogRequest& request) {
    ModalDialogInstance dialog(services, request);
    if (!dialog.CreateAndShow()) {
        return RunNativeFallback(request);
    }

    ScopedOwnerDisable owner_guard(request.owner_hwnd);

    MSG msg{};
    while (!dialog.IsFinished()) {
        const BOOL ret = ::GetMessageW(&msg, nullptr, 0, 0);
        if (ret <= 0) {
            if (ret == 0) {
                // Re-post WM_QUIT so the outer Host message loop terminates cleanly.
                ::PostQuitMessage(static_cast<int>(msg.wParam));
            }
            dialog.CancelImmediate();
            break;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    // Re-enable owner BEFORE destroying our dialog so focus returns smoothly without Z-order drop.
    owner_guard.Restore();
    dialog.CleanupWindowAndSurface();

    if (request.owner_hwnd != nullptr &&
        ::IsWindow(request.owner_hwnd) != FALSE &&
        ::IsWindowVisible(request.owner_hwnd) != FALSE &&
        !os::Win32Window::IsTaskbarWindowHandle(request.owner_hwnd)) {
        ::SetActiveWindow(request.owner_hwnd);
    }

    return dialog.GetResult();
}

} // namespace

void MessageDialogWindow::InitializeShared(const MessageDialogServices& services) noexcept {
    auto& st = GetSharedState();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.services = services;
    st.shutting_down = false;
}

void MessageDialogWindow::ShutdownShared() noexcept {
    std::vector<HWND> open_hwnds;
    {
        auto& st = GetSharedState();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.shutting_down = true;
        open_hwnds = st.active_hwnds;
        st.services = {};
    }
    for (HWND hwnd : open_hwnds) {
        if (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) {
            ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
    }
}

bool MessageDialogWindow::IsInitialized() noexcept {
    MessageDialogServices services{};
    return IsSharedAvailable(services);
}

MessageDialogResult MessageDialogWindow::ShowModal(const MessageDialogRequest& request) {
    MessageDialogServices services{};
    if (!IsSharedAvailable(services)) {
        return RunNativeFallback(request);
    }

    if (services.event_bus == nullptr || services.event_bus->IsMainThread()) {
        return ShowModalOnUiThread(services, request);
    }

    // Background STA/MTA worker thread: marshal modal display onto the main UI thread
    // and pump STA messages while waiting so COM calls never deadlock.
    struct MarshaledWait {
        HANDLE done_event = nullptr;
        MessageDialogResult result{};
        std::atomic<bool> completed{false};

        ~MarshaledWait() noexcept {
            if (done_event != nullptr) {
                ::CloseHandle(done_event);
                done_event = nullptr;
            }
        }
    };

    auto wait_state = std::make_shared<MarshaledWait>();
    wait_state->result.button_id = request.cancel_button_id;
    wait_state->result.checkbox_checked = request.checkbox_initial;
    wait_state->done_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (wait_state->done_event == nullptr) {
        return RunNativeFallback(request);
    }

    MessageDialogRequest req_copy = request;
    services.event_bus->PostCallbackToMainThread([wait_state, req_copy = std::move(req_copy)]() mutable {
        MessageDialogServices live_services{};
        if (IsSharedAvailable(live_services)) {
            wait_state->result = ShowModalOnUiThread(live_services, req_copy);
        }
        wait_state->completed.store(true, std::memory_order_release);
        if (wait_state->done_event != nullptr) {
            ::SetEvent(wait_state->done_event);
        }
    });

    while (!wait_state->completed.load(std::memory_order_acquire)) {
        const DWORD wait_rc = ::MsgWaitForMultipleObjects(
            1,
            &wait_state->done_event,
            FALSE,
            250,
            QS_ALLINPUT);
        if (wait_rc == WAIT_OBJECT_0) {
            break;
        }
        if (wait_rc == WAIT_OBJECT_0 + 1) {
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
                if (msg.message == WM_QUIT) {
                    ::PostQuitMessage(static_cast<int>(msg.wParam));
                    return wait_state->result;
                }
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
        } else if (wait_rc == WAIT_TIMEOUT) {
            MessageDialogServices check_services{};
            if (!IsSharedAvailable(check_services)) {
                break;
            }
        } else {
            break;
        }
    }

    return wait_state->result;
}

} // namespace liteshell::ui
