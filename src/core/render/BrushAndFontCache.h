#pragma once

#include "os/pch.h"
#include "os/system/PowerAndSession.h"
#include "core/config/ThemeManager.h"
#include "core/render/RenderEngine.h"

namespace liteshell::core {

// ============================================================================
// 4.1.2 Semantic Theme Brush Roles (Updated In-Place on Theme Change)
// ============================================================================

enum class ThemeBrushRole : uint8_t {
    BgPrimary = 0,
    BgSurface,
    BgElevated,
    TextPrimary,
    TextSecondary,
    TextDisabled,
    BorderSubtle,
    BorderFocus,
    Accent,
    AccentLight,
    AccentDark,
    AccentSubtle,
    AccentText,
    AccentTextFill,
    Danger,
    Warning,
    Success,
    WallpaperFallback,
    HoverOverlay,
    PressedOverlay,
    SelectionFill,
    Transparent,
    White,
    Black,
    Count
};

// ============================================================================
// 4.1.2 Semantic Typography Format Roles
// ============================================================================

enum class TextFormatRole : uint8_t {
    Caption = 0,     // 12 DIP Regular
    Body,            // 14 DIP Regular (base_font_size_dip)
    BodyStrong,      // 14 DIP SemiBold
    Subtitle,        // 16 DIP SemiBold
    Title,           // 20 DIP SemiBold
    Header,          // 24 DIP Bold
    Monospace,       // 13 DIP Consolas
    IconSmall,       // 12 DIP Centered Segoe Fluent Icons
    IconRegular,     // 16 DIP Centered Segoe Fluent Icons
    IconMedium,      // 20 DIP Centered Segoe Fluent Icons
    IconLarge,       // 24 DIP Centered Segoe Fluent Icons
    Count
};

// ============================================================================
// 4.1.2 System Native Vector Icon Glyphs (Segoe Fluent Icons / MDL2 Assets)
// ============================================================================

enum class FluentIconGlyph : wchar_t {
    None               = 0x0000,

    // Taskbar & Start Menu
    WindowsLogo        = 0xE782,
    GlobalNavButton    = 0xE700,
    Search             = 0xE721,
    TaskView           = 0xE7C4,
    TaskManager        = 0xE9D9, // Diagnostic ECG pulse (official Win11 Task Manager style)
    Settings           = 0xE713,
    ControlPanel       = 0xE9E9, // Minimalist 2-row sliders (distinct from Settings gear)
    TaskbarPanels      = 0xE90E, // DockBottom screen with bottom taskbar
    SystemDevice       = 0xE770, // Minimalist modern laptop/system device
    ComputerManage     = 0xE977, // PC1 upright tower + monitor (distinct from ThisPC & ShieldAdmin)
    WindowsUpdate      = 0xE895, // Dual circular sync arrows
    EventLog           = 0xE9F9, // Activity / event log page
    AppWindow          = 0xE737, // 2-stroke minimalist application window (app fallback & Open With)
    AllApps            = 0xE71D, // All apps list
    PowerButton        = 0xE7E8,
    Lock               = 0xE72E,
    SignOut            = 0xF3B1,
    SwitchUser         = 0xE748, // Person with swap arrows
    Sleep              = 0xE708,
    Hibernate          = 0xF8F3, // Custom lightweight D2D vector: crescent moon + disk-sleep bar
    Restart            = 0xE777,
    Pin                = 0xE718,
    Unpin              = 0xE77A,
    Pinned             = 0xE840,
    ShieldAdmin        = 0xEA18,
    EndTask            = 0xECC9, // Blocked2 minus-in-circle (terminate task)
    CircleFill         = 0xEA3B, // Glyph-atlas circle primitive for sliders & indicators

    // Chevrons & Window Chrome
    ChevronUp          = 0xE70E,
    ChevronDown        = 0xE70D,
    ChevronLeft        = 0xE76B,
    ChevronRight       = 0xE76C,
    ArrowUp            = 0xE74A,
    ArrowDown          = 0xE74B,
    ArrowLeft          = 0xE72B,
    ArrowRight         = 0xE72A,
    Eject              = 0xF847,
    ChromeMinimize     = 0xE921,
    ChromeMaximize     = 0xE922,
    ChromeRestore      = 0xE923,
    ChromeClose        = 0xE8BB,
    Cancel             = 0xE711,
    Add                = 0xE710,
    More               = 0xE712,
    CheckMark          = 0xE73E,

