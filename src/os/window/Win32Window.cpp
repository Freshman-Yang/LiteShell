#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "os/system/UiAccessClient.h"
#include "common/Constants.h"

namespace liteshell::os {

namespace {

// Undocumented Win32 SetWindowCompositionAttribute structures (TranslucentTB-style)
enum class AccentState : int32_t {
    Disabled = 0,
    EnableGradient = 1,
    EnableTransparentGradient = 2,
    EnableBlurBehind = 3,
    EnableAcrylicBlurBehind = 4,
    EnableHostBackdrop = 5,
};

struct AccentPolicy {
    AccentState accent_state = AccentState::Disabled;
    uint32_t accent_flags = 0;
    uint32_t gradient_color = 0; // AABBGGRR
    uint32_t animation_id = 0;
};

enum class WindowCompositionAttrib : int32_t {
    WcaAccentPolicy = 19,
};

struct WindowCompositionAttribData {
    WindowCompositionAttrib attrib;
    PVOID pv_data;
    SIZE_T cb_data;
};

using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);
using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

[[nodiscard]] bool IsWindowThreadResponsiveForAttach(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || ::IsHungAppWindow(hwnd)) {
        return false;
    }
    DWORD_PTR probe_res = 0;
    return ::SendMessageTimeoutW(
               hwnd,
               WM_NULL,
               0,
               0,
               SMTO_ABORTIFHUNG | SMTO_BLOCK,
               30,
               &probe_res) != 0;
}

SetWindowCompositionAttributeFn GetSetWindowCompositionAttributeFn() noexcept {
    static const auto fn = []() noexcept -> SetWindowCompositionAttributeFn {
        HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
        if (!user32) {
            return nullptr;
        }
        return reinterpret_cast<SetWindowCompositionAttributeFn>(
            ::GetProcAddress(user32, "SetWindowCompositionAttribute"));
    }();
    return fn;
}

GetDpiForMonitorFn GetDpiForMonitorApi() noexcept {
    static const auto fn = []() noexcept -> GetDpiForMonitorFn {
        HMODULE shcore = ::GetModuleHandleW(L"shcore.dll");
        if (!shcore) {
            shcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (!shcore) {
            return nullptr;
        }
        return reinterpret_cast<GetDpiForMonitorFn>(
            ::GetProcAddress(shcore, "GetDpiForMonitor"));
    }();
    return fn;
}

[[nodiscard]] uint32_t PackAbgrColor(ColorRgba color, float min_alpha = 0.0f) noexcept {
    const float clamped_r = std::clamp(color.r, 0.0f, 1.0f);
    const float clamped_g = std::clamp(color.g, 0.0f, 1.0f);
    const float clamped_b = std::clamp(color.b, 0.0f, 1.0f);
    const float clamped_a = std::clamp((std::max)(color.a, min_alpha), 0.0f, 1.0f);

    const auto r_byte = static_cast<uint32_t>(std::lround(clamped_r * 255.0f)) & 0xFFu;
    const auto g_byte = static_cast<uint32_t>(std::lround(clamped_g * 255.0f)) & 0xFFu;
    const auto b_byte = static_cast<uint32_t>(std::lround(clamped_b * 255.0f)) & 0xFFu;
    auto a_byte = static_cast<uint32_t>(std::lround(clamped_a * 255.0f)) & 0xFFu;

    if (a_byte == 0) {
        a_byte = 1;
    }

    return (a_byte << 24) | (b_byte << 16) | (g_byte << 8) | r_byte;
}

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

} // namespace

WindowBackdropMode ParseWindowBackdropMode(
    std::string_view mode_str, WindowBackdropMode fallback) noexcept {
    if (EqualsIgnoreCaseAscii(mode_str, "acrylic") ||
        EqualsIgnoreCaseAscii(mode_str, "win11")) {
        return WindowBackdropMode::Acrylic;
    }
    if (EqualsIgnoreCaseAscii(mode_str, "blur")) {
        return WindowBackdropMode::Blur;
    }
    if (EqualsIgnoreCaseAscii(mode_str, "opaque") ||
        EqualsIgnoreCaseAscii(mode_str, "solid") ||
        EqualsIgnoreCaseAscii(mode_str, "none")) {
        return WindowBackdropMode::Opaque;
    }
    return fallback;
}

