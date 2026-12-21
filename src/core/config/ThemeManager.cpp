#include "os/pch.h"
#include "core/config/ThemeManager.h"
#include "os/system/PowerAndSession.h"
#include "os/window/Win32Window.h"

namespace liteshell::core {

namespace {

inline constexpr wchar_t kThemeBroadcastWndClass[] = L"LiteShell_ThemeBroadcastListenerWnd";

// Windows 11 24H2+ Energy Saver notification GUID (winnt.h GUID_ENERGY_SAVER_STATUS)
inline constexpr GUID kGuidEnergySaverStatus = {
    0x550e8400, 0xe29b, 0x41d4, {0xa7, 0x16, 0x44, 0x66, 0x55, 0x44, 0x00, 0x00}
};

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif

std::once_flag g_register_theme_broadcast_class_once;
std::atomic<uint64_t> g_power_saver_transparency_override_epoch{0};
std::atomic<bool> g_power_saver_transparency_override_mutated_reg{false};

void EnsureThemeBroadcastClassRegistered(WNDPROC wnd_proc) noexcept {
    std::call_once(g_register_theme_broadcast_class_once, [wnd_proc]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kThemeBroadcastWndClass;
        ::RegisterClassExW(&wc);
    });
}

struct HsvColor {
    float h = 0.0f; // [0, 360)
    float s = 0.0f; // [0, 1]
    float v = 0.0f; // [0, 1]
};

[[nodiscard]] HsvColor RgbToHsv(const ColorRgba& c) noexcept {
    const float r = std::clamp(c.r, 0.0f, 1.0f);
    const float g = std::clamp(c.g, 0.0f, 1.0f);
    const float b = std::clamp(c.b, 0.0f, 1.0f);

    const float cmax = (std::max)({r, g, b});
    const float cmin = (std::min)({r, g, b});
    const float delta = cmax - cmin;

    HsvColor out{};
    out.v = cmax;
    out.s = (cmax > 1e-5f) ? (delta / cmax) : 0.0f;
    if (delta <= 1e-5f) {
        out.h = 0.0f;
        return out;
    }

    if (cmax == r) {
        out.h = 60.0f * std::fmod(((g - b) / delta) + 6.0f, 6.0f);
    } else if (cmax == g) {
        out.h = 60.0f * (((b - r) / delta) + 2.0f);
    } else {
        out.h = 60.0f * (((r - g) / delta) + 4.0f);
    }
    if (out.h < 0.0f) {
        out.h += 360.0f;
    }
    return out;
}

[[nodiscard]] ColorRgba HsvToRgb(HsvColor hsv, float alpha = 1.0f) noexcept {
    float h = std::fmod(hsv.h, 360.0f);
    if (h < 0.0f) {
        h += 360.0f;
    }
    const float s = std::clamp(hsv.s, 0.0f, 1.0f);
    const float v = std::clamp(hsv.v, 0.0f, 1.0f);

    const float chroma = v * s;
    const float x = chroma * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    const float m = v - chroma;

    float r1 = 0.0f;
    float g1 = 0.0f;
    float b1 = 0.0f;
    if (h < 60.0f) {
        r1 = chroma; g1 = x;      b1 = 0.0f;
    } else if (h < 120.0f) {
        r1 = x;      g1 = chroma; b1 = 0.0f;
    } else if (h < 180.0f) {
        r1 = 0.0f;   g1 = chroma; b1 = x;
    } else if (h < 240.0f) {
        r1 = 0.0f;   g1 = x;      b1 = chroma;
    } else if (h < 300.0f) {
        r1 = x;      g1 = 0.0f;   b1 = chroma;
    } else {
        r1 = chroma; g1 = 0.0f;   b1 = x;
    }
    return ColorRgba{
        std::clamp(r1 + m, 0.0f, 1.0f),
        std::clamp(g1 + m, 0.0f, 1.0f),
        std::clamp(b1 + m, 0.0f, 1.0f),
        std::clamp(alpha, 0.0f, 1.0f),
    };
}

// WCAG 2.1 sRGB relative luminance in [0, 1].
[[nodiscard]] float RelativeLuminance(const ColorRgba& c) noexcept {
    auto to_linear = [](float ch) noexcept -> float {
        ch = std::clamp(ch, 0.0f, 1.0f);
        return (ch <= 0.04045f) ? (ch / 12.92f) : std::pow((ch + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * to_linear(c.r) + 0.7152f * to_linear(c.g) + 0.0722f * to_linear(c.b);
}

// Derives a hue-preserving, WCAG-calibrated accent text color for translucent glass surfaces:
// - Dark mode: starts from vibrant Light2 and raises value/relaxes saturation only as far as
//   needed to reach relative luminance >= 0.52 (crisp & luminous without chalky white shift).
// - Light mode: starts from Dark1 and deepens value only as far as needed to reach
//   relative luminance <= 0.11 (rich & crisp on light frosted glass).
[[nodiscard]] ColorRgba ComputeAccentTextFill(
    const SystemAccentPalette& pal,
    bool is_dark_mode) noexcept {
    if (is_dark_mode) {
        constexpr float kDarkMinLum = 0.52f;
        ColorRgba col = pal.light2;
        col.a = 1.0f;
        if (RelativeLuminance(col) >= kDarkMinLum) {
            return col;
        }
        const HsvColor hsv = RgbToHsv(col);
        const ColorRgba max_v = HsvToRgb(HsvColor{hsv.h, hsv.s, 1.0f}, 1.0f);
        if (RelativeLuminance(max_v) >= kDarkMinLum) {
            float lo = hsv.v;
            float hi = 1.0f;
            for (int i = 0; i < 12; ++i) {
                const float mid = 0.5f * (lo + hi);
                if (RelativeLuminance(HsvToRgb(HsvColor{hsv.h, hsv.s, mid}, 1.0f)) < kDarkMinLum) {
                    lo = mid;
                } else {
                    hi = mid;
                }
            }
            return HsvToRgb(HsvColor{hsv.h, hsv.s, hi}, 1.0f);
        }
        float lo = 0.0f;
        float hi = hsv.s;
        for (int i = 0; i < 12; ++i) {
            const float mid = 0.5f * (lo + hi);
            if (RelativeLuminance(HsvToRgb(HsvColor{hsv.h, mid, 1.0f}, 1.0f)) < kDarkMinLum) {
                hi = mid;
            } else {
                lo = mid;
            }
        }
        return HsvToRgb(HsvColor{hsv.h, lo, 1.0f}, 1.0f);
    }

    constexpr float kLightMaxLum = 0.11f;
    ColorRgba col = pal.dark1;
    col.a = 1.0f;
    if (RelativeLuminance(col) <= kLightMaxLum) {
        return col;
    }
    const HsvColor hsv = RgbToHsv(col);
    float lo = 0.05f;
    float hi = hsv.v;
    for (int i = 0; i < 12; ++i) {
        const float mid = 0.5f * (lo + hi);
        if (RelativeLuminance(HsvToRgb(HsvColor{hsv.h, hsv.s, mid}, 1.0f)) > kLightMaxLum) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    return HsvToRgb(HsvColor{hsv.h, hsv.s, lo}, 1.0f);
}

[[nodiscard]] bool ColorsApproximatelyEqual(const ColorRgba& a, const ColorRgba& b, float eps = 4.0f / 255.0f) noexcept {
    return std::fabs(a.r - b.r) <= eps &&
           std::fabs(a.g - b.g) <= eps &&
           std::fabs(a.b - b.b) <= eps;
}

[[nodiscard]] uint8_t ColorChannelToByte(float v) noexcept {
    return static_cast<uint8_t>(std::clamp(std::lround(v * 255.0f), 0L, 255L));
}

[[nodiscard]] DWORD EncodeDwmAbgrColor(const ColorRgba& c) noexcept {
    const DWORD r = ColorChannelToByte(c.r);
    const DWORD g = ColorChannelToByte(c.g);
    const DWORD b = ColorChannelToByte(c.b);
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

[[nodiscard]] DWORD EncodeDwmColorizationArgb(const ColorRgba& c) noexcept {
    const DWORD r = ColorChannelToByte(c.r);
    const DWORD g = ColorChannelToByte(c.g);
    const DWORD b = ColorChannelToByte(c.b);
    return 0xC4000000u | (r << 16) | (g << 8) | b;
}

[[nodiscard]] bool WriteRegistryDwordValue(
    HKEY hkey,
    const wchar_t* value_name,
    DWORD value) noexcept {
    return ::RegSetValueExW(
               hkey,
               value_name,
               0,
               REG_DWORD,
               reinterpret_cast<const BYTE*>(&value),
               sizeof(value)) == ERROR_SUCCESS;
}

[[nodiscard]] bool WriteRegistrySzValue(
    HKEY hkey,
    const wchar_t* value_name,
    const wchar_t* value) noexcept {
    if (value == nullptr) {
        return false;
    }
    const DWORD cb_data = static_cast<DWORD>((std::wcslen(value) + 1u) * sizeof(wchar_t));
    return ::RegSetValueExW(
               hkey,
               value_name,
               0,
               REG_SZ,
               reinterpret_cast<const BYTE*>(value),
               cb_data) == ERROR_SUCCESS;
}

struct WnfStateName {
    ULONG data[2];
};

// Session-scoped WNF state subscribed by uDWM.dll!CWindowList::RegisterTransparencySystemPolicyChangeEvent.
// Normally published by explorer.exe (twinui.pcshell.dll) at logon; without it on cold boot,
// uDWM's CWindowList+0x2BA (m_fTransparencyPolicyEnabled) stays 0 and forces #FF000000 solid black
// behind all WCA_ACCENT_POLICY Blur / Acrylic / SystemBackdrop windows.
inline constexpr WnfStateName kWnfImsnTransparencyPolicy{0xA3BC4035u, 0x0F950324u};

using NtQueryWnfStateDataFn = LONG(NTAPI*)(
    const WnfStateName* state_name,
    const void* type_id,
    const void* explicit_scope,
    ULONG* change_stamp,
    void* buffer,
    ULONG* buffer_size);

using NtUpdateWnfStateDataFn = LONG(NTAPI*)(
    const WnfStateName* state_name,
    const void* buffer,
    ULONG length,
    const void* type_id,
    const void* explicit_scope,
    ULONG matching_change_stamp,
    ULONG check_stamp);

} // namespace

ThemeManager::ThemeManager() = default;

ThemeManager::~ThemeManager() {
    Shutdown();
}

bool ThemeManager::Initialize(
    ConfigCenter* config_center,
    EventBus* event_bus,
    bool create_broadcast_window,
    ThreadPool* thread_pool) {
    Shutdown();

    config_center_ = config_center;
    event_bus_ = event_bus;

    const ThemeConfig initial_cfg =
        (config_center_ != nullptr) ? config_center_->GetThemeConfig() : ThemeConfig{};

    ResolvedTheme initial_resolved{};
    {
        std::unique_lock<std::shared_mutex> lock(theme_mutex_);
        resolved_theme_ = ComputeResolvedTheme(initial_cfg);
        initial_resolved = resolved_theme_;
    }

    wallpaper_thumb_cache_.Initialize(thread_pool, event_bus_);
    wallpaper_thumb_cache_.RequestRefresh(initial_resolved);

    if (create_broadcast_window) {
        (void)CreateBroadcastListenerWindow();
    }

    // Re-resolve after power notification registration (which may synchronously report
    // an active OS Energy Saver state) and publish WNF_IMSN_TRANSPARENCYPOLICY so uDWM
    // reflects the effective policy on cold boot before shell windows apply backdrops.
    {
        const ResolvedTheme synced_resolved = ComputeResolvedTheme(initial_cfg);
        std::unique_lock<std::shared_mutex> lock(theme_mutex_);
        resolved_theme_ = synced_resolved;
        initial_resolved = synced_resolved;
    }
    (void)PublishSystemTransparencyPolicy(initial_resolved.system_transparency_enabled);

    if (event_bus_ != nullptr) {
        config_reload_sub_ = event_bus_->SubscribeScoped<events::ConfigReloadedEvent>(
            [this](const events::ConfigReloadedEvent& evt) {
                if (HasReloadDomain(evt.domainMask, ConfigReloadDomain::Theme)) {
                    RefreshTheme(/*force_broadcast=*/false);
                }
            });
        system_status_sub_ = event_bus_->SubscribeScoped<events::SystemStatusChangedEvent>(
            [this](const events::SystemStatusChangedEvent&) {
                RefreshTheme(/*force_broadcast=*/false);
            });
    }

    initialized_ = true;
    return true;
}

void ThemeManager::Shutdown() noexcept {
    const bool was_initialized = std::exchange(initialized_, false);
    wallpaper_thumb_cache_.Shutdown();
    config_reload_sub_.Reset();
    system_status_sub_.Reset();
    DestroyBroadcastListenerWindow();

    if (was_initialized && !os::PowerAndSession::IsOsPowerSaverActive()) {
        // Restore uDWM's session transparency policy to the user's registry preference
        // so exiting Dev mode while custom power saver was active does not leave explorer opaque.
        (void)PublishSystemTransparencyPolicy(QuerySystemTransparencyEnabled());
    }

    std::unique_lock<std::shared_mutex> lock(theme_mutex_);
    brush_update_callback_ = nullptr;
    config_center_ = nullptr;
    event_bus_ = nullptr;
}

void ThemeManager::SetBrushUpdateCallback(BrushUpdateCallback callback) {
    ResolvedTheme snapshot;
    {
        std::unique_lock<std::shared_mutex> lock(theme_mutex_);
        brush_update_callback_ = callback;
        snapshot = resolved_theme_;
    }

    if (callback) {
        try {
            callback(snapshot);
        } catch (...) {
        }
    }
}

ResolvedTheme ThemeManager::GetResolvedTheme() const {
    std::shared_lock<std::shared_mutex> lock(theme_mutex_);
    return resolved_theme_;
}

bool ThemeManager::IsDarkMode() const noexcept {
    std::shared_lock<std::shared_mutex> lock(theme_mutex_);
    return resolved_theme_.is_dark_mode;
}

ColorRgba ThemeManager::GetAccentColor() const noexcept {
    std::shared_lock<std::shared_mutex> lock(theme_mutex_);
    return resolved_theme_.accent_color;
}

uint32_t ThemeManager::GetAccentColorRgba() const noexcept {
    std::shared_lock<std::shared_mutex> lock(theme_mutex_);
    return resolved_theme_.accent_color_rgba;
}

ThemePalette ThemeManager::GetActivePalette() const noexcept {
    std::shared_lock<std::shared_mutex> lock(theme_mutex_);
    return resolved_theme_.palette;
}

std::shared_ptr<const CachedDesktopWallpaperThumb> ThemeManager::GetDesktopWallpaperThumb() const noexcept {
    return wallpaper_thumb_cache_.GetSnapshot();
}

bool ThemeManager::IsDesktopWallpaperThumbPendingFor(
    std::wstring_view path,
    uint32_t main_w,
    uint32_t main_h,
    WallpaperFitMode fit_mode,
    uint32_t fallback_solid_rgba) const noexcept {
    return wallpaper_thumb_cache_.IsPendingFor(path, main_w, main_h, fit_mode, fallback_solid_rgba);
}

bool ThemeManager::IsDesktopWallpaperThumbPendingForPath(std::wstring_view path) const noexcept {
    return wallpaper_thumb_cache_.IsPendingForPath(path);
}

bool ThemeManager::IsDesktopWallpaperThumbPendingForPathAndOrientation(
    std::wstring_view path,
    bool is_portrait) const noexcept {
    return wallpaper_thumb_cache_.IsPendingForPathAndOrientation(path, is_portrait);
}

void ThemeManager::RefreshDesktopWallpaperThumbCache() {
    const ResolvedTheme snapshot = GetResolvedTheme();
    wallpaper_thumb_cache_.RequestRefresh(snapshot);
}

bool ThemeManager::RefreshTheme(bool force_broadcast) {
    const ThemeConfig cfg =
        (config_center_ != nullptr) ? config_center_->GetThemeConfig() : ThemeConfig{};
    const ResolvedTheme next_theme = ComputeResolvedTheme(cfg);

    BrushUpdateCallback brush_cb;
    bool changed = false;
    bool wallpaper_changed = false;
    bool fallback_color_changed = false;
    bool shortcut_arrow_changed = false;
    bool material_changed = false;
    bool ui_palette_changed = false;

    {
        std::unique_lock<std::shared_mutex> lock(theme_mutex_);
        fallback_color_changed =
            (next_theme.fallback_solid_color != resolved_theme_.fallback_solid_color);
        wallpaper_changed =
            (next_theme.wallpaper_mode != resolved_theme_.wallpaper_mode) ||
            (next_theme.wallpaper_fit_mode != resolved_theme_.wallpaper_fit_mode) ||
            (next_theme.landscape_wallpaper_path != resolved_theme_.landscape_wallpaper_path) ||
            (next_theme.portrait_wallpaper_path != resolved_theme_.portrait_wallpaper_path) ||
            fallback_color_changed;

        shortcut_arrow_changed =
            (next_theme.show_shortcut_arrow != resolved_theme_.show_shortcut_arrow);

        material_changed =
            force_broadcast ||
            (next_theme.is_dark_mode != resolved_theme_.is_dark_mode) ||
            (next_theme.system_transparency_enabled != resolved_theme_.system_transparency_enabled) ||
            (next_theme.material_style != resolved_theme_.material_style) ||
            (std::fabs(next_theme.corner_radius_dip - resolved_theme_.corner_radius_dip) > 0.01f);

        ui_palette_changed =
            material_changed ||
            (next_theme.accent_base != resolved_theme_.accent_base) ||
            (next_theme.accent_color != resolved_theme_.accent_color) ||
            (next_theme.accent_light != resolved_theme_.accent_light) ||
            (next_theme.accent_dark != resolved_theme_.accent_dark) ||
            (next_theme.accent_text_fill != resolved_theme_.accent_text_fill) ||
            (next_theme.accent_color_rgba != resolved_theme_.accent_color_rgba) ||
            (next_theme.palette != resolved_theme_.palette) ||
            (next_theme.font_family != resolved_theme_.font_family) ||
            (next_theme.cjk_fallback_font != resolved_theme_.cjk_fallback_font) ||
            (next_theme.icon_font_family != resolved_theme_.icon_font_family) ||
            (std::fabs(next_theme.base_font_size_dip - resolved_theme_.base_font_size_dip) > 0.01f);

        changed = (next_theme != resolved_theme_);
        if (changed) {
            resolved_theme_ = next_theme;
        }
        brush_cb = brush_update_callback_;
    }

    // Keep uDWM's session WNF_IMSN_TRANSPARENCYPOLICY synchronized with the effective
    // transparency policy (OS Personalize\EnableTransparency suppressed while Energy/Power Saver
    // is active, matching native Win11 behavior when explorer.exe is not running).
    (void)PublishSystemTransparencyPolicy(next_theme.system_transparency_enabled);

    if (!changed && !force_broadcast) {
        return false;
    }

    if (wallpaper_changed || force_broadcast) {
        wallpaper_thumb_cache_.RequestRefresh(next_theme);
    }

    // 1. Update global BrushAndFontCache in-place first when UI palette/typography or
    //    ThemeBrushRole::WallpaperFallback changed.
    if (brush_cb && (ui_palette_changed || fallback_color_changed)) {
        try {
            brush_cb(next_theme);
        } catch (...) {
        }
    }

    // 2. Broadcast ThemeAndMaterialChangedEvent to all top-level windows and modules.
    if (event_bus_ != nullptr) {
        events::ThemeAndMaterialChangedEvent evt{};
        evt.isDarkMode = next_theme.is_dark_mode;
        evt.accentColorRgba = next_theme.accent_color_rgba;
        evt.wallpaperChanged = wallpaper_changed;
        evt.shortcutArrowChanged = shortcut_arrow_changed;
        evt.materialChanged = material_changed;
        evt.uiPaletteChanged = ui_palette_changed;

        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(evt);
        } else {
            event_bus_->PostToMainThread(evt);
        }
    }

    return true;
}

bool ThemeManager::ReapplyAllWindowMaterials(bool force_republish_wnf) {
    if (force_republish_wnf) {
        const bool effective_transparency = QueryEffectiveTransparencyEnabled();
        (void)PublishSystemTransparencyPolicy(effective_transparency, /*force_update=*/true);
    }
    return RefreshTheme(/*force_broadcast=*/true);
}

bool ThemeManager::HandleSystemBroadcastMessage(
    UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DWMCOMPOSITIONCHANGED) {
        return ReapplyAllWindowMaterials(/*force_republish_wnf=*/true);
    }

    if (msg == WM_DWMCOLORIZATIONCOLORCHANGED) {
        return RefreshTheme(/*force_broadcast=*/false);
    }

    if (msg == WM_SYSCOLORCHANGE) {
        SyncExternalSystemChangesToConfig(/*sync_color_mode=*/false, /*sync_wallpaper=*/true);
        return RefreshTheme(/*force_broadcast=*/false);
    }

    if (msg == WM_THEMECHANGED) {
        SyncExternalSystemChangesToConfig(/*sync_color_mode=*/true, /*sync_wallpaper=*/true);
        return RefreshTheme(/*force_broadcast=*/false);
    }

    if (msg == WM_SETTINGCHANGE) {
        os::PowerAndSession::InvalidateSystemUiAnimationCache();
        if (wParam == SPI_SETDESKWALLPAPER) {
            SyncExternalSystemChangesToConfig(/*sync_color_mode=*/false, /*sync_wallpaper=*/true);
            return RefreshTheme(/*force_broadcast=*/false);
        }
        if (wParam == SPI_SETHIGHCONTRAST) {
            return RefreshTheme(/*force_broadcast=*/false);
        }
        if (lParam != 0) {
            const auto* setting_name = reinterpret_cast<const wchar_t*>(lParam);
            if (::_wcsicmp(setting_name, L"ImmersiveColorSet") == 0 ||
                ::_wcsicmp(setting_name, L"WindowsThemeElement") == 0) {
                SyncExternalSystemChangesToConfig(
                    /*sync_color_mode=*/true,
                    /*sync_wallpaper=*/::_wcsicmp(setting_name, L"WindowsThemeElement") == 0);
                return RefreshTheme(/*force_broadcast=*/false);
            }
            if (::_wcsicmp(setting_name, L"ColorPrevalence") == 0 ||
                ::_wcsicmp(setting_name, L"WindowMetrics") == 0) {
                return RefreshTheme(/*force_broadcast=*/false);
            }
        }
    }

    if (msg == WM_POWERBROADCAST) {
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
            if (pbs->DataLength >= sizeof(DWORD)) {
                DWORD value = 0;
                std::memcpy(&value, pbs->Data, sizeof(value));
                if (pbs->PowerSetting == kGuidEnergySaverStatus ||
                    pbs->PowerSetting == GUID_POWER_SAVING_STATUS) {
                    const bool prev_os_saver = os::PowerAndSession::IsOsPowerSaverActive();
                    if (pbs->PowerSetting == kGuidEnergySaverStatus) {
                        os::PowerAndSession::UpdateOsEnergySaverStatus(value != 0u);
                    } else {
                        os::PowerAndSession::UpdateOsPowerSavingStatus(value != 0u);
                    }
                    const bool theme_changed = RefreshTheme(/*force_broadcast=*/false);
                    const bool next_os_saver = os::PowerAndSession::IsOsPowerSaverActive();
                    if (event_bus_ != nullptr && next_os_saver != prev_os_saver) {
                        event_bus_->Publish(events::SystemStatusChangedEvent{});
                    }
                    return theme_changed;
                }
            }
        } else if (wParam == PBT_APMPOWERSTATUSCHANGE ||
                   wParam == PBT_APMRESUMEAUTOMATIC ||
                   wParam == PBT_APMRESUMESUSPEND) {
            os::PowerAndSession::RefreshOsPowerSaverFallback();
            os::PowerAndSession::InvalidateSystemUiAnimationCache();
            return RefreshTheme(/*force_broadcast=*/false);
        }
    }

    return false;
}

bool ThemeManager::ApplyWindowMaterial(
    HWND hwnd,
    ShellSurfaceKind surface_kind,
    bool apply_rounded_corners,
    bool extend_glass_frame) const noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    ResolvedTheme theme_snapshot;
    {
        std::shared_lock<std::shared_mutex> lock(theme_mutex_);
        theme_snapshot = resolved_theme_;
    }

    (void)os::Win32Window::SetWindowDarkMode(hwnd, theme_snapshot.is_dark_mode);

    const os::WindowCornerMode corner_mode =
        (apply_rounded_corners && theme_snapshot.corner_radius_dip > 0.5f)
            ? os::WindowCornerMode::Round
            : os::WindowCornerMode::DoNotRound;
    (void)os::Win32Window::SetWindowCornerPreference(hwnd, corner_mode);

    os::WindowBackdropMode os_mode = os::WindowBackdropMode::Opaque;
    if (theme_snapshot.system_transparency_enabled) {
        if (theme_snapshot.material_style == ShellMaterialStyle::Win11) {
            // Native Win11 File Explorer uses opaque-to-windows Mica rather than translucent glass;
            // keep FileManager Opaque in "win11" mode so icons/windows behind never bleed through,
            // while Taskbar / StartMenu / Flyouts / Plugins use wide-radius diffuse Acrylic.
            os_mode = (surface_kind == ShellSurfaceKind::FileManager)
                ? os::WindowBackdropMode::Opaque
                : os::WindowBackdropMode::Acrylic;
        } else {
            os_mode = os::WindowBackdropMode::Blur;
        }
    }

    const ColorRgba surface_tint = ResolveWindowSurfaceTint(
        theme_snapshot,
        surface_kind,
        /*backdrop_succeeded=*/os_mode != os::WindowBackdropMode::Opaque,
        /*elevated_flyout=*/false);

    return os::Win32Window::ApplyWindowBackdrop(hwnd, os_mode, surface_tint, extend_glass_frame);
}

ColorRgba ThemeManager::ResolveWindowSurfaceTint(
    const ResolvedTheme& theme,
    ShellSurfaceKind surface_kind,
    bool backdrop_succeeded,
    bool elevated_flyout) noexcept {
    if (surface_kind == ShellSurfaceKind::FileManager &&
        theme.material_style == ShellMaterialStyle::Win11) {
        return theme.is_dark_mode
            ? ColorRgba{0.125f, 0.125f, 0.125f, 1.0f}  // #202020 Win11 dark tab strip
            : ColorRgba{0.910f, 0.910f, 0.910f, 1.0f}; // #E8E8E8 Win11 light tab strip
    }

    if (!IsBackdropTranslucent(theme, backdrop_succeeded)) {
        // High-opacity solid fallback when OS transparency is disabled or DWM backdrop failed
        if (theme.is_dark_mode) {
            if (surface_kind == ShellSurfaceKind::FileManager) {
                return ColorRgba{0.125f, 0.125f, 0.125f, 1.0f}; // #202020
            }
            const float ch = elevated_flyout ? 0.145f : 0.125f;
            return ColorRgba{ch, ch, ch + 0.015f, 0.98f};
        }
        if (surface_kind == ShellSurfaceKind::FileManager) {
            return ColorRgba{0.910f, 0.910f, 0.910f, 1.0f}; // #E8E8E8
        }
        return elevated_flyout
            ? ColorRgba{0.976f, 0.980f, 0.988f, 0.98f}
            : ColorRgba{0.957f, 0.961f, 0.973f, 0.98f};
    }

    if (theme.material_style == ShellMaterialStyle::Win11) {
        // Preset 2 ("win11"): uDWM's EnableAcrylicBlurBehind (4) already supplies Win11's ~80%
        // Luminosity + Color-Bleed Acrylic base; all transient shell surfaces (Taskbar, StartMenu,
        // Tray, QuickSettings, Calendar, NotificationCenter, Run, Launcher, Clipboard) share one
        // unified airy tint, while elevated menus/OSD/settings keep a denser hierarchy veil.
        if (theme.is_dark_mode) {
            if (elevated_flyout) {
                return ColorRgba{0.180f, 0.184f, 0.208f, 0.30f}; // #2E2F35 Menus / OSD / Settings
            }
            return ColorRgba{0.110f, 0.114f, 0.133f, 0.12f};     // #1C1D22 Unified Shell Surfaces
        }

        if (elevated_flyout) {
            return ColorRgba{0.976f, 0.976f, 0.984f, 0.32f};     // #F9F9FB Menus / OSD / Settings
        }
        return ColorRgba{0.945f, 0.945f, 0.957f, 0.06f};         // #F1F1F4 Unified Shell Surfaces
    }

    // Preset 1 ("blur"): Signature LiteShell frosted glass
    // All low-text shell surfaces (Taskbar, StartMenu, Tray, QuickSettings, Calendar,
    // NotificationCenter, Run, Launcher, Clipboard) share one unified translucent glass tint,
    // while dense-text FileManager and elevated menus/OSD/settings stay denser for readability.
    if (theme.is_dark_mode) {
        if (surface_kind == ShellSurfaceKind::FileManager) {
            return ColorRgba{0.110f, 0.114f, 0.133f, 0.30f}; // #1C1D22 FileManager glass chrome shell
        }
        return elevated_flyout
            ? ColorRgba{0.133f, 0.137f, 0.157f, 0.38f}       // #222328 Menus / OSD / Settings
            : ColorRgba{0.118f, 0.118f, 0.133f, 0.16f};      // #1E1E22 Unified Shell Surfaces
    }
    if (surface_kind == ShellSurfaceKind::FileManager) {
        return ColorRgba{0.945f, 0.953f, 0.969f, 0.42f};     // #F1F3F7 FileManager glass chrome shell
    }
    return elevated_flyout
        ? ColorRgba{0.976f, 0.980f, 0.988f, 0.62f}           // #F9FAFC Menus / OSD / Settings
        : ColorRgba{0.953f, 0.953f, 0.965f, 0.20f};          // #F3F3F6 Unified Shell Surfaces
}

bool ThemeManager::QuerySystemTransparencyEnabled() noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE &&
        (hc.dwFlags & HCF_HIGHCONTRASTON) != 0) {
        return false;
    }

    DWORD value = 1;
    DWORD cb_data = sizeof(value);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"EnableTransparency",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb_data) == ERROR_SUCCESS) {
        return value != 0;
    }
    return true;
}