    // Quick Settings, Status Area & OSD
    Wifi               = 0xE701, // 4 bars (full)
    Wifi1              = 0xE872, // 1 bar (dot)
    Wifi2              = 0xE873, // 2 bars
    Wifi3              = 0xE874, // 3 bars
    NetworkEthernet        = 0xE839,
    NetworkOffline         = 0xF384, // Win11 native disconnected / no-internet globe
    NetworkDisconnect      = 0xEB55, // EthernetError / disconnect RDP
    NetworkDrive           = 0xE8CE, // Modern horizontal drive on network bus (paired with HardDrive 0xEDA2)
    NetworkDriveDisconnect = 0xE8CD, // Slashed network drive (paired with NetworkDrive 0xE8CE)
    Bluetooth          = 0xE702,
    MobileHotspot      = 0xE88A,
    AirplaneMode       = 0xE709,
    VolumeMute         = 0xE74F,
    Volume0            = 0xE992,
    Volume1            = 0xE993,
    Volume2            = 0xE994,
    Volume3            = 0xE995,
    AudioOutput        = 0xE7F5,
    Brightness         = 0xE706,
    Battery0            = 0xE850,
    Battery5            = 0xE855,
    Battery10           = 0xE83F,
    BatteryCharging     = 0xE85E,
    LightningBolt       = 0xE945,
    BatterySaver        = 0xEC0A, // Sustainable (two leaves, Win11 24H2 Energy Saver)
    MobBattery0         = 0xEBA0, // 0xEBA0..0xEBAA: Full-width taskbar battery 0%..100% (11 steps)
    MobBattery10        = 0xEBAA,
    MobBatteryCharging0 = 0xEBAB, // 0xEBAB..0xEBB5: Full-width taskbar charging battery 0%..100%
    MobBatteryCharging10= 0xEBB5,
    MobBatterySaver0    = 0xEBB6, // 0xEBB6..0xEBC0: Full-width taskbar saver battery 0%..100%
    MobBatterySaver10   = 0xEBC0,
    RotationLock        = 0xE755, // Circular rotation arrow with padlock
    Calendar           = 0xE787,
    Clock              = 0xE823,
    Timer              = 0xE916, // Stopwatch timer (distinct from Clock)
    History            = 0xE81C, // Clock rewind (restore defaults / history)

    // Media SMTC Controls
    MediaPlay          = 0xE768,
    MediaPause         = 0xE769,
    MediaPrevious      = 0xE892,
    MediaNext          = 0xE893,
    MusicNote          = 0xEC4F,

    // File Manager, Desktop & Context Menu
    Folder             = 0xE8B7,
    FolderOpen         = 0xE838,
    OpenInNewWindow    = 0xE8A7,
    Document           = 0xE8A5,
    DesktopMonitor     = 0xE90E, // DockBottom desktop canvas + bottom taskbar (distinct from ThisPC & SecondScreen)
    Download           = 0xE896,
    Pictures           = 0xEB9F,
    Video              = 0xE714,
    ThisPC             = 0xE7F4, // Clean modern wide display on minimal stand
    HardDrive          = 0xEDA2,
    OpticalDisc        = 0xE958, // Win11 Segoe Fluent Icons optical disc / CD-DVD / ISO
    UsbDrive           = 0xE88E, // Win11 Segoe Fluent Icons USB / removable drive
    RecycleBinEmpty    = 0xE74D, // Clean hollow native Recycle Bin
    RecycleBinFull     = 0xF8F1, // Native 0xE74D + exact Contour-2 translucent Theme Accent fill
    UserFolder         = 0xE77B,
    NetworkGlobe       = 0xE774,
    ShortcutArrow      = 0xF8F2, // Custom lightweight D2D vector: crisp curved up-right shortcut arrow
    Refresh            = 0xE72C,
    Undo               = 0xE7A7,
    Redo               = 0xE7A6,
    Revert             = 0xE845, // Curved return arrow (Recycle Bin restore)
    Send               = 0xE724, // Minimalist paper airplane (Send To)
    Copy               = 0xE8C8,
    Cut                = 0xE8C6,
    Paste              = 0xE77F,
    Delete             = 0xE74D,
    Rename             = 0xE8AC,
    NewFolder          = 0xE8F4,
    Properties         = 0xE946,
    Sort               = 0xE8CB,
    Filter             = 0xE71C,
    ViewGrid           = 0xF0E2,
    ViewList           = 0xE8FD,
    PreviewPane        = 0xE89F,
    Terminal           = 0xF8F0, // Custom lightweight D2D vector: tight-corner modern >_ window
    ZipFolder          = 0xF012, // Win11 Segoe Fluent Icons compressed archive / zip folder
    Cloud              = 0xE753, // Win11 Segoe Fluent Icons Cloud sync root / online-only
    CloudDownload      = 0xEBD3, // Win11 Segoe Fluent Icons Cloud download / keep on device