WindowBackdropMode ParseWindowBackdropMode(
    std::wstring_view mode_str, WindowBackdropMode fallback) noexcept {
    if (EqualsIgnoreCaseWide(mode_str, L"acrylic") ||
        EqualsIgnoreCaseWide(mode_str, L"win11")) {
        return WindowBackdropMode::Acrylic;
    }
    if (EqualsIgnoreCaseWide(mode_str, L"blur")) {
        return WindowBackdropMode::Blur;
    }
    if (EqualsIgnoreCaseWide(mode_str, L"opaque") ||
        EqualsIgnoreCaseWide(mode_str, L"solid") ||
        EqualsIgnoreCaseWide(mode_str, L"none")) {
        return WindowBackdropMode::Opaque;
    }
    return fallback;
}

Win32Window::~Win32Window() noexcept {
    Destroy();
}

bool Win32Window::Create(const WindowCreateParams& params) {
    if (hwnd_ != nullptr) {
        Destroy();
    }
    if (params.class_name.empty()) {
        return false;
    }

    HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);

    if (!::GetClassInfoExW(hinst, params.class_name.c_str(), &wc)) {
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.style = params.class_style;
        wc.lpfnWndProc = &Win32Window::StaticWndProc;
        wc.cbClsExtra = 0;
        wc.cbWndExtra = sizeof(void*);
        wc.hInstance = hinst;
        wc.hIcon = params.icon;
        wc.hCursor = params.cursor ? params.cursor : ::LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszMenuName = nullptr;
        wc.lpszClassName = params.class_name.c_str();
        wc.hIconSm = params.icon;

        if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }

    class_name_ = params.class_name;

    HWND created = ::CreateWindowExW(
        params.ex_style,
        params.class_name.c_str(),
        params.window_name.c_str(),
        params.style,
        params.bounds.left,
        params.bounds.top,
        params.bounds.Width(),
        params.bounds.Height(),
        params.parent,
        params.menu,
        hinst,
        this);

    if (!created) {
        hwnd_ = nullptr;
        return false;
    }

    hwnd_ = created;
    dpi_ = GetDpiForWindowSafe(hwnd_);

    if (params.accept_drop_files) {
        ::DragAcceptFiles(hwnd_, TRUE);
    }

    return true;
}

void Win32Window::Destroy() noexcept {
    if (hwnd_ != nullptr) {
        HWND target = hwnd_;
        hwnd_ = nullptr;
        if (::IsWindow(target)) {
            ::DestroyWindow(target);
        }
    }
}

void Win32Window::Show(int cmd_show) noexcept {
    if (IsValid()) {
        ::ShowWindow(hwnd_, cmd_show);
        if (cmd_show == SW_SHOW || cmd_show == SW_SHOWNORMAL ||
            cmd_show == SW_RESTORE || cmd_show == SW_SHOWDEFAULT ||
            cmd_show == SW_SHOWMAXIMIZED) {
            (void)ForceActivateWindow(hwnd_);
        }
    }
}

void Win32Window::Hide() noexcept {
    if (IsValid()) {
        ::ShowWindow(hwnd_, SW_HIDE);
    }
}

