#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 5.1 System Native Window Backdrop Composition Modes (Acrylic / Blur / Opaque)
// ============================================================================

enum class WindowBackdropMode : uint8_t {
    Opaque = 0,
    Blur = 1,
    Acrylic = 2,
};

[[nodiscard]] WindowBackdropMode ParseWindowBackdropMode(
    std::string_view mode_str,
    WindowBackdropMode fallback = WindowBackdropMode::Blur) noexcept;

[[nodiscard]] WindowBackdropMode ParseWindowBackdropMode(
    std::wstring_view mode_str,
    WindowBackdropMode fallback = WindowBackdropMode::Blur) noexcept;

enum class WindowCornerMode : uint32_t {
    Default = 0,    // DWMWCP_DEFAULT
    DoNotRound = 1, // DWMWCP_DONOTROUND
    Round = 2,      // DWMWCP_ROUND
    RoundSmall = 3, // DWMWCP_ROUNDSMALL
};

struct WindowCreateParams {
    std::wstring class_name;
    std::wstring window_name;
    DWORD style = WS_POPUP;
    DWORD ex_style = WS_EX_TOOLWINDOW;
    RectI bounds{0, 0, 0, 0};
    HWND parent = nullptr;
    HMENU menu = nullptr;
    HICON icon = nullptr;
    HCURSOR cursor = nullptr;
    UINT class_style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    bool accept_drop_files = false;
};

// ============================================================================
// Win32 Top-Level Window Base Class (Per-Monitor DPI V2 + DWM Composition)
// ============================================================================

class Win32Window {
public:
    using MessageCallback = std::function<std::optional<LRESULT>(HWND, UINT, WPARAM, LPARAM)>;
    using DpiChangedCallback = std::function<void(uint32_t new_dpi, const RectI& suggested_rect)>;

    Win32Window() = default;
    virtual ~Win32Window() noexcept;

    Win32Window(const Win32Window&) = delete;
    Win32Window& operator=(const Win32Window&) = delete;
    Win32Window(Win32Window&&) = delete;
    Win32Window& operator=(Win32Window&&) = delete;

    [[nodiscard]] bool Create(const WindowCreateParams& params);
    void Destroy() noexcept;

    [[nodiscard]] HWND GetHwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsValid() const noexcept {
        return hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE;
    }

    void Show(int cmd_show = SW_SHOWNOACTIVATE) noexcept;
    void Hide() noexcept;
    void HideNoActivate() noexcept;
    [[nodiscard]] bool IsVisible() const noexcept;
    bool ForceActivateWindow() noexcept;
    static bool ForceActivateWindow(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsTaskbarWindowClassName(std::wstring_view cls_name) noexcept;
    [[nodiscard]] static bool IsTaskbarWindowHandle(HWND hwnd) noexcept;
    [[nodiscard]] static bool IsCursorOnTaskbarWindow(POINT pt) noexcept;

    void SetBounds(
        const RectI& bounds,
        UINT flags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER) noexcept;
    void SetZOrder(HWND insert_after, UINT extra_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) noexcept;

    [[nodiscard]] RectI GetWindowBounds() const noexcept;
    [[nodiscard]] RectI GetClientBounds() const noexcept;
    [[nodiscard]] SizeI GetClientSizePx() const noexcept;
    [[nodiscard]] SizeF GetClientSizeDip() const noexcept;

    // Per-Monitor DPI V2 Conversion Helpers
    [[nodiscard]] uint32_t GetDpi() const noexcept { return dpi_; }
    [[nodiscard]] float GetScaleFactor() const noexcept { return GetDpiScaleFactor(dpi_); }
    [[nodiscard]] int32_t DipToPx(float dip) const noexcept { return DipToPhysical(dip, dpi_); }
    [[nodiscard]] float PxToDip(int32_t px) const noexcept { return PhysicalToDip(px, dpi_); }
    [[nodiscard]] RectI DipToPxRect(const RectF& dip_rect) const noexcept;
    [[nodiscard]] RectF PxToDipRect(const RectI& px_rect) const noexcept;

    // DWM Composition & Backdrop Material Helpers
    bool ApplyBackdropMaterial(
        WindowBackdropMode mode,
        ColorRgba tint_color = ColorRgba{0.10f, 0.10f, 0.12f, 0.78f},
        bool extend_glass_frame = true) noexcept;
    bool SetCornerPreference(WindowCornerMode corner_mode) noexcept;
    bool SetDarkModeAttribute(bool dark_mode) noexcept;
    bool SetCloaked(bool cloaked) noexcept;

    void SetMessageCallback(MessageCallback callback);
    void SetDpiChangedCallback(DpiChangedCallback callback);

    // Static Utility Helpers
    [[nodiscard]] static uint32_t GetDpiForWindowSafe(HWND hwnd) noexcept;
    [[nodiscard]] static uint32_t GetDpiForMonitorSafe(HMONITOR monitor) noexcept;
    [[nodiscard]] static RectI FromWin32Rect(const RECT& rc) noexcept {
        return RectI{rc.left, rc.top, rc.right, rc.bottom};
    }
    [[nodiscard]] static RECT ToWin32Rect(const RectI& rc) noexcept {
        return RECT{rc.left, rc.top, rc.right, rc.bottom};
    }

    static bool ApplyWindowBackdrop(
        HWND hwnd,
        WindowBackdropMode mode,
        ColorRgba tint_color = ColorRgba{0.10f, 0.10f, 0.12f, 0.78f},
        bool extend_glass_frame = true) noexcept;
    static bool SetWindowCornerPreference(HWND hwnd, WindowCornerMode corner_mode) noexcept;
    static bool SetWindowDarkMode(HWND hwnd, bool dark_mode) noexcept;
    static bool SetWindowCloaked(HWND hwnd, bool cloaked) noexcept;

protected:
    virtual std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam);
    virtual void OnCreate() {}
    virtual void OnDestroy() {}
    virtual void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect);
    virtual void OnPaint();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;
    LRESULT DispatchInstanceMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;

    HWND hwnd_ = nullptr;
    std::wstring class_name_;
    uint32_t dpi_ = kDefaultSystemDpi;
    WindowBackdropMode backdrop_mode_ = WindowBackdropMode::Opaque;
    ColorRgba backdrop_tint_{0.10f, 0.10f, 0.12f, 0.78f};
    MessageCallback message_callback_;
    DpiChangedCallback dpi_changed_callback_;
};

} // namespace liteshell::os

namespace liteshell {
using os::ParseWindowBackdropMode;
using os::Win32Window;
using os::WindowBackdropMode;
using os::WindowCornerMode;
using os::WindowCreateParams;
} // namespace liteshell