bool ThemeManager::IsPowerSaverTransparencySuppressed() noexcept {
    if (!os::PowerAndSession::IsEffectivePowerSaverActive()) {
        return false;
    }
    const uint64_t epoch = os::PowerAndSession::GetEffectivePowerSaverEpoch();
    return g_power_saver_transparency_override_epoch.load(std::memory_order_acquire) != epoch;
}

bool ThemeManager::QueryEffectiveTransparencyEnabled() noexcept {
    return QuerySystemTransparencyEnabled() && !IsPowerSaverTransparencySuppressed();
}

void ThemeManager::SetPowerSaverTransparencyOverride(
    bool allow_transparency,
    bool mutated_registry) noexcept {
    if (!allow_transparency || !os::PowerAndSession::IsEffectivePowerSaverActive()) {
        g_power_saver_transparency_override_epoch.store(0u, std::memory_order_release);
        g_power_saver_transparency_override_mutated_reg.store(false, std::memory_order_release);
        return;
    }
    const uint64_t epoch = os::PowerAndSession::GetEffectivePowerSaverEpoch();
    g_power_saver_transparency_override_mutated_reg.store(
        mutated_registry,
        std::memory_order_release);
    g_power_saver_transparency_override_epoch.store(epoch, std::memory_order_release);
}