void Win32Window::HideNoActivate() noexcept {
    if (IsValid()) {
        ::SetWindowPos(
            hwnd_,
            nullptr,
            0,
            0,
            0,
            0,
            SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE |
                SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
}

bool Win32Window::IsVisible() const noexcept {
    return IsValid() && (::IsWindowVisible(hwnd_) != FALSE);
}

bool Win32Window::ForceActivateWindow() noexcept {
    return ForceActivateWindow(hwnd_);
}

bool Win32Window::ForceActivateWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_NOACTIVATE) != 0) {
        return false;
    }

    HWND fg = ::GetForegroundWindow();
    if (fg == hwnd) {
        if (::GetFocus() != hwnd) {
            ::SetFocus(hwnd);
        }
        return true;
    }

    // 1. Direct activation first (works cleanly for UIAccess/Shell windows without AttachThreadInput).
    ::BringWindowToTop(hwnd);
    ::SetForegroundWindow(hwnd);
    if (::GetForegroundWindow() == hwnd) {
        if (::GetFocus() != hwnd) {
            ::SetFocus(hwnd);
        }
        return true;
    }

    // 2. Unassigned mask-key pulse to unlock foreground lock without detaching foreign thread queues.
    (void)uiaccess::PulseMaskKeyWithFallback();
    ::BringWindowToTop(hwnd);
    ::SetForegroundWindow(hwnd);
    if (::GetForegroundWindow() == hwnd) {
        if (::GetFocus() != hwnd) {
            ::SetFocus(hwnd);
        }
        return true;
    }

    // 2b. If foreground is elevated/UIAccess, delegate activation to UIAccess helper.
    if (uiaccess::IsHelperConnected() && uiaccess::IsWindowElevatedOrUiAccess(fg)) {
        if (uiaccess::ActivateWindowViaHelper(hwnd)) {
            if (::GetFocus() != hwnd) {
                ::SetFocus(hwnd);
            }
            return true;
        }
    }

    // 3. Last-resort AttachThreadInput fallback. Detaching a foreign thread allocates a fresh Win32k
    // thread queue whose initial cursor is SYSCUR(WAIT), so immediately post WM_SETCURSOR to fg
    // afterward to prevent a lingering spinning cursor when our overlay hides without mouse movement.
    const DWORD fg_tid = (fg != nullptr) ? ::GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD cur_tid = ::GetCurrentThreadId();
    bool attached = false;
    if (fg_tid != 0 && fg_tid != cur_tid && IsWindowThreadResponsiveForAttach(fg)) {
        attached = (::AttachThreadInput(fg_tid, cur_tid, TRUE) != FALSE);
    }

    ::BringWindowToTop(hwnd);
    ::SetForegroundWindow(hwnd);
    ::SetFocus(hwnd);

    if (attached) {
        ::AttachThreadInput(fg_tid, cur_tid, FALSE);
        if (fg != nullptr && ::IsWindow(fg)) {
            (void)::PostMessageW(
                fg,
                WM_SETCURSOR,
                reinterpret_cast<WPARAM>(fg),
                MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
    }

    return ::GetForegroundWindow() == hwnd;
}

bool Win32Window::IsTaskbarWindowClassName(std::wstring_view cls_name) noexcept {
    return cls_name == kSystemTrayWindowClass ||
           cls_name == kSecondaryTaskbarWindowClass ||
           cls_name == kHalfHiddenStripWindowClass ||
           cls_name == kTrayNotifyWindowClass ||
           cls_name == L"LiteShell_TaskbarWindow";
}

bool Win32Window::IsTaskbarWindowHandle(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    wchar_t cls_name[128]{};
    if (::GetClassNameW(hwnd, cls_name, static_cast<int>(std::size(cls_name))) > 0 &&
        IsTaskbarWindowClassName(cls_name)) {
        return true;
    }
    const HWND root = ::GetAncestor(hwnd, GA_ROOT);
    if (root != nullptr && root != hwnd) {
        cls_name[0] = L'\0';
        if (::GetClassNameW(root, cls_name, static_cast<int>(std::size(cls_name))) > 0 &&
            IsTaskbarWindowClassName(cls_name)) {
            return true;
        }
    }
    return false;
}

bool Win32Window::IsCursorOnTaskbarWindow(POINT pt) noexcept {
    return IsTaskbarWindowHandle(::WindowFromPoint(pt));
}

void Win32Window::SetBounds(const RectI& bounds, UINT flags) noexcept {
    if (IsValid()) {
        ::SetWindowPos(
            hwnd_,
            nullptr,
            bounds.left,
            bounds.top,
            bounds.Width(),
            bounds.Height(),
            flags);
    }
}

void Win32Window::SetZOrder(HWND insert_after, UINT extra_flags) noexcept {
    if (IsValid()) {
        ::SetWindowPos(hwnd_, insert_after, 0, 0, 0, 0, extra_flags);
    }
}

RectI Win32Window::GetWindowBounds() const noexcept {
    if (!IsValid()) {
        return {};
    }
    RECT rc{};
    if (!::GetWindowRect(hwnd_, &rc)) {
        return {};
    }
    return FromWin32Rect(rc);
}

RectI Win32Window::GetClientBounds() const noexcept {
    if (!IsValid()) {
        return {};
    }
    RECT rc{};
    if (!::GetClientRect(hwnd_, &rc)) {
        return {};
    }
    return FromWin32Rect(rc);
}

SizeI Win32Window::GetClientSizePx() const noexcept {
    return GetClientBounds().Size();
}

SizeF Win32Window::GetClientSizeDip() const noexcept {
    const SizeI px = GetClientSizePx();
    return SizeF{PxToDip(px.width), PxToDip(px.height)};
}

RectI Win32Window::DipToPxRect(const RectF& dip_rect) const noexcept {
    return RectI{
        DipToPx(dip_rect.left),
        DipToPx(dip_rect.top),
        DipToPx(dip_rect.right),
        DipToPx(dip_rect.bottom),
    };
}

RectF Win32Window::PxToDipRect(const RectI& px_rect) const noexcept {
    return RectF{
        PxToDip(px_rect.left),
        PxToDip(px_rect.top),
        PxToDip(px_rect.right),
        PxToDip(px_rect.bottom),
    };
}

bool Win32Window::ApplyBackdropMaterial(
    WindowBackdropMode mode,
    ColorRgba tint_color,
    bool extend_glass_frame) noexcept {
    backdrop_mode_ = mode;
    backdrop_tint_ = tint_color;
    if (!IsValid()) {
        return false;
    }
    return ApplyWindowBackdrop(hwnd_, mode, tint_color, extend_glass_frame);
}

bool Win32Window::SetCornerPreference(WindowCornerMode corner_mode) noexcept {
    if (!IsValid()) {
        return false;
    }
    return SetWindowCornerPreference(hwnd_, corner_mode);
}

bool Win32Window::SetDarkModeAttribute(bool dark_mode) noexcept {
    if (!IsValid()) {
        return false;
    }
    return SetWindowDarkMode(hwnd_, dark_mode);
}

bool Win32Window::SetCloaked(bool cloaked) noexcept {
    if (!IsValid()) {
        return false;
    }
    return SetWindowCloaked(hwnd_, cloaked);
}

void Win32Window::SetMessageCallback(MessageCallback callback) {
    message_callback_ = std::move(callback);
}

void Win32Window::SetDpiChangedCallback(DpiChangedCallback callback) {
    dpi_changed_callback_ = std::move(callback);
}

uint32_t Win32Window::GetDpiForWindowSafe(HWND hwnd) noexcept {
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        const UINT dpi = ::GetDpiForWindow(hwnd);
        if (dpi > 0) {
            return static_cast<uint32_t>(dpi);
        }
    }
    return kDefaultSystemDpi;
}