    // Plugins & Status Badges
    ClipboardList      = 0xF0E3,
    Calculator         = 0xE8EF,
    Info               = 0xE946,
    Warning            = 0xE7BA,
    ErrorBadge         = 0xEA39,
    Ringer             = 0xEA8F,
    RingerSilent       = 0xE7ED,
    BellOutline        = 0xF2A3, // Win11 Segoe Fluent Icons hollow notification bell
    BellFilled         = 0xF2A5, // Win11 Segoe Fluent Icons filled notification bell
    BellSnoozeOutline  = 0xF285, // Win11 Segoe Fluent Icons hollow notification bell with zz (DND off)
    BellSnoozeFilled   = 0xF2A8, // Win11 Segoe Fluent Icons filled notification bell with zz (DND on)
    RedEye             = 0xE7B3,
    Hide               = 0xED1A,
    QrCode             = 0xED14,
    Headphone          = 0xE7F6,
    Keyboard           = 0xE765,
    Mouse              = 0xE962,
    CellPhone          = 0xE8EA,
    Print              = 0xE749,
    Devices            = 0xE772,
    ProjectScreen      = 0xEBC6,
    SecondScreen       = 0xE7F4, // External display monitor
    DuplicateScreen    = 0xF57D,
    CastConnect        = 0xEC15, // Wireless cast screen with broadcast waves
    NightLight         = 0xF08C, // Win11 native half-warm sun (distinct from Dark/Light moon)
    KeepAwake          = 0xEC32, // Coffee cup (modern keep-awake glyph)
    Accessibility      = 0xE776, // Win11 native EaseOfAccess person-in-circle
    ZoomMagnifier      = 0xE71E, // Magnifier zoom glass
    ColorPalette       = 0xE790, // Color filters palette
    SpeechNarrator     = 0xEFA9, // Speech / Narrator glyph
    ClosedCaption      = 0xED1E, // Live captions CC glyph
    SpeakerMono        = 0xE767, // Volume / Mono audio glyph
    Microphone         = 0xE720,
    MicOff             = 0xF781, // Clean single-slash MicOff2 (unified across Quick Settings & Recorder)
    Camera             = 0xE722, // Win11 Segoe Fluent Icons camera
    Location           = 0xF8F4, // Custom lightweight D2D vector: modern 45-degree tilted location arrow
    VolumeMixer        = 0xE9E9,
    ThemeContrast      = 0xE7A1,
    Personalize        = 0xE771, // Win11 native Personalize brush icon
    ThemeSun           = 0xF8F5, // Custom lightweight D2D vector: minimalist horizon sunrise (Light mode)
    ThemeMoon          = 0xF8F6, // Custom lightweight D2D vector: crescent moon + sparkle stars (Dark mode)
};

[[nodiscard]] constexpr FluentIconGlyph ResolveWifiSignalGlyph(
    uint32_t signal_quality) noexcept {
    if (signal_quality >= 75u) {
        return FluentIconGlyph::Wifi;
    }
    if (signal_quality >= 50u) {
        return FluentIconGlyph::Wifi3;
    }
    if (signal_quality >= 25u) {
        return FluentIconGlyph::Wifi2;
    }
    return FluentIconGlyph::Wifi1;
}

[[nodiscard]] constexpr FluentIconGlyph ResolveBatteryIconGlyph(
    const os::BatteryStatusSnapshot& bat) noexcept {
    const uint32_t pct = (bat.percent <= 100u) ? bat.percent : 100u;
    uint32_t level = 10u;
    if (pct <= 3u) {
        level = 0u;
    } else if (pct >= 96u) {
        level = 10u;
    } else {
        level = std::clamp<uint32_t>((pct + 5u) / 10u, 1u, 9u);
    }

    if (bat.ac_online || bat.is_charging ||
        bat.visual_state == os::BatteryVisualState::Charging ||
        bat.visual_state == os::BatteryVisualState::PluggedInNotCharging ||
        bat.visual_state == os::BatteryVisualState::PluggedInFull) {
        return static_cast<FluentIconGlyph>(
            static_cast<wchar_t>(FluentIconGlyph::MobBatteryCharging0) +
            static_cast<wchar_t>(level));
    }

    if (bat.battery_saver || bat.visual_state == os::BatteryVisualState::DischargingSaver) {
        return static_cast<FluentIconGlyph>(
            static_cast<wchar_t>(FluentIconGlyph::MobBatterySaver0) +
            static_cast<wchar_t>(level));
    }

    return static_cast<FluentIconGlyph>(
        static_cast<wchar_t>(FluentIconGlyph::MobBattery0) +
        static_cast<wchar_t>(level));
}

[[nodiscard]] constexpr ThemeBrushRole ResolveBatteryBrushRole(
    const os::BatteryStatusSnapshot& bat) noexcept {
    if (bat.visual_state == os::BatteryVisualState::DischargingCritical ||
        bat.visual_state == os::BatteryVisualState::DischargingLow) {
        return ThemeBrushRole::Danger;
    }
    if (bat.battery_saver || bat.visual_state == os::BatteryVisualState::DischargingSaver) {
        return ThemeBrushRole::Warning;
    }
    if (bat.visual_state == os::BatteryVisualState::Charging) {
        return ThemeBrushRole::Success;
    }
    return ThemeBrushRole::TextPrimary;
}

// ============================================================================
// BrushAndFontCache: In-Place Theme Brush Pool, DWrite Format Cache & Fluent Icons
// ============================================================================

class BrushAndFontCache {
public:
    static constexpr size_t kMaxCustomSolidBrushes = 256;
    static constexpr size_t kMaxCustomTextFormats = 128;