bool ThemeManager::DidPowerSaverTransparencyOverrideMutateRegistry() noexcept {
    if (!os::PowerAndSession::IsEffectivePowerSaverActive()) {
        return false;
    }
    const uint64_t epoch = os::PowerAndSession::GetEffectivePowerSaverEpoch();
    if (g_power_saver_transparency_override_epoch.load(std::memory_order_acquire) != epoch) {
        return false;
    }
    return g_power_saver_transparency_override_mutated_reg.load(std::memory_order_acquire);
}

bool ThemeManager::QuerySystemColorPrevalence() noexcept {
    DWORD value = 0;
    DWORD cb_data = sizeof(value);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\DWM",
            L"ColorPrevalence",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb_data) == ERROR_SUCCESS) {
        return value != 0;
    }
    return false;
}

bool ThemeManager::ApplySystemAccentColor(
    ColorRgba accent_color,
    std::optional<bool> show_on_titlebars) noexcept {
    const SystemAccentPalette pal = BuildSyntheticAccentPalette(accent_color);
    const DWORD base_abgr = EncodeDwmAbgrColor(pal.base);
    const DWORD dark1_abgr = EncodeDwmAbgrColor(pal.dark1);
    const DWORD argb = EncodeDwmColorizationArgb(pal.base);
    const DWORD prevalence_val = show_on_titlebars.has_value()
        ? (*show_on_titlebars ? 1u : 0u)
        : (QuerySystemColorPrevalence() ? 1u : 0u);

    std::array<uint8_t, 32> palette_bytes{};
    const std::array<ColorRgba, 7> slots{
        pal.light3, pal.light2, pal.light1, pal.base, pal.dark1, pal.dark2, pal.dark3,
    };
    for (size_t i = 0; i < slots.size(); ++i) {
        const size_t off = i * 4u;
        palette_bytes[off + 0] = ColorChannelToByte(slots[i].r);
        palette_bytes[off + 1] = ColorChannelToByte(slots[i].g);
        palette_bytes[off + 2] = ColorChannelToByte(slots[i].b);
        palette_bytes[off + 3] = 0x00u;
    }
    palette_bytes[28] = 0x88u;
    palette_bytes[29] = 0x17u;
    palette_bytes[30] = 0x98u;
    palette_bytes[31] = 0x00u;

    bool dwm_ok = false;
    HKEY dwm_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\DWM",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &dwm_key,
            nullptr) == ERROR_SUCCESS &&
        dwm_key != nullptr) {
        dwm_ok = WriteRegistryDwordValue(dwm_key, L"AccentColor", base_abgr) &&
                 WriteRegistryDwordValue(dwm_key, L"ColorizationColor", argb) &&
                 WriteRegistryDwordValue(dwm_key, L"ColorizationAfterglow", argb);
        if (show_on_titlebars.has_value()) {
            dwm_ok = WriteRegistryDwordValue(dwm_key, L"ColorPrevalence", prevalence_val) && dwm_ok;
        }
        ::RegCloseKey(dwm_key);
    }

    bool accent_ok = false;
    HKEY accent_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &accent_key,
            nullptr) == ERROR_SUCCESS &&
        accent_key != nullptr) {
        accent_ok = WriteRegistryDwordValue(accent_key, L"AccentColorMenu", base_abgr) &&
                    WriteRegistryDwordValue(accent_key, L"StartColorMenu", dark1_abgr) &&
                    (::RegSetValueExW(
                         accent_key,
                         L"AccentPalette",
                         0,
                         REG_BINARY,
                         palette_bytes.data(),
                         static_cast<DWORD>(palette_bytes.size())) == ERROR_SUCCESS);
        ::RegCloseKey(accent_key);
    }

    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_DWMCOLORIZATIONCOLORCHANGED,
        static_cast<WPARAM>(argb),
        static_cast<LPARAM>(prevalence_val));

    return dwm_ok && accent_ok;
}