uint32_t Win32Window::GetDpiForMonitorSafe(HMONITOR monitor) noexcept {
    if (monitor != nullptr) {
        if (auto fn = GetDpiForMonitorApi()) {
            UINT dpi_x = kDefaultSystemDpi;
            UINT dpi_y = kDefaultSystemDpi;
            // MDT_EFFECTIVE_DPI = 0
            if (SUCCEEDED(fn(monitor, 0, &dpi_x, &dpi_y)) && dpi_x > 0) {
                return static_cast<uint32_t>(dpi_x);
            }
        }
    }
    HDC screen_dc = ::GetDC(nullptr);
    if (screen_dc) {
        const int dpi = ::GetDeviceCaps(screen_dc, LOGPIXELSX);
        ::ReleaseDC(nullptr, screen_dc);
        if (dpi > 0) {
            return static_cast<uint32_t>(dpi);
        }
    }
    return kDefaultSystemDpi;
}

bool Win32Window::ApplyWindowBackdrop(
    HWND hwnd,
    WindowBackdropMode mode,
    ColorRgba tint_color,
    bool extend_glass_frame) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    // DWMWA_SYSTEMBACKDROP_TYPE = 38 (Win11 22H2+):
    // 1 = DWMSBT_NONE, 2 = DWMSBT_MAINWINDOW (Mica), 3 = DWMSBT_TRANSIENTWINDOW (System Acrylic)
    constexpr DWORD kDwmwaSystemBackdropType = 38;
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool is_no_activate = (ex_style & WS_EX_NOACTIVATE) != 0;
    const bool is_resizable_top_level = (style & WS_THICKFRAME) != 0 && !is_no_activate;

    auto set_wca = GetSetWindowCompositionAttributeFn();

    auto apply_wca_policy = [&](AccentState state, uint32_t flags, uint32_t abgr) noexcept -> bool {
        if (!set_wca) {
            return false;
        }
        AccentPolicy policy{};
        policy.accent_state = state;
        policy.accent_flags = flags;
        policy.gradient_color = abgr;
        WindowCompositionAttribData data{};
        data.attrib = WindowCompositionAttrib::WcaAccentPolicy;
        data.pv_data = &policy;
        data.cb_data = sizeof(policy);
        return set_wca(hwnd, &data) != FALSE;
    };

    auto disable_legacy_blur = [&]() noexcept {
        DWM_BLURBEHIND bb{DWM_BB_ENABLE | DWM_BB_BLURREGION, FALSE, nullptr, FALSE};
        (void)::DwmEnableBlurBehindWindow(hwnd, &bb);
        (void)apply_wca_policy(AccentState::Disabled, 0, 0);
    };

    if (mode == WindowBackdropMode::Opaque) {
        const uint32_t dwm_none = 1u;
        (void)::DwmSetWindowAttribute(
            hwnd, kDwmwaSystemBackdropType, &dwm_none, sizeof(dwm_none));
        const MARGINS margins =
            (is_resizable_top_level && extend_glass_frame) ? MARGINS{0, 0, 0, 1} : MARGINS{0, 0, 0, 0};
        const HRESULT hr_m = ::DwmExtendFrameIntoClientArea(hwnd, &margins);
        disable_legacy_blur();
        return SUCCEEDED(hr_m);
    }

    // For WindowBackdropMode::Blur ("blur" frosted-glass style) and WindowBackdropMode::Acrylic
    // ("win11" style, independent of Explorer/Progman):
    // 1. First reset DWMWA_SYSTEMBACKDROP_TYPE = DWMSBT_NONE (1) BEFORE extending glass margins.
    // 2. Extend the DWM glass frame across the entire client area ({-1, -1, -1, -1}).
    // 3. Pass a dummy empty HRGN (CreateRectRgn(0, 0, -1, -1)) with DWM_BB_ENABLE | DWM_BB_BLURREGION
    //    to DwmEnableBlurBehindWindow so DWM enables per-pixel alpha composition without activating
    //    the legacy Vista full-window DWM_BLURBEHIND shader that overrides WCA_ACCENT_POLICY on Win11.
    // 4. For Blur: apply WCA AccentState::EnableBlurBehind (3) with flags = 0u and gradient_color = 0.
    //    For Acrylic ("win11" panels/taskbar): apply WCA AccentState::EnableAcrylicBlurBehind (4)
    //    with minimal alpha (0.01f) for wide-radius diffuse Acrylic blur without double-tinting.
    const uint32_t dwm_none = 1u; // DWMSBT_NONE
    (void)::DwmSetWindowAttribute(
        hwnd, kDwmwaSystemBackdropType, &dwm_none, sizeof(dwm_none));

    const MARGINS glass_margins = extend_glass_frame
        ? MARGINS{-1, -1, -1, -1}
        : MARGINS{0, 0, 0, 0};
    const HRESULT hr_glass = ::DwmExtendFrameIntoClientArea(hwnd, &glass_margins);
    if (FAILED(hr_glass)) {
        return false;
    }

    HRGN empty_rgn = ::CreateRectRgn(0, 0, -1, -1);
    DWM_BLURBEHIND bb{};
    bb.dwFlags = DWM_BB_ENABLE | DWM_BB_BLURREGION;
    bb.fEnable = TRUE;
    bb.hRgnBlur = empty_rgn;
    bb.fTransitionOnMaximized = FALSE;
    (void)::DwmEnableBlurBehindWindow(hwnd, &bb);
    if (empty_rgn != nullptr) {
        ::DeleteObject(empty_rgn);
    }

    if (is_resizable_top_level && extend_glass_frame) {
        // On Win11 uDWM, expanding an inactive WS_THICKFRAME window from Opaque ({0,0,0,1})
        // back to full glass ({-1,-1,-1,-1}) leaves a stale solid inactive NC backdrop over
        // the glass sheet until focus changes. Toggling DWMSBT_TRANSIENTWINDOW -> DWMSBT_NONE
        // synchronously drops that stale NC backdrop before WCA attaches Blur / Acrylic.
        const uint32_t dwm_transient = 3u; // DWMSBT_TRANSIENTWINDOW
        (void)::DwmSetWindowAttribute(
            hwnd, kDwmwaSystemBackdropType, &dwm_transient, sizeof(dwm_transient));
        (void)::DwmSetWindowAttribute(
            hwnd, kDwmwaSystemBackdropType, &dwm_none, sizeof(dwm_none));
    }

    // Reset WCA_ACCENT_POLICY to Disabled before applying Blur/Acrylic so uDWM's
    // CWindowData::SetAccentPolicy cannot short-circuit as a no-op when re-applying an
    // identical policy after a GPU driver reset (especially on hidden flyouts).
    (void)apply_wca_policy(AccentState::Disabled, 0u, 0x00000000u);

    if (mode == WindowBackdropMode::Blur) {
        return apply_wca_policy(AccentState::EnableBlurBehind, 0u, 0x00000000u);
    }

    ColorRgba acrylic_tint = tint_color;
    acrylic_tint.a = 0.01f;
    if (apply_wca_policy(
            AccentState::EnableAcrylicBlurBehind,
            2u,
            PackAbgrColor(acrylic_tint, 0.01f))) {
        return true;
    }

    return apply_wca_policy(AccentState::EnableBlurBehind, 0u, 0x00000000u);
}

