#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/render/WallpaperThumbCache.h"

namespace liteshell::core {

class ThreadPool;

// ============================================================================
// Resolved Runtime Theme Snapshot (System State + theme.toml Overrides)
// ============================================================================

struct SystemAccentPalette {
    ColorRgba light3{ColorRgba::FromHex("#99EBFF")};
    ColorRgba light2{ColorRgba::FromHex("#4CC2FF")}; // Win11 Dark Mode primary control fill
    ColorRgba light1{ColorRgba::FromHex("#0091F8")};
    ColorRgba base{ColorRgba::FromHex("#0078D4")};   // Base system accent
    ColorRgba dark1{ColorRgba::FromHex("#0067C0")};  // Win11 Light Mode primary control fill
    ColorRgba dark2{ColorRgba::FromHex("#003E92")};
    ColorRgba dark3{ColorRgba::FromHex("#001A68")};

    bool operator==(const SystemAccentPalette&) const noexcept = default;
};

struct ResolvedTheme {
    bool is_dark_mode{true};
    bool system_transparency_enabled{true};
    bool color_prevalence{false};
    ColorRgba accent_base{ColorRgba::FromHex("#0078D4")};
    ColorRgba accent_color{ColorRgba::FromHex("#4CC2FF")};
    ColorRgba accent_light{ColorRgba::FromHex("#99EBFF")};
    ColorRgba accent_dark{ColorRgba::FromHex("#0091F8")};
    ColorRgba accent_text_fill{ColorRgba::FromHex("#64CBFF")};
    uint32_t accent_color_rgba{0x4CC2FFFFu};

    ThemePalette palette{ThemePalette::DefaultDark()};

    // Wallpaper paths, mode, fit style & fallback
    WallpaperMode wallpaper_mode{WallpaperMode::Image};
    WallpaperFitMode wallpaper_fit_mode{WallpaperFitMode::Fill};
    std::wstring landscape_wallpaper_path;
    std::wstring portrait_wallpaper_path;
    ColorRgba fallback_solid_color{ColorRgba::FromHex("#1E1E2E")};
    bool show_shortcut_arrow{true};

    // Unified shell material preset ("blur" frosted glass vs "win11" Acrylic + solid layers)
    ShellMaterialStyle material_style{ShellMaterialStyle::Blur};
    float corner_radius_dip{8.0f};

    // Typography
    std::wstring font_family{L"Segoe UI Variable Text"};
    std::wstring cjk_fallback_font{L"Microsoft YaHei UI"};
    std::wstring icon_font_family{L"Segoe Fluent Icons"};
    float base_font_size_dip{14.0f};

    bool operator==(const ResolvedTheme&) const noexcept = default;
};

// ============================================================================
// ThemeManager: System Dark/Light & Accent Listener, Override Resolver & DWM Backdrop
// ============================================================================

class ThemeManager {
public:
    using BrushUpdateCallback = std::function<void(const ResolvedTheme&)>;

    ThemeManager();
    ~ThemeManager();

    ThemeManager(const ThemeManager&) = delete;
    ThemeManager& operator=(const ThemeManager&) = delete;

    // Binds ConfigCenter & EventBus, computes initial ResolvedTheme, and creates a
    // hidden broadcast-listener window for WM_SETTINGCHANGE / WM_DWMCOLORIZATIONCOLORCHANGED.
    bool Initialize(
        ConfigCenter* config_center,
        EventBus* event_bus,
        bool create_broadcast_window = true,
        ThreadPool* thread_pool = nullptr);

    void Shutdown() noexcept;

    // Registers the in-place brush cache updater (bound by BrushAndFontCache in Part B).
    // Invoked synchronously BEFORE ThemeAndMaterialChangedEvent is broadcast.
    void SetBrushUpdateCallback(BrushUpdateCallback callback);

    // Thread-safe accessors to the currently active resolved theme.
    [[nodiscard]] ResolvedTheme GetResolvedTheme() const;
    [[nodiscard]] bool IsDarkMode() const noexcept;
    [[nodiscard]] ColorRgba GetAccentColor() const noexcept;
    [[nodiscard]] uint32_t GetAccentColorRgba() const noexcept;
    [[nodiscard]] ThemePalette GetActivePalette() const noexcept;