bool ThemeManager::ApplySystemColorPrevalence(bool show_on_titlebars) noexcept {
    const DWORD val = show_on_titlebars ? 1u : 0u;

    bool dwm_ok = false;
    HKEY dwm_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\DWM",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &dwm_key,
            nullptr) == ERROR_SUCCESS &&
        dwm_key != nullptr) {
        dwm_ok = WriteRegistryDwordValue(dwm_key, L"ColorPrevalence", val);
        ::RegCloseKey(dwm_key);
    }

    bool personalize_ok = false;
    HKEY personalize_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &personalize_key,
            nullptr) == ERROR_SUCCESS &&
        personalize_key != nullptr) {
        personalize_ok = WriteRegistryDwordValue(personalize_key, L"ColorPrevalence", val);
        ::RegCloseKey(personalize_key);
    }

    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ColorPrevalence"));
    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));

    return dwm_ok && personalize_ok;
}

bool ThemeManager::ApplySystemSolidColorWallpaper(ColorRgba color, bool persist_to_registry) noexcept {
    const uint8_t r = ColorChannelToByte(color.r);
    const uint8_t g = ColorChannelToByte(color.g);
    const uint8_t b = ColorChannelToByte(color.b);

    bool reg_ok = true;
    if (persist_to_registry) {
        wchar_t rgb_buf[32]{};
        std::swprintf(
            rgb_buf,
            std::size(rgb_buf),
            L"%u %u %u",
            static_cast<unsigned int>(r),
            static_cast<unsigned int>(g),
            static_cast<unsigned int>(b));

        reg_ok = false;
        HKEY colors_key = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                L"Control Panel\\Colors",
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE,
                nullptr,
                &colors_key,
                nullptr) == ERROR_SUCCESS &&
            colors_key != nullptr) {
            reg_ok = WriteRegistrySzValue(colors_key, L"Background", rgb_buf);
            ::RegCloseKey(colors_key);
        }

        HKEY wp_hist_key = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE,
                nullptr,
                &wp_hist_key,
                nullptr) == ERROR_SUCCESS &&
            wp_hist_key != nullptr) {
            (void)WriteRegistryDwordValue(wp_hist_key, L"BackgroundType", 1u);
            ::RegCloseKey(wp_hist_key);
        }
    }

    COLORREF cr = RGB(r, g, b);
    int idx = COLOR_DESKTOP;
    (void)::SetSysColors(1, &idx, &cr);

    const UINT win_ini = persist_to_registry ? (SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) : 0u;
    const BOOL spi_ok = ::SystemParametersInfoW(
        SPI_SETDESKWALLPAPER,
        0,
        const_cast<wchar_t*>(L""),
        win_ini);

    return reg_ok && (spi_ok != FALSE);
}