bool Win32Window::SetWindowCornerPreference(HWND hwnd, WindowCornerMode corner_mode) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    // DWMWA_WINDOW_CORNER_PREFERENCE = 33
    constexpr DWORD kDwmwaWindowCornerPreference = 33;
    const auto pref = static_cast<uint32_t>(corner_mode);
    return SUCCEEDED(::DwmSetWindowAttribute(
        hwnd, kDwmwaWindowCornerPreference, &pref, sizeof(pref)));
}

bool Win32Window::SetWindowDarkMode(HWND hwnd, bool dark_mode) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    // DWMWA_USE_IMMERSIVE_DARK_MODE = 20
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    const BOOL value = dark_mode ? TRUE : FALSE;
    return SUCCEEDED(::DwmSetWindowAttribute(
        hwnd, kDwmwaUseImmersiveDarkMode, &value, sizeof(value)));
}

bool Win32Window::SetWindowCloaked(HWND hwnd, bool cloaked) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    // DWMWA_CLOAK = 13
    constexpr DWORD kDwmwaCloak = 13;
    const BOOL value = cloaked ? TRUE : FALSE;
    return SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaCloak, &value, sizeof(value)));
}

std::optional<LRESULT> Win32Window::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    if (message_callback_) {
        if (auto result = message_callback_(hwnd_, msg, wparam, lparam); result.has_value()) {
            return result;
        }
    }

    switch (msg) {
        case WM_ERASEBKGND: {
            // Zero-fill any GDI redirection bitmap (0x00000000 = transparent on DWM glass sheet,
            // and flash-free dark base when opaque) without allocating GDI brushes.
            if (wparam != 0 && hwnd_ != nullptr &&
                (::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) == 0) {
                RECT rc{};
                if (::GetClientRect(hwnd_, &rc)) {
                    ::PatBlt(
                        reinterpret_cast<HDC>(wparam),
                        rc.left,
                        rc.top,
                        rc.right - rc.left,
                        rc.bottom - rc.top,
                        BLACKNESS);
                }
            }
            return 1;
        }

        case WM_PAINT:
            OnPaint();
            return 0;

        case WM_DPICHANGED: {
            const uint32_t new_dpi = LOWORD(wparam);
            dpi_ = new_dpi > 0 ? new_dpi : kDefaultSystemDpi;
            if (lparam != 0) {
                const auto* suggested = reinterpret_cast<const RECT*>(lparam);
                OnDpiChanged(dpi_, FromWin32Rect(*suggested));
            }
            return 0;
        }

        default:
            return std::nullopt;
    }
}