    // Shared resident CPU-only cache for the active desktop wallpaper (0ms startup reads).
    [[nodiscard]] std::shared_ptr<const CachedDesktopWallpaperThumb> GetDesktopWallpaperThumb() const noexcept;
    [[nodiscard]] bool IsDesktopWallpaperThumbPendingFor(
        std::wstring_view path,
        uint32_t main_w,
        uint32_t main_h,
        WallpaperFitMode fit_mode,
        uint32_t fallback_solid_rgba) const noexcept;
    [[nodiscard]] bool IsDesktopWallpaperThumbPendingForPath(std::wstring_view path) const noexcept;
    [[nodiscard]] bool IsDesktopWallpaperThumbPendingForPathAndOrientation(
        std::wstring_view path,
        bool is_portrait) const noexcept;
    void RefreshDesktopWallpaperThumbCache();

    // Recomputes ResolvedTheme from current system state and ConfigCenter::GetThemeConfig().
    // If anything changed, updates BrushAndFontCache in-place and publishes ThemeAndMaterialChangedEvent.
    bool RefreshTheme(bool force_broadcast = false);

    // Forces WNF transparency policy synchronization and broadcasts ThemeAndMaterialChangedEvent
    // so every shell window re-attaches its DWM Acrylic/Blur backdrop (e.g., after DWM restart
    // or GPU driver reset).
    bool ReapplyAllWindowMaterials(bool force_republish_wnf = true);

    // Marks DWM backdrop as temporarily unavailable (e.g., running on WARP / Microsoft Basic
    // Render Driver while a GPU driver is uninstalled or resetting), forcing clean opaque solid
    // surfaces instead of unblurred low-alpha transparent panels.
    void SetBackdropDegraded(bool degraded) noexcept {
        backdrop_degraded_.store(degraded, std::memory_order_release);
    }
    [[nodiscard]] bool IsBackdropDegraded() const noexcept {
        return backdrop_degraded_.load(std::memory_order_acquire);
    }

    // Handles WM_SETTINGCHANGE ("ImmersiveColorSet" / SPI_SETDESKWALLPAPER),
    // WM_DWMCOLORIZATIONCOLORCHANGED, and WM_DWMCOMPOSITIONCHANGED.
    bool HandleSystemBroadcastMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // Applies DWM dark mode, backdrop composition (Blur for "blur", Acrylic for "win11", Opaque fallback),
    // and corner preference to a window.
    bool ApplyWindowMaterial(
        HWND hwnd,
        ShellSurfaceKind surface_kind = ShellSurfaceKind::Flyout,
        bool apply_rounded_corners = true,
        bool extend_glass_frame = true) const noexcept;

    // Resolves preset surface tint for "blur" frosted glass vs "win11" Acrylic, or high-opacity solid
    // fallback when OS transparency is disabled or DWM backdrop application failed.
    [[nodiscard]] static ColorRgba ResolveWindowSurfaceTint(
        const ResolvedTheme& theme,
        ShellSurfaceKind surface_kind = ShellSurfaceKind::Flyout,
        bool backdrop_succeeded = true,
        bool elevated_flyout = false) noexcept;

    [[nodiscard]] static bool IsBackdropTranslucent(
        const ResolvedTheme& theme,
        bool backdrop_succeeded = true) noexcept {
        return theme.system_transparency_enabled && backdrop_succeeded;
    }

    [[nodiscard]] static bool IsGlassStyleActive(
        const ResolvedTheme& theme,
        bool backdrop_succeeded = true) noexcept {
        return theme.material_style == ShellMaterialStyle::Blur &&
               theme.system_transparency_enabled &&
               backdrop_succeeded;
    }