    BrushAndFontCache();
    ~BrushAndFontCache();

    BrushAndFontCache(const BrushAndFontCache&) = delete;
    BrushAndFontCache& operator=(const BrushAndFontCache&) = delete;

    // Binds to RenderEngine and ThemeManager, creates all semantic brushes and
    // text formats, and hooks ThemeManager::SetBrushUpdateCallback for in-place updates.
    bool Initialize(RenderEngine* render_engine, ThemeManager* theme_manager = nullptr);

    void Shutdown() noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // In-Place Theme Update & Device Lost Recovery
    // ------------------------------------------------------------------------

    // Updates all semantic solid-color brushes in-place via ID2D1SolidColorBrush::SetColor.
    // Rebuilds typography formats only if font families or base font size changed.
    void UpdateFromTheme(const ResolvedTheme& theme);

    // Rebuilds CJK font fallback chain, locale-bound text formats, and clears cached layouts on UI language switch.
    void RefreshForLanguageChange();

    // Recreates all GPU brushes on the new D2D device after Device Lost recovery.
    bool RecreateDeviceResources();

    // ------------------------------------------------------------------------
    // Semantic & Custom Brush Accessors
    // ------------------------------------------------------------------------

    [[nodiscard]] ID2D1SolidColorBrush* GetBrush(ThemeBrushRole role) const noexcept;
    [[nodiscard]] ColorRgba GetBrushColor(ThemeBrushRole role) const noexcept;

    // Retrieves or creates a cached solid-color brush for an arbitrary RGBA color.
    [[nodiscard]] ID2D1SolidColorBrush* GetOrCreateSolidBrush(const ColorRgba& color);

    // Creates a linear gradient brush on the shared D2D context.
    [[nodiscard]] Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> CreateLinearGradientBrush(
        const PointF& start_point,
        const PointF& end_point,
        const ColorRgba& start_color,
        const ColorRgba& end_color) const;

    // ------------------------------------------------------------------------
    // Typography & TextFormat / TextLayout Accessors
    // ------------------------------------------------------------------------