bool ThemeManager::ApplySystemWallpaperFitStyle(WallpaperFitMode fit_mode) noexcept {
    const wchar_t* wallpaper_style = L"10";
    const wchar_t* tile_wallpaper = L"0";
    switch (fit_mode) {
        case WallpaperFitMode::Fill:
            wallpaper_style = L"10";
            tile_wallpaper = L"0";
            break;
        case WallpaperFitMode::Fit:
            wallpaper_style = L"6";
            tile_wallpaper = L"0";
            break;
        case WallpaperFitMode::Stretch:
            wallpaper_style = L"2";
            tile_wallpaper = L"0";
            break;
        case WallpaperFitMode::Tile:
            wallpaper_style = L"0";
            tile_wallpaper = L"1";
            break;
        case WallpaperFitMode::Center:
            wallpaper_style = L"0";
            tile_wallpaper = L"0";
            break;
    }

    bool ok = false;
    HKEY desktop_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Control Panel\\Desktop",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &desktop_key,
            nullptr) == ERROR_SUCCESS &&
        desktop_key != nullptr) {
        ok = WriteRegistrySzValue(desktop_key, L"WallpaperStyle", wallpaper_style) &&
             WriteRegistrySzValue(desktop_key, L"TileWallpaper", tile_wallpaper);
        ::RegCloseKey(desktop_key);
    }
    return ok;
}

WallpaperFitMode ThemeManager::QuerySystemWallpaperFitStyle() noexcept {
    wchar_t tile_buf[16]{};
    DWORD tile_cb = sizeof(tile_buf);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Control Panel\\Desktop",
            L"TileWallpaper",
            RRF_RT_REG_SZ,
            nullptr,
            tile_buf,
            &tile_cb) == ERROR_SUCCESS &&
        std::wcscmp(tile_buf, L"1") == 0) {
        return WallpaperFitMode::Tile;
    }

    wchar_t style_buf[16]{};
    DWORD style_cb = sizeof(style_buf);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Control Panel\\Desktop",
            L"WallpaperStyle",
            RRF_RT_REG_SZ,
            nullptr,
            style_buf,
            &style_cb) == ERROR_SUCCESS) {
        if (std::wcscmp(style_buf, L"6") == 0) {
            return WallpaperFitMode::Fit;
        }
        if (std::wcscmp(style_buf, L"2") == 0) {
            return WallpaperFitMode::Stretch;
        }
        if (std::wcscmp(style_buf, L"0") == 0) {
            return WallpaperFitMode::Center;
        }
    }
    return WallpaperFitMode::Fill;
}

std::optional<ColorRgba> ThemeManager::QuerySystemSolidBackgroundColor() noexcept {
    wchar_t rgb_buf[64]{};
    DWORD cb = sizeof(rgb_buf);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Control Panel\\Colors",
            L"Background",
            RRF_RT_REG_SZ,
            nullptr,
            rgb_buf,
            &cb) == ERROR_SUCCESS &&
        rgb_buf[0] != L'\0') {
        if (auto parsed = ParseWin32RgbTripletString(rgb_buf)) {
            return parsed;
        }
    }
    return std::nullopt;
}

std::vector<std::wstring> ThemeManager::QuerySystemRecentWallpaperPaths(size_t max_count) {
    std::vector<std::wstring> out;
    if (max_count == 0u) {
        return out;
    }
    out.reserve(max_count);

    auto is_existing_file = [](const std::wstring& path) noexcept -> bool {
        if (path.empty()) return false;
        const DWORD attrs = ::GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };

    auto append_unique = [&](const std::wstring& candidate) {
        if (out.size() >= max_count || !is_existing_file(candidate)) {
            return;
        }
        for (const auto& existing : out) {
            if (::_wcsicmp(existing.c_str(), candidate.c_str()) == 0) {
                return;
            }
        }
        out.push_back(candidate);
    };

    // 1. Read Windows native recent wallpaper history (BackgroundHistoryPath0..4)
    for (int i = 0; i < 5 && out.size() < max_count; ++i) {
        wchar_t val_name[32]{};
        std::swprintf(val_name, std::size(val_name), L"BackgroundHistoryPath%d", i);
        wchar_t path_buf[MAX_PATH * 2]{};
        DWORD cb = sizeof(path_buf);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
                val_name,
                RRF_RT_REG_SZ,
                nullptr,
                path_buf,
                &cb) == ERROR_SUCCESS &&
            path_buf[0] != L'\0') {
            append_unique(path_buf);
        }
    }

    // 2. Pad remaining slots with built-in Windows 11 wallpapers so the gallery is never sparse
    if (out.size() < max_count) {
        wchar_t win_dir[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
        if (len > 0 && len < std::size(win_dir)) {
            const std::wstring root(win_dir, len);
            static constexpr std::array<const wchar_t*, 6> kBuiltinRelPaths = {
                L"\\Web\\Wallpaper\\Windows\\img0.jpg",
                L"\\Web\\Wallpaper\\Windows\\img19.jpg",
                L"\\Web\\Wallpaper\\ThemeA\\img20.jpg",
                L"\\Web\\Wallpaper\\ThemeB\\img24.jpg",
                L"\\Web\\Wallpaper\\ThemeC\\img28.jpg",
                L"\\Web\\Wallpaper\\ThemeD\\img32.jpg",
            };
            for (const wchar_t* rel : kBuiltinRelPaths) {
                if (out.size() >= max_count) break;
                append_unique(root + rel);
            }
        }
    }

    return out;
}