    // Static OS queries & decoders for system dark mode, transparency, accent palette, and wallpaper.
    [[nodiscard]] static bool QuerySystemDarkMode() noexcept;
    [[nodiscard]] static bool QuerySystemTransparencyEnabled() noexcept;
    [[nodiscard]] static bool IsPowerSaverTransparencySuppressed() noexcept;
    [[nodiscard]] static bool QueryEffectiveTransparencyEnabled() noexcept;
    static void SetPowerSaverTransparencyOverride(
        bool allow_transparency,
        bool mutated_registry = false) noexcept;
    [[nodiscard]] static bool DidPowerSaverTransparencyOverrideMutateRegistry() noexcept;
    [[nodiscard]] static bool QuerySystemColorPrevalence() noexcept;
    static bool PublishSystemTransparencyPolicy(
        bool enabled,
        bool force_update = false) noexcept;
    static bool ApplySystemAccentColor(
        ColorRgba accent_color,
        std::optional<bool> show_on_titlebars = std::nullopt) noexcept;
    static bool ApplySystemColorPrevalence(bool show_on_titlebars) noexcept;
    static bool ApplySystemSolidColorWallpaper(ColorRgba color, bool persist_to_registry = true) noexcept;
    static bool ApplySystemWallpaperFitStyle(WallpaperFitMode fit_mode) noexcept;
    [[nodiscard]] static WallpaperFitMode QuerySystemWallpaperFitStyle() noexcept;
    [[nodiscard]] static std::optional<ColorRgba> QuerySystemSolidBackgroundColor() noexcept;
    [[nodiscard]] static std::vector<std::wstring> QuerySystemRecentWallpaperPaths(size_t max_count = 5);
    static void RecordSystemWallpaperHistory(std::wstring_view wallpaper_path) noexcept;
    static void RemoveSystemWallpaperHistory(std::wstring_view wallpaper_path) noexcept;
    [[nodiscard]] static ColorRgba DecodeDwmAbgrColor(uint32_t abgr) noexcept;
    [[nodiscard]] static std::optional<ColorRgba> ParseWin32RgbTripletString(std::wstring_view rgb_text) noexcept;
    [[nodiscard]] static ColorRgba ResolveEffectiveSystemAccentColor(
        ColorRgba dwm_accent,
        uint32_t color_prevalence,
        std::optional<ColorRgba> hilight_color = std::nullopt) noexcept;
    [[nodiscard]] static std::optional<SystemAccentPalette> DecodeExplorerAccentPalette(
        std::span<const uint8_t> raw_bytes) noexcept;
    [[nodiscard]] static SystemAccentPalette BuildSyntheticAccentPalette(ColorRgba base_accent) noexcept;
    [[nodiscard]] static SystemAccentPalette QuerySystemAccentPalette() noexcept;
    [[nodiscard]] static ColorRgba QuerySystemAccentColor() noexcept;
    [[nodiscard]] static std::wstring QuerySystemDesktopWallpaperPath();
    [[nodiscard]] static uint32_t PackColorRgbaToUint32(const ColorRgba& color) noexcept;

private:
    [[nodiscard]] ResolvedTheme ComputeResolvedTheme(const ThemeConfig& cfg) const;
    void SyncExternalSystemChangesToConfig(bool sync_color_mode, bool sync_wallpaper);
    bool CreateBroadcastListenerWindow() noexcept;
    void DestroyBroadcastListenerWindow() noexcept;
    static LRESULT CALLBACK BroadcastWndProc(
        HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    ConfigCenter* config_center_{nullptr};
    EventBus* event_bus_{nullptr};
    EventBus::ScopedSubscription config_reload_sub_;
    EventBus::ScopedSubscription system_status_sub_;

    mutable std::shared_mutex theme_mutex_;
    ResolvedTheme resolved_theme_;
    BrushUpdateCallback brush_update_callback_;
    std::atomic<bool> backdrop_degraded_{false};
    bool initialized_{false};

    HWND broadcast_hwnd_{nullptr};
    HPOWERNOTIFY energy_saver_notify_handle_{nullptr};
    HPOWERNOTIFY power_saving_notify_handle_{nullptr};
    DesktopWallpaperThumbCache wallpaper_thumb_cache_;
};

} // namespace liteshell::core

namespace liteshell {
using core::ResolvedTheme;
using core::SystemAccentPalette;
using core::ThemeManager;
} // namespace liteshell