    [[nodiscard]] IDWriteTextFormat* GetTextFormat(TextFormatRole role) const noexcept;

    // Returns the resolved vector icon font family ("Segoe Fluent Icons" or fallback "Segoe MDL2 Assets").
    [[nodiscard]] std::wstring GetResolvedIconFontFamily() const;

    // Returns the shared controlled CJK font fallback chain (or nullptr if unavailable).
    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteFontFallback> GetCjkFontFallback() const noexcept;

    [[nodiscard]] IDWriteTextFormat* GetOrCreateTextFormat(
        std::wstring_view font_family,
        float font_size_dip,
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT text_align = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT para_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING wrapping = DWRITE_WORD_WRAPPING_NO_WRAP);

    [[nodiscard]] IDWriteTextFormat* GetOrCreateIconFormat(float icon_size_dip);

    // Creates a DirectWrite text layout with optional single-line ellipsis trimming.
    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> CreateTextLayout(
        std::wstring_view text,
        IDWriteTextFormat* format,
        float max_width_dip,
        float max_height_dip,
        bool enable_ellipsis_trimming = true) const;

    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> CreateTextLayout(
        std::wstring_view text,
        TextFormatRole role,
        float max_width_dip,
        float max_height_dip,
        bool enable_ellipsis_trimming = true) const;

    // Estimates single-line text width (in DIPs) when DirectWrite is unavailable.
    [[nodiscard]] static float EstimateSingleLineWidthDip(
        std::wstring_view text,
        float font_size_dip = 14.0f) noexcept;

    [[nodiscard]] static float EstimateSingleLineWidthDip(
        std::wstring_view text,
        TextFormatRole role) noexcept;

    // Measures exact single-line text width (in DIPs) using a NO_WRAP DirectWrite layout.
    // Results are memoized in a lightweight width-only LRU (never holds IDWriteTextLayout
    // or pollutes the draw layout cache), making hot-path paint calls cheap. Automatically
    // falls back to EstimateSingleLineWidthDip if DirectWrite is unavailable.
    [[nodiscard]] float MeasureSingleLineWidthDip(
        std::wstring_view text,
        IDWriteTextFormat* format,
        float max_width_dip = 8192.0f) const noexcept;

    [[nodiscard]] float MeasureSingleLineWidthDip(
        std::wstring_view text,
        TextFormatRole role,
        float max_width_dip = 8192.0f) const noexcept;

    // Null-safe convenience overload for layout code where BrushAndFontCache may be absent.
    [[nodiscard]] static float MeasureSingleLineWidthDip(
        const BrushAndFontCache* brushes,
        std::wstring_view text,
        TextFormatRole role,
        float max_width_dip = 8192.0f) noexcept;

    // Retrieves or creates a cached read-only DirectWrite text layout (LRU-bounded).
    // Callers must NOT mutate the returned IDWriteTextLayout (use CreateTextLayout if mutating ranges/alignment).
    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> GetOrCreateTextLayout(
        std::wstring_view text,
        IDWriteTextFormat* format,
        float max_width_dip,
        float max_height_dip,
        bool enable_ellipsis_trimming = true);

    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> GetOrCreateTextLayout(
        std::wstring_view text,
        TextFormatRole role,
        float max_width_dip,
        float max_height_dip,
        bool enable_ellipsis_trimming = true);