void ThemeManager::RecordSystemWallpaperHistory(std::wstring_view wallpaper_path) noexcept {
    if (wallpaper_path.empty()) {
        return;
    }

    std::wstring new_path(wallpaper_path);
    std::vector<std::wstring> history;
    history.reserve(5);
    history.push_back(new_path);

    for (int i = 0; i < 5 && history.size() < 5u; ++i) {
        wchar_t val_name[32]{};
        std::swprintf(val_name, std::size(val_name), L"BackgroundHistoryPath%d", i);
        wchar_t path_buf[MAX_PATH * 2]{};
        DWORD cb = sizeof(path_buf);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
                val_name,
                RRF_RT_REG_SZ,
                nullptr,
                path_buf,
                &cb) == ERROR_SUCCESS &&
            path_buf[0] != L'\0') {
            bool dup = false;
            for (const auto& item : history) {
                if (::_wcsicmp(item.c_str(), path_buf) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                history.emplace_back(path_buf);
            }
        }
    }

    HKEY wp_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &wp_key,
            nullptr) != ERROR_SUCCESS ||
        wp_key == nullptr) {
        return;
    }

    (void)WriteRegistryDwordValue(wp_key, L"BackgroundType", 0u);
    (void)WriteRegistrySzValue(wp_key, L"CurrentWallpaperPath", new_path.c_str());
    for (size_t i = 0; i < history.size(); ++i) {
        wchar_t val_name[32]{};
        std::swprintf(val_name, std::size(val_name), L"BackgroundHistoryPath%zu", i);
        (void)WriteRegistrySzValue(wp_key, val_name, history[i].c_str());
    }
    ::RegCloseKey(wp_key);
}

void ThemeManager::RemoveSystemWallpaperHistory(std::wstring_view wallpaper_path) noexcept {
    if (wallpaper_path.empty()) {
        return;
    }

    const std::wstring target(wallpaper_path);
    std::vector<std::wstring> kept;
    kept.reserve(5);
    bool removed_any = false;

    for (int i = 0; i < 5; ++i) {
        wchar_t val_name[32]{};
        std::swprintf(val_name, std::size(val_name), L"BackgroundHistoryPath%d", i);
        wchar_t path_buf[MAX_PATH * 2]{};
        DWORD cb = sizeof(path_buf);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
                val_name,
                RRF_RT_REG_SZ,
                nullptr,
                path_buf,
                &cb) == ERROR_SUCCESS &&
            path_buf[0] != L'\0') {
            if (::_wcsicmp(path_buf, target.c_str()) == 0) {
                removed_any = true;
                continue;
            }
            bool dup = false;
            for (const auto& item : kept) {
                if (::_wcsicmp(item.c_str(), path_buf) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup && kept.size() < 5u) {
                kept.emplace_back(path_buf);
            }
        }
    }

    if (!removed_any) {
        return;
    }

    HKEY wp_key = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
            0,
            KEY_SET_VALUE,
            &wp_key) != ERROR_SUCCESS ||
        wp_key == nullptr) {
        return;
    }

    for (size_t i = 0; i < 5u; ++i) {
        wchar_t val_name[32]{};
        std::swprintf(val_name, std::size(val_name), L"BackgroundHistoryPath%zu", i);
        if (i < kept.size()) {
            (void)WriteRegistrySzValue(wp_key, val_name, kept[i].c_str());
        } else {
            (void)::RegDeleteValueW(wp_key, val_name);
        }
    }
    ::RegCloseKey(wp_key);
}

bool ThemeManager::PublishSystemTransparencyPolicy(
    bool enabled,
    bool force_update) noexcept {
    static const auto query_fn = []() noexcept -> NtQueryWnfStateDataFn {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (ntdll == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<NtQueryWnfStateDataFn>(
            ::GetProcAddress(ntdll, "NtQueryWnfStateData"));
    }();

    static const auto update_fn = []() noexcept -> NtUpdateWnfStateDataFn {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (ntdll == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<NtUpdateWnfStateDataFn>(
            ::GetProcAddress(ntdll, "NtUpdateWnfStateData"));
    }();

    if (update_fn == nullptr) {
        return false;
    }

    const int32_t desired_policy = enabled ? 1 : 0;

    if (!force_update && query_fn != nullptr) {
        ULONG change_stamp = 0;
        int32_t current_policy = 0;
        ULONG buffer_size = sizeof(current_policy);
        const LONG query_status = query_fn(
            &kWnfImsnTransparencyPolicy,
            nullptr,
            nullptr,
            &change_stamp,
            &current_policy,
            &buffer_size);
        if (query_status >= 0 &&
            change_stamp != 0 &&
            buffer_size == sizeof(current_policy) &&
            ((current_policy != 0) == enabled)) {
            return true;
        }
    }

    const LONG update_status = update_fn(
        &kWnfImsnTransparencyPolicy,
        &desired_policy,
        static_cast<ULONG>(sizeof(desired_policy)),
        nullptr,
        nullptr,
        0u,
        0u);
    return update_status >= 0;
}

ColorRgba ThemeManager::DecodeDwmAbgrColor(uint32_t abgr) noexcept {
    const auto r = static_cast<uint8_t>(abgr & 0xFFu);
    const auto g = static_cast<uint8_t>((abgr >> 8) & 0xFFu);
    const auto b = static_cast<uint8_t>((abgr >> 16) & 0xFFu);
    return ColorRgba::FromBytes(r, g, b, 255);
}

std::optional<ColorRgba> ThemeManager::ParseWin32RgbTripletString(std::wstring_view rgb_text) noexcept {
    size_t pos = 0;
    const size_t len = rgb_text.size();
    std::array<int32_t, 3> channels{};

    for (size_t c = 0; c < 3; ++c) {
        while (pos < len && (rgb_text[pos] == L' ' || rgb_text[pos] == L'\t')) {
            ++pos;
        }
        if (pos >= len || rgb_text[pos] < L'0' || rgb_text[pos] > L'9') {
            return std::nullopt;
        }
        int32_t val = 0;
        while (pos < len && rgb_text[pos] >= L'0' && rgb_text[pos] <= L'9') {
            val = val * 10 + static_cast<int32_t>(rgb_text[pos] - L'0');
            if (val > 255) {
                return std::nullopt;
            }
            ++pos;
        }
        channels[c] = val;
    }

    return ColorRgba::FromBytes(
        static_cast<uint8_t>(channels[0]),
        static_cast<uint8_t>(channels[1]),
        static_cast<uint8_t>(channels[2]),
        255);
}

ColorRgba ThemeManager::ResolveEffectiveSystemAccentColor(
    ColorRgba dwm_accent,
    [[maybe_unused]] uint32_t color_prevalence,
    [[maybe_unused]] std::optional<ColorRgba> hilight_color) noexcept {
    // Do NOT discard DWM\AccentColor when ColorPrevalence == 0: on Windows 11,
    // ColorPrevalence ("Show accent color on Start and taskbar") is 0 by default even
    // when the user explicitly selects a custom system accent color in Settings.
    dwm_accent.a = 1.0f;
    return dwm_accent;
}

std::optional<SystemAccentPalette> ThemeManager::DecodeExplorerAccentPalette(
    std::span<const uint8_t> raw_bytes) noexcept {
    // Windows Explorer AccentPalette stores 8 RGBA entries (32 bytes); entries 0..6 are
    // [AccentLight3, AccentLight2, AccentLight1, Accent, AccentDark1, AccentDark2, AccentDark3].
    // Entry 7 (bytes 28..31) is a fixed sentinel (#881798) and must never be used as UI accent.
    if (raw_bytes.size() < 28) {
        return std::nullopt;
    }

    auto read_rgba = [&](size_t slot) noexcept -> ColorRgba {
        const size_t off = slot * 4;
        return ColorRgba::FromBytes(
            raw_bytes[off + 0],
            raw_bytes[off + 1],
            raw_bytes[off + 2],
            255);
    };

    SystemAccentPalette pal{};
    pal.light3 = read_rgba(0);
    pal.light2 = read_rgba(1);
    pal.light1 = read_rgba(2);
    pal.base   = read_rgba(3);
    pal.dark1  = read_rgba(4);
    pal.dark2  = read_rgba(5);
    pal.dark3  = read_rgba(6);
    return pal;
}

SystemAccentPalette ThemeManager::BuildSyntheticAccentPalette(ColorRgba base_accent) noexcept {
    base_accent.a = 1.0f;
    const HsvColor hsv = RgbToHsv(base_accent);

    // Preserve perceptual hue in HSV space (avoiding naive RGB white-mix lavender shift on blue!)
    // For Windows Blue (#0078D4, H=206), Win11 shifts Light2 slightly toward sky-cyan (~200 deg).
    const float cyan_shift = (hsv.h >= 195.0f && hsv.h <= 225.0f) ? -6.0f : 0.0f;

    SystemAccentPalette pal{};
    pal.base = base_accent;
    pal.light1 = HsvToRgb(HsvColor{
        hsv.h + cyan_shift * 0.5f,
        std::clamp(hsv.s * 0.90f, 0.0f, 1.0f),
        std::clamp((std::max)(hsv.v * 1.15f, hsv.v + 0.12f), 0.0f, 1.0f)});
    pal.light2 = HsvToRgb(HsvColor{
        hsv.h + cyan_shift,
        std::clamp(hsv.s * 0.70f, 0.0f, 1.0f),
        std::clamp((std::max)(hsv.v * 1.24f, 0.88f), 0.0f, 1.0f)});
    pal.light3 = HsvToRgb(HsvColor{
        hsv.h + cyan_shift,
        std::clamp(hsv.s * 0.42f, 0.0f, 1.0f),
        std::clamp((std::max)(hsv.v * 1.32f, 0.95f), 0.0f, 1.0f)});
    pal.dark1 = HsvToRgb(HsvColor{
        hsv.h,
        std::clamp(hsv.s * 1.02f, 0.0f, 1.0f),
        std::clamp(hsv.v * 0.90f, 0.12f, 1.0f)});
    pal.dark2 = HsvToRgb(HsvColor{
        hsv.h,
        std::clamp(hsv.s * 1.05f, 0.0f, 1.0f),
        std::clamp(hsv.v * 0.70f, 0.08f, 1.0f)});
    pal.dark3 = HsvToRgb(HsvColor{
        hsv.h,
        std::clamp(hsv.s * 1.08f, 0.0f, 1.0f),
        std::clamp(hsv.v * 0.48f, 0.04f, 1.0f)});
    return pal;
}

SystemAccentPalette ThemeManager::QuerySystemAccentPalette() noexcept {
    const ColorRgba dwm_base = QuerySystemAccentColor();

    std::array<uint8_t, 32> raw_palette{};
    DWORD cb_palette = static_cast<DWORD>(raw_palette.size());
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
            L"AccentPalette",
            RRF_RT_REG_BINARY,
            nullptr,
            raw_palette.data(),
            &cb_palette) == ERROR_SUCCESS &&
        cb_palette >= 28) {
        if (auto decoded = DecodeExplorerAccentPalette(
                std::span<const uint8_t>(raw_palette.data(), cb_palette))) {
            if (ColorsApproximatelyEqual(decoded->base, dwm_base)) {
                return *decoded;
            }
        }
    }

    if (ColorsApproximatelyEqual(dwm_base, ColorRgba::FromHex("#0078D4"), 2.0f / 255.0f)) {
        return SystemAccentPalette{};
    }

    return BuildSyntheticAccentPalette(dwm_base);
}