void Win32Window::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    SetBounds(suggested_rect, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    if (dpi_changed_callback_) {
        dpi_changed_callback_(new_dpi, suggested_rect);
    }
}

void Win32Window::OnPaint() {
    if (hwnd_) {
        PAINTSTRUCT ps{};
        ::BeginPaint(hwnd_, &ps);
        ::EndPaint(hwnd_, &ps);
    }
}

LRESULT CALLBACK Win32Window::StaticWndProc(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    Win32Window* self = nullptr;

    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        if (cs && cs->lpCreateParams) {
            self = static_cast<Win32Window*>(cs->lpCreateParams);
            self->hwnd_ = hwnd;
            self->dpi_ = GetDpiForWindowSafe(hwnd);
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    } else {
        self = reinterpret_cast<Win32Window*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->DispatchInstanceMessage(hwnd, msg, wparam, lparam);
    }

    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT Win32Window::DispatchInstanceMessage(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    if (msg == WM_CREATE) {
        OnCreate();
    } else if (msg == WM_DESTROY) {
        OnDestroy();
    }

    if (auto handled = HandleMessage(msg, wparam, lparam); handled.has_value()) {
        if (msg == WM_NCDESTROY) {
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            hwnd_ = nullptr;
        }
        return *handled;
    }

    if (msg == WM_NCDESTROY) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
    }

    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace liteshell::os