    void ClearTextLayoutCache() noexcept;
    void TrimTransientCaches() noexcept;
    [[nodiscard]] size_t GetCachedTextLayoutCount() const noexcept;
    [[nodiscard]] uint64_t GetTypographyGeneration() const noexcept {
        return typography_generation_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // Segoe Fluent Icons Vector Glyph Rendering Helpers
    // ------------------------------------------------------------------------

    void DrawWindowsStartLogo(
        ID2D1RenderTarget* render_target,
        const RectF& bounds_dip,
        ID2D1Brush* brush,
        float logo_size_dip = 18.0f) const noexcept;

    void DrawWindowsStartLogo(
        ID2D1RenderTarget* render_target,
        const RectF& bounds_dip,
        ThemeBrushRole color_role,
        float logo_size_dip = 18.0f) const noexcept {
        DrawWindowsStartLogo(render_target, bounds_dip, GetBrush(color_role), logo_size_dip);
    }

    // Draws the authentic 4-quadrant shaded Windows 11 Start Menu logo using cached accent brushes.
    void DrawWindowsStartLogoShaded(
        ID2D1RenderTarget* render_target,
        const RectF& bounds_dip,
        float logo_size_dip = 18.5f,
        bool brighten_active = false);

    // Draws the Windows 11 dual-card Task View taskbar icon with crisp pixel-snapped vector geometry.
    void DrawWin11TaskViewIcon(
        ID2D1RenderTarget* render_target,
        const RectF& bounds_dip,
        float icon_size_dip = 22.0f,
        bool hovered_or_active = false);

    // Draws the modern Fluent magnifying glass search logo using cached accent gradient/solid brushes.
    void DrawLauncherSearchLogo(
        ID2D1RenderTarget* render_target,
        const RectF& bounds_dip,
        float logo_size_dip = 32.0f);

    // Draws a modern Windows 11 24H2 horizontal pill vector battery (~23.5 x 11.0 DIP)
    // with translucent inner track, proportional rounded fill bar, and crisp AC bolt badge.
    void DrawModernBatteryIcon(
        ID2D1RenderTarget* render_target,
        const RectF& bounds_dip,
        const os::BatteryStatusSnapshot& bat,
        uint32_t dpi = 96,
        float opacity = 1.0f,
        float target_width_dip = 18.75f);

    void DrawIconGlyph(
        ID2D1RenderTarget* render_target,
        wchar_t glyph_code,
        const RectF& bounds_dip,
        ID2D1Brush* brush,
        float icon_size_dip = 16.0f);

    void DrawIconGlyph(
        ID2D1RenderTarget* render_target,
        FluentIconGlyph glyph,
        const RectF& bounds_dip,
        ID2D1Brush* brush,
        float icon_size_dip = 16.0f) {
        DrawIconGlyph(render_target, static_cast<wchar_t>(glyph), bounds_dip, brush, icon_size_dip);
    }

    void DrawIconGlyph(
        ID2D1RenderTarget* render_target,
        FluentIconGlyph glyph,
        const RectF& bounds_dip,
        ThemeBrushRole brush_role,
        float icon_size_dip = 16.0f) {
        DrawIconGlyph(render_target, static_cast<wchar_t>(glyph), bounds_dip, GetBrush(brush_role), icon_size_dip);
    }

    // Zero-curve 9-slice rounded rectangle (and full circle when radius >= half min side) using
    // cached 4x4-SSAA premultiplied corner-disk sprites + aliased FillRectangle interior.
    // Eliminates D2D curve tessellation so panels with many pills/sliders stay well below
    // Qualcomm Adreno's ~20-curve dynamic VB cliff (which otherwise pins 64 MB of UMA VidMm slabs).
    void FillRoundedRectZeroCurve(
        ID2D1DeviceContext* dc,
        float scale_factor,
        const D2D1_RECT_F& rect_dip,
        float radius_dip,
        ColorRgba color) noexcept;

    // Only enables DirectWrite color-font glyph enumeration when text may contain color emoji/symbols;
    // plain ASCII, numbers, CJK, and monochrome UI glyphs take the fast monochrome D2D path.
    [[nodiscard]] static D2D1_DRAW_TEXT_OPTIONS ResolveDrawTextOptions(std::wstring_view text) noexcept {
        for (const wchar_t ch : text) {
            if ((ch >= 0xD800u && ch <= 0xDFFFu) ||
                (ch >= 0x2000u && ch <= 0x33FFu) ||
                ch == 0xFE0Fu) {
                return D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT;
            }
        }
        return D2D1_DRAW_TEXT_OPTIONS_NONE;
    }

private:
    void ComputeRoleColors(const ResolvedTheme& theme, std::array<ColorRgba, static_cast<size_t>(ThemeBrushRole::Count)>& out_colors) const noexcept;
    void RetireAllCachedTextFormatsLocked();
    bool RebuildSemanticTextFormats(const ResolvedTheme& theme);
    [[nodiscard]] std::wstring ResolveInstalledPrimaryFontFamily(std::wstring_view preferred_family) const;
    [[nodiscard]] std::wstring ResolveInstalledIconFontFamily(std::wstring_view preferred_family) const;
    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteFontFallback> BuildCjkFontFallback(
        std::wstring_view preferred_cjk_family) const;

    RenderEngine* render_engine_{nullptr};
    ThemeManager* theme_manager_{nullptr};
    uint64_t recovery_listener_id_{0};
    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> typography_generation_{1};

    mutable std::shared_mutex cache_mutex_;
    ResolvedTheme active_theme_;
    Language active_language_{Language::ZhCN};
    std::wstring resolved_primary_font_family_{L"Segoe UI Variable Text"};
    std::wstring resolved_icon_font_family_{L"Segoe Fluent Icons"};
    Microsoft::WRL::ComPtr<IDWriteFontFallback> cjk_font_fallback_;

    std::array<ColorRgba, static_cast<size_t>(ThemeBrushRole::Count)> role_colors_{};
    std::array<Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>, static_cast<size_t>(ThemeBrushRole::Count)> semantic_brushes_{};
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>> custom_solid_brushes_;
    std::unordered_map<uint32_t, Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>> previous_solid_brushes_;

    std::array<Microsoft::WRL::ComPtr<IDWriteTextFormat>, static_cast<size_t>(TextFormatRole::Count)> semantic_formats_{};
    std::array<Microsoft::WRL::ComPtr<IDWriteTextFormat>, static_cast<size_t>(TextFormatRole::Count)> previous_semantic_formats_{};
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<IDWriteTextFormat>> custom_formats_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<IDWriteTextFormat>> previous_formats_;
    std::vector<Microsoft::WRL::ComPtr<IDWriteTextFormat>> retired_formats_;

    inline static constexpr size_t kMaxCachedTextLayouts = 512;
    struct CachedTextLayoutEntry {
        uint64_t key_hash{0};
        std::wstring text;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
        int32_t quantized_width{0};
        int32_t quantized_height{0};
        bool enable_ellipsis_trimming{false};
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        std::list<uint64_t>::iterator lru_iterator;
    };
    std::list<uint64_t> text_layout_lru_;
    std::unordered_map<uint64_t, CachedTextLayoutEntry> text_layout_cache_;

    inline static constexpr size_t kMaxCachedSingleLineWidths = 256;
    inline static constexpr size_t kMaxCachedSingleLineTextLength = 256;
    struct CachedSingleLineWidthEntry {
        std::wstring text;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
        float width_dip{0.0f};
        std::list<uint64_t>::iterator lru_iterator;
    };
    mutable std::list<uint64_t> single_line_width_lru_;
    mutable std::unordered_map<uint64_t, CachedSingleLineWidthEntry> single_line_width_cache_;

    [[nodiscard]] Microsoft::WRL::ComPtr<ID2D1StrokeStyle> GetOrCreateRoundStrokeStyle();
    bool TryDrawCustomVectorGlyph(
        ID2D1RenderTarget* render_target,
        wchar_t glyph_code,
        const RectF& bounds_dip,
        ID2D1Brush* brush,
        float icon_size_dip);

    static constexpr wchar_t kCustomVectorGlyphFirst = 0xF8F0;
    static constexpr wchar_t kCustomVectorGlyphLast  = 0xF8F6;
    static constexpr size_t kCustomVectorGlyphCount  =
        static_cast<size_t>(kCustomVectorGlyphLast - kCustomVectorGlyphFirst + 1);

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> battery_bolt_geometry_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> battery_bolt_cutout_geometry_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> round_cap_stroke_style_;
    std::array<Microsoft::WRL::ComPtr<ID2D1PathGeometry>, kCustomVectorGlyphCount> custom_vector_geometries_{};
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> launcher_search_gradient_brush_;
    uint32_t launcher_search_gradient_accent_key_{0};

    inline static constexpr size_t kMaxCachedCornerDisks = 64;
    struct CornerDiskCacheEntry {
        uint32_t r_px{0};
        uint32_t premul_bgra{0};
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    };
    std::vector<CornerDiskCacheEntry> corner_disk_cache_;
};

} // namespace liteshell::core

namespace liteshell {
using core::BrushAndFontCache;
using core::FluentIconGlyph;
using core::TextFormatRole;
using core::ThemeBrushRole;
} // namespace liteshell