bool ThemeManager::QuerySystemDarkMode() noexcept {
    DWORD value = 0; // Default to Dark mode if key is missing
    DWORD cb_data = sizeof(value);

    // Check SystemUsesLightTheme first (for taskbar/shell surfaces), then AppsUseLightTheme.
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"SystemUsesLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb_data) == ERROR_SUCCESS) {
        return value == 0;
    }

    cb_data = sizeof(value);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &cb_data) == ERROR_SUCCESS) {
        return value == 0;
    }

    return true;
}

ColorRgba ThemeManager::QuerySystemAccentColor() noexcept {
    DWORD abgr = 0;
    DWORD cb_data = sizeof(abgr);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\DWM",
            L"AccentColor",
            RRF_RT_REG_DWORD,
            nullptr,
            &abgr,
            &cb_data) == ERROR_SUCCESS) {
        return DecodeDwmAbgrColor(abgr);
    }

    std::array<uint8_t, 32> raw_palette{};
    DWORD cb_palette = static_cast<DWORD>(raw_palette.size());
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
            L"AccentPalette",
            RRF_RT_REG_BINARY,
            nullptr,
            raw_palette.data(),
            &cb_palette) == ERROR_SUCCESS &&
        cb_palette >= 28) {
        if (auto decoded = DecodeExplorerAccentPalette(
                std::span<const uint8_t>(raw_palette.data(), cb_palette))) {
            return decoded->base;
        }
    }

    DWORD argb = 0;
    BOOL opaque_blend = FALSE;
    if (SUCCEEDED(::DwmGetColorizationColor(&argb, &opaque_blend))) {
        const auto r = static_cast<uint8_t>((argb >> 16) & 0xFFu);
        const auto g = static_cast<uint8_t>((argb >> 8) & 0xFFu);
        const auto b = static_cast<uint8_t>(argb & 0xFFu);
        return ColorRgba::FromBytes(r, g, b, 255);
    }

    return ColorRgba::FromHex("#0078D4");
}

std::wstring ThemeManager::QuerySystemDesktopWallpaperPath() {
    auto is_existing_regular_file = [](std::wstring_view candidate) noexcept -> bool {
        if (candidate.empty()) {
            return false;
        }
        std::wstring path_str(candidate);
        const DWORD attrs = ::GetFileAttributesW(path_str.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };

    std::wstring first_non_empty;

    wchar_t buf[MAX_PATH * 2]{};
    if (::SystemParametersInfoW(
            SPI_GETDESKWALLPAPER,
            static_cast<UINT>(std::size(buf)),
            buf,
            0) &&
        buf[0] != L'\0') {
        if (is_existing_regular_file(buf)) {
            return std::wstring(buf);
        }
        first_non_empty = buf;
    }

    DWORD cb_data = sizeof(buf);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Control Panel\\Desktop",
            L"WallPaper",
            RRF_RT_REG_SZ,
            nullptr,
            buf,
            &cb_data) == ERROR_SUCCESS &&
        buf[0] != L'\0') {
        if (is_existing_regular_file(buf)) {
            return std::wstring(buf);
        }
        if (first_non_empty.empty()) {
            first_non_empty = buf;
        }
    }

    // Fallback 1: Windows 10/11 TranscodedImageCache (24-byte header + UTF-16LE source path)
    // Preserves the user's wallpaper when WallPaper/SPI_GETDESKWALLPAPER is empty (e.g. Slideshow/Spotlight/shell handoff).
    BYTE tic_buf[4096]{};
    DWORD tic_cb = sizeof(tic_buf);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            L"Control Panel\\Desktop",
            L"TranscodedImageCache",
            RRF_RT_REG_BINARY,
            nullptr,
            tic_buf,
            &tic_cb) == ERROR_SUCCESS &&
        tic_cb > 24u) {
        const size_t max_chars = (tic_cb - 24u) / sizeof(wchar_t);
        std::wstring cached_path;
        cached_path.reserve(max_chars);
        for (size_t i = 0; i < max_chars; ++i) {
            wchar_t ch = L'\0';
            std::memcpy(&ch, tic_buf + 24u + i * sizeof(wchar_t), sizeof(wchar_t));
            if (ch == L'\0') {
                break;
            }
            cached_path.push_back(ch);
        }
        if (is_existing_regular_file(cached_path)) {
            return cached_path;
        }
    }

    // Fallback 2: Windows transcoded wallpaper cache file
    wchar_t transcoded_buf[MAX_PATH * 2]{};
    const DWORD expanded_len = ::ExpandEnvironmentStringsW(
        L"%APPDATA%\\Microsoft\\Windows\\Themes\\TranscodedWallpaper",
        transcoded_buf,
        static_cast<DWORD>(std::size(transcoded_buf)));
    if (expanded_len > 0 && expanded_len < std::size(transcoded_buf) &&
        is_existing_regular_file(transcoded_buf)) {
        return std::wstring(transcoded_buf);
    }

    return first_non_empty;
}

uint32_t ThemeManager::PackColorRgbaToUint32(const ColorRgba& color) noexcept {
    const auto r = static_cast<uint32_t>(std::clamp(std::lround(color.r * 255.0f), 0L, 255L));
    const auto g = static_cast<uint32_t>(std::clamp(std::lround(color.g * 255.0f), 0L, 255L));
    const auto b = static_cast<uint32_t>(std::clamp(std::lround(color.b * 255.0f), 0L, 255L));
    const auto a = static_cast<uint32_t>(std::clamp(std::lround(color.a * 255.0f), 0L, 255L));
    return (r << 24) | (g << 16) | (b << 8) | a;
}

ResolvedTheme ThemeManager::ComputeResolvedTheme(const ThemeConfig& cfg) const {
    ResolvedTheme resolved{};

    // 1. Resolve Dark/Light mode & OS Transparency state
    const ThemeColorMode mode_enum = cfg.mode.GetColorModeEnum();
    if (mode_enum == ThemeColorMode::Dark) {
        resolved.is_dark_mode = true;
    } else if (mode_enum == ThemeColorMode::Light) {
        resolved.is_dark_mode = false;
    } else {
        resolved.is_dark_mode = QuerySystemDarkMode();
    }
    resolved.system_transparency_enabled = QueryEffectiveTransparencyEnabled();
    resolved.color_prevalence = QuerySystemColorPrevalence();

    // 2. Resolve Accent Color & Win11 Dark/Light Tonal Shades
    const SystemAccentPalette accent_pal = cfg.mode.use_system_accent
        ? QuerySystemAccentPalette()
        : BuildSyntheticAccentPalette(cfg.mode.custom_accent_color);

    resolved.accent_base  = accent_pal.base;
    resolved.accent_color = accent_pal.base;
    resolved.accent_light = accent_pal.light2;
    resolved.accent_dark  = accent_pal.dark1;
    resolved.accent_text_fill = ComputeAccentTextFill(accent_pal, resolved.is_dark_mode);
    resolved.accent_color_rgba = PackColorRgbaToUint32(resolved.accent_color);

    // 3. Select Active Palette
    resolved.palette = resolved.is_dark_mode ? cfg.dark_palette : cfg.light_palette;

    // 4. Resolve Wallpaper Mode, Fit Style & Paths (fallback to system wallpaper if landscape path is empty)
    resolved.wallpaper_mode = cfg.wallpaper.GetModeEnum();
    resolved.wallpaper_fit_mode = cfg.wallpaper.GetFitModeEnum();
    if (!cfg.wallpaper.wallpaper_landscape.empty()) {
        resolved.landscape_wallpaper_path = cfg.wallpaper.wallpaper_landscape;
    } else {
        resolved.landscape_wallpaper_path = QuerySystemDesktopWallpaperPath();
    }
    resolved.portrait_wallpaper_path = cfg.wallpaper.wallpaper_portrait;
    resolved.fallback_solid_color = cfg.wallpaper.fallback_solid_color;
    resolved.show_shortcut_arrow = cfg.wallpaper.show_shortcut_arrow;

    // 5. Resolve Unified Shell Material Style & Corner Radius
    // On software DWM (e.g. Microsoft Basic Display Driver / WARP without a WDDM GPU driver),
    // DWM disables DWMWCP_ROUND hardware corner clipping while WCA blur still works; forcing
    // corner_radius_dip = 0 avoids exposing 4 unpainted grey redirection-surface corner triangles.
    resolved.material_style = cfg.materials.GetStyleEnum();
    resolved.corner_radius_dip = backdrop_degraded_.load(std::memory_order_acquire)
        ? 0.0f
        : cfg.materials.corner_radius_dip;

    // 6. Typography
    resolved.font_family = cfg.typography.font_family;
    resolved.cjk_fallback_font = cfg.typography.cjk_fallback_font;
    resolved.icon_font_family = cfg.typography.icon_font_family;
    resolved.base_font_size_dip = cfg.typography.base_font_size_dip;

    return resolved;
}

void ThemeManager::SyncExternalSystemChangesToConfig(
    bool sync_color_mode,
    bool sync_wallpaper) {
    if (config_center_ == nullptr) {
        return;
    }

    ThemeConfig cfg = config_center_->GetThemeConfig();
    bool dirty = false;

    if (sync_color_mode) {
        const ThemeColorMode cfg_mode = cfg.mode.GetColorModeEnum();
        if (cfg_mode != ThemeColorMode::System) {
            const bool sys_dark = QuerySystemDarkMode();
            const bool cfg_dark = (cfg_mode == ThemeColorMode::Dark);
            if (sys_dark != cfg_dark) {
                cfg.mode.color_mode = "system";
                dirty = true;
            }
        }
    }

    if (sync_wallpaper) {
        // Read active OS wallpaper directly (without TranscodedImageCache fallback) so
        // an empty path accurately reflects an external switch to Solid color background.
        wchar_t wp_buf[MAX_PATH * 2]{};
        bool queried_ok = false;
        if (::SystemParametersInfoW(
                SPI_GETDESKWALLPAPER,
                static_cast<UINT>(std::size(wp_buf)),
                wp_buf,
                0) != FALSE) {
            queried_ok = true;
        } else {
            DWORD cb = sizeof(wp_buf);
            if (::RegGetValueW(
                    HKEY_CURRENT_USER,
                    L"Control Panel\\Desktop",
                    L"WallPaper",
                    RRF_RT_REG_SZ,
                    nullptr,
                    wp_buf,
                    &cb) == ERROR_SUCCESS) {
                queried_ok = true;
            }
        }

        if (queried_ok) {
            if (wp_buf[0] != L'\0') {
                const DWORD attrs = ::GetFileAttributesW(wp_buf);
                const bool exists_file =
                    (attrs != INVALID_FILE_ATTRIBUTES) &&
                    ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
                if (exists_file) {
                    const WallpaperFitMode sys_fit = QuerySystemWallpaperFitStyle();
                    const char* fit_str = "fill";
                    switch (sys_fit) {
                        case WallpaperFitMode::Fill:    fit_str = "fill"; break;
                        case WallpaperFitMode::Fit:     fit_str = "fit"; break;
                        case WallpaperFitMode::Stretch: fit_str = "stretch"; break;
                        case WallpaperFitMode::Tile:    fit_str = "tile"; break;
                        case WallpaperFitMode::Center:  fit_str = "center"; break;
                    }
                    if (cfg.wallpaper.mode != "image" ||
                        ::_wcsicmp(cfg.wallpaper.wallpaper_landscape.c_str(), wp_buf) != 0 ||
                        cfg.wallpaper.fit_mode != fit_str) {
                        cfg.wallpaper.mode = "image";
                        cfg.wallpaper.wallpaper_landscape = wp_buf;
                        cfg.wallpaper.fit_mode = fit_str;
                        dirty = true;
                    }
                }
            } else {
                const auto sys_bg = QuerySystemSolidBackgroundColor();
                const bool color_changed =
                    sys_bg.has_value() &&
                    !ColorsApproximatelyEqual(*sys_bg, cfg.wallpaper.fallback_solid_color, 1.5f / 255.0f);
                if (cfg.wallpaper.mode != "solid" || color_changed) {
                    cfg.wallpaper.mode = "solid";
                    if (sys_bg.has_value()) {
                        cfg.wallpaper.fallback_solid_color = *sys_bg;
                        char hex_buf[16]{};
                        std::snprintf(
                            hex_buf,
                            std::size(hex_buf),
                            "#%02X%02X%02X",
                            static_cast<unsigned int>(ColorChannelToByte(sys_bg->r)),
                            static_cast<unsigned int>(ColorChannelToByte(sys_bg->g)),
                            static_cast<unsigned int>(ColorChannelToByte(sys_bg->b)));
                        cfg.wallpaper.fallback_solid_color_hex = hex_buf;
                    }
                    dirty = true;
                }
            }
        }
    }

    if (dirty) {
        (void)config_center_->SaveThemeConfig(cfg, /*notify_listeners=*/false);
    }
}

bool ThemeManager::CreateBroadcastListenerWindow() noexcept {
    if (broadcast_hwnd_ != nullptr && ::IsWindow(broadcast_hwnd_)) {
        return true;
    }

    EnsureThemeBroadcastClassRegistered(&ThemeManager::BroadcastWndProc);

    // Hidden top-level WS_POPUP window (NOT HWND_MESSAGE) so it receives top-level
    // HWND_BROADCAST messages like WM_SETTINGCHANGE and WM_DWMCOLORIZATIONCOLORCHANGED.
    broadcast_hwnd_ = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kThemeBroadcastWndClass,
        L"LiteShell_ThemeBroadcastListener",
        WS_POPUP,
        0,
        0,
        0,
        0,
        nullptr,
        nullptr,
        ::GetModuleHandleW(nullptr),
        this);

    if (broadcast_hwnd_ != nullptr) {
        if (energy_saver_notify_handle_ == nullptr) {
            energy_saver_notify_handle_ = ::RegisterPowerSettingNotification(
                broadcast_hwnd_,
                &kGuidEnergySaverStatus,
                DEVICE_NOTIFY_WINDOW_HANDLE);
        }
        if (power_saving_notify_handle_ == nullptr) {
            power_saving_notify_handle_ = ::RegisterPowerSettingNotification(
                broadcast_hwnd_,
                &GUID_POWER_SAVING_STATUS,
                DEVICE_NOTIFY_WINDOW_HANDLE);
        }
    }

    return broadcast_hwnd_ != nullptr;
}

void ThemeManager::DestroyBroadcastListenerWindow() noexcept {
    if (energy_saver_notify_handle_ != nullptr) {
        ::UnregisterPowerSettingNotification(energy_saver_notify_handle_);
        energy_saver_notify_handle_ = nullptr;
    }
    if (power_saving_notify_handle_ != nullptr) {
        ::UnregisterPowerSettingNotification(power_saving_notify_handle_);
        power_saving_notify_handle_ = nullptr;
    }
    if (broadcast_hwnd_ != nullptr) {
        HWND hwnd = std::exchange(broadcast_hwnd_, nullptr);
        if (::IsWindow(hwnd)) {
            if (::GetCurrentThreadId() == ::GetWindowThreadProcessId(hwnd, nullptr)) {
                ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                ::DestroyWindow(hwnd);
            } else {
                ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
    }
}

LRESULT CALLBACK ThemeManager::BroadcastWndProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs != nullptr) {
            ::SetWindowLongPtrW(
                hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }

    auto* self = reinterpret_cast<ThemeManager*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        if (msg == WM_POWERBROADCAST) {
            self->HandleSystemBroadcastMessage(msg, wParam, lParam);
            return TRUE;
        }
        if (msg == WM_SETTINGCHANGE ||
            msg == WM_DWMCOLORIZATIONCOLORCHANGED ||
            msg == WM_DWMCOMPOSITIONCHANGED ||
            msg == WM_THEMECHANGED ||
            msg == WM_SYSCOLORCHANGE) {
            self->HandleSystemBroadcastMessage(msg, wParam, lParam);
            return 0;
        }
    }

    if (msg == WM_CLOSE) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        ::DestroyWindow(hwnd);
        return 0;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace liteshell::core
