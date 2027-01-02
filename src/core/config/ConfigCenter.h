#pragma once

#include "os/pch.h"
#include "os/system/FileSystemUtils.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"

namespace liteshell::core {

// ============================================================================
// 7.3.1 config.toml Strongly-Typed Configuration Model
// ============================================================================

struct GeneralConfig {
    std::string language{"zh-CN"};  // "zh-CN" | "zh-TW" | "en-US"
    std::string log_level{"info"};  // "debug" | "info" | "warn" | "error"
    bool auto_check_updates{true};
    std::string ignored_update_version;
    bool power_saver_auto_disable_on_ac{true};

    bool operator==(const GeneralConfig&) const noexcept = default;
};

struct DesktopConfig {
    bool default_show_icons{true};
    bool default_auto_arrange{false};
    bool default_align_to_grid{true};
    std::string default_icon_size_tier{"medium"}; // "small" | "medium" | "large" | "extra_large"
    std::string default_sort_by{"name"};          // "name" | "size" | "type" | "date_modified"
    bool default_sort_ascending{true};
    bool show_this_pc{false};
    bool show_recycle_bin{false};
    bool show_control_panel{false};
    bool show_user_folder{false};
    bool show_network{false};

    bool operator==(const DesktopConfig&) const noexcept = default;
};

struct TaskbarConfig {
    std::string visibility_mode{"always_visible"}; // "always_visible" | "half_hidden" | "auto_hide"
    std::string alignment{"center"};               // "center" | "left"
    int32_t height_dip{48};
    int32_t half_hidden_height_dip{24};
    uint32_t auto_hide_delay_ms{400};
    bool show_on_secondary_monitors{true};
    std::string multi_monitor_filter{"all_monitors"}; // "all_monitors" | "current_monitor_only"
    std::string touch_keyboard_icon{"auto"};          // "auto" | "always" | "never"
    bool show_task_view_button{true};
    bool enable_alt_tab_switcher{true};
    bool show_clock_seconds{false};
    std::string clock_date_format{"yyyy/MM/dd"};      // "yyyy/MM/dd" | "yyyy-MM-dd" | "yyyy.MM.dd" | "yy/MM/dd" | "MM/dd/yyyy" | "MM/dd" | "MM/dd_weekday"
    bool clock_date_pad_zero{true};

    [[nodiscard]] events::TaskbarVisibilityMode GetVisibilityModeEnum() const noexcept {
        return events::ParseTaskbarVisibilityMode(visibility_mode);
    }

    bool operator==(const TaskbarConfig&) const noexcept = default;
};

struct StartMenuConfig {
    int32_t grid_columns{6};
    int32_t grid_rows{6};
    bool hide_user_avatar{false};
    bool hide_user_name{false};

    bool operator==(const StartMenuConfig&) const noexcept = default;
};

enum class QuickSettingsLayoutStyle : uint8_t {
    Bento = 0, // "bento": Modern modular Bento cards & squircle tiles
    Win11 = 1, // "win11": Native Win11 3-column split-capsule grid & thin sliders
};

[[nodiscard]] constexpr QuickSettingsLayoutStyle ParseQuickSettingsLayoutStyle(
    std::string_view raw) noexcept {
    if (raw.size() == 5) {
        auto lower = [](char c) constexpr noexcept -> char {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (lower(raw[0]) == 'b' && lower(raw[1]) == 'e' && lower(raw[2]) == 'n' &&
            lower(raw[3]) == 't' && lower(raw[4]) == 'o') {
            return QuickSettingsLayoutStyle::Bento;
        }
    }
    return QuickSettingsLayoutStyle::Win11;
}

struct FlyoutsConfig {
    std::string quick_settings_style{"win11"};        // "win11" | "bento"
    std::string calendar_first_day_of_week{"monday"}; // "monday" | "sunday"
    uint32_t osd_timeout_ms{1500};
    uint32_t osd_toast_timeout_ms{3000};
    bool notifications_enabled{true};
    bool notification_sound_enabled{true};
    bool notification_do_not_disturb{false};
    bool notification_dnd_schedule_enabled{false};
    uint32_t notification_dnd_schedule_start_hour{22};
    uint32_t notification_dnd_schedule_end_hour{7};
    bool notification_dnd_when_duplicating{true};
    bool notification_dnd_when_fullscreen{true};
    bool notification_dnd_after_feature_update{true};
    bool notification_show_unread_indicator{true};
    uint32_t notification_timeout_ms{5000};
    std::vector<std::string> notification_muted_apps;
    std::vector<std::string> quick_settings_tile_order{
        "wlan",
        "bluetooth",
        "hotspot",
        "airplane",
        "night_light",
        "keep_awake",
        "project",
        "cast",
        "energy_saver",
        "rotation_lock",
        "accessibility",
    };

    [[nodiscard]] QuickSettingsLayoutStyle GetQuickSettingsStyleEnum() const noexcept {
        return ParseQuickSettingsLayoutStyle(quick_settings_style);
    }

    bool operator==(const FlyoutsConfig&) const noexcept = default;
};

struct FileManagerConfig {
    std::string default_start_page{"this_pc"}; // "this_pc" | "desktop" | "custom_path"
    std::wstring custom_start_path;
    bool open_folder_in_new_window{false};
    bool show_file_extensions{true};
    bool show_hidden_files{false};
    bool show_super_hidden_files{false};
    bool show_item_checkboxes{false};
    bool enable_third_party_context_menu{true};
    uint32_t large_selection_threshold{64};
    uint32_t slow_extension_timeout_ms{200};
    std::vector<std::wstring> blocked_context_menu_clsids;

    bool operator==(const FileManagerConfig&) const noexcept = default;
};

struct LauncherDefaultScanSource {
    std::string id;        // Canonical source identifier (e.g. "common_programs")
    std::wstring path;     // Resolved physical directory path
    int32_t max_depth{1};  // Fixed built-in traversal depth (1 or 4)
};

struct LauncherCustomRoot {
    std::wstring path;
    int32_t max_depth{2};  // Per-root traversal depth clamped to [1..6]

    bool operator==(const LauncherCustomRoot&) const noexcept = default;
};

struct LauncherPluginConfig {
    bool enabled{true};
    bool scan_roots_customized{false};
    std::vector<LauncherCustomRoot> scan_roots;
    std::vector<std::wstring> custom_paths;
    std::vector<LauncherCustomRoot> custom_roots;
    std::vector<std::string> disabled_default_sources;

    bool operator==(const LauncherPluginConfig&) const noexcept = default;
};

// Queries the 4 core built-in Start Menu / Desktop scan roots with their default depths.
[[nodiscard]] std::vector<LauncherDefaultScanSource> QueryDefaultLauncherScanSources();

// Resolves the effective unified scan root list (.lnk + .exe) from LauncherPluginConfig.
[[nodiscard]] std::vector<LauncherCustomRoot> ResolveEffectiveLauncherScanRoots(
    const LauncherPluginConfig& launcher_cfg);

// Returns true if the effective launcher scan roots match the 4 core defaults (paths + depths).
[[nodiscard]] bool AreLauncherScanRootsDefault(const LauncherPluginConfig& launcher_cfg);

struct ClipboardPluginConfig {
    bool enabled{true};
    uint32_t max_history_items{0};
    uint32_t max_image_size_mb{10};
    uint32_t ignore_office_delay_render_over_mb{16};

    bool operator==(const ClipboardPluginConfig&) const noexcept = default;
};

struct ScreenCapturePluginConfig {
    bool use_enhanced_ocr{false};
    bool snip_auto_save{true};
    std::wstring snip_save_dir;          // Empty = system default Screenshots folder
    std::wstring record_save_dir;        // Empty = system default Videos\Screen Recordings folder
    uint32_t record_fps{60};                       // 30 | 60 | 120
    std::string record_quality{"original"};        // "standard" | "high" | "original"
    std::string record_encoder_mode{"hardware"};   // "hardware" | "software"
    std::string record_codec{"h264"};              // "h264" | "hevc" | "av1"
    std::string record_gpu_id;                     // Empty = auto (follow capture display GPU), else "<ven>:<dev>:<subsys>:<rev>"

    bool operator==(const ScreenCapturePluginConfig&) const noexcept = default;
};

struct StartupConfig {
    bool enabled{true};
    uint32_t delay_ms{300}; // clamp 0..10000

    bool operator==(const StartupConfig&) const noexcept = default;
};

struct AppConfig {
    GeneralConfig general;
    DesktopConfig desktop;
    TaskbarConfig taskbar;
    StartMenuConfig start_menu;
    FlyoutsConfig flyouts;
    FileManagerConfig file_manager;
    LauncherPluginConfig launcher_plugin;
    ClipboardPluginConfig clipboard_plugin;
    ScreenCapturePluginConfig screen_capture_plugin;
    StartupConfig startup;

    bool operator==(const AppConfig&) const noexcept = default;
};

// ============================================================================
// 7.3.2 theme.toml Strongly-Typed Configuration Model
// ============================================================================

enum class ThemeColorMode : uint8_t {
    System = 0, // "system"
    Dark,       // "dark"
    Light,      // "light"
};

enum class ShellMaterialStyle : uint8_t {
    Blur = 0,  // "blur": Frosted-glass shell & translucent sub-surfaces
    Win11 = 1, // "win11": Native Win11 Acrylic flyouts/bars + solid Explorer/card layers
};

enum class ShellSurfaceKind : uint8_t {
    Taskbar = 0,
    StartMenu = 1,
    Flyout = 2,
    FileManager = 3,
    Plugin = 4,
};

enum class WallpaperMode : uint8_t {
    Image = 0, // "image"
    Solid = 1, // "solid"
};

enum class WallpaperFitMode : uint8_t {
    Fill = 0,    // "fill"
    Fit = 1,     // "fit"
    Stretch = 2, // "stretch"
    Tile = 3,    // "tile"
    Center = 4,  // "center"
};

[[nodiscard]] constexpr WallpaperMode ParseWallpaperMode(std::string_view str) noexcept {
    auto eq_icase = [](std::string_view a, std::string_view b) constexpr noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            char ca = a[i];
            char cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    if (eq_icase(str, "solid")) {
        return WallpaperMode::Solid;
    }
    return WallpaperMode::Image;
}

[[nodiscard]] constexpr WallpaperFitMode ParseWallpaperFitMode(std::string_view str) noexcept {
    auto eq_icase = [](std::string_view a, std::string_view b) constexpr noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            char ca = a[i];
            char cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    if (eq_icase(str, "fit")) {
        return WallpaperFitMode::Fit;
    }
    if (eq_icase(str, "stretch")) {
        return WallpaperFitMode::Stretch;
    }
    if (eq_icase(str, "tile")) {
        return WallpaperFitMode::Tile;
    }
    if (eq_icase(str, "center")) {
        return WallpaperFitMode::Center;
    }
    return WallpaperFitMode::Fill;
}

[[nodiscard]] constexpr ThemeColorMode ParseThemeColorMode(std::string_view str) noexcept {
    auto eq_icase = [](std::string_view a, std::string_view b) constexpr noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            char ca = a[i];
            char cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    if (eq_icase(str, "dark")) {
        return ThemeColorMode::Dark;
    }
    if (eq_icase(str, "light")) {
        return ThemeColorMode::Light;
    }
    return ThemeColorMode::System;
}

[[nodiscard]] constexpr ShellMaterialStyle ParseShellMaterialStyle(std::string_view str) noexcept {
    auto eq_icase = [](std::string_view a, std::string_view b) constexpr noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            char ca = a[i];
            char cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    if (eq_icase(str, "win11")) {
        return ShellMaterialStyle::Win11;
    }
    return ShellMaterialStyle::Blur;
}

struct ThemeModeConfig {
    std::string color_mode{"system"}; // "system" | "dark" | "light"
    bool use_system_accent{true};
    std::string custom_accent_color_hex{"#0078D4"};
    ColorRgba custom_accent_color{ColorRgba::FromHex("#0078D4")};

    [[nodiscard]] ThemeColorMode GetColorModeEnum() const noexcept {
        return ParseThemeColorMode(color_mode);
    }

    bool operator==(const ThemeModeConfig&) const noexcept = default;
};

struct ThemeWallpaperConfig {
    std::string mode{"image"};    // "image" | "solid"
    std::string fit_mode{"fill"}; // "fill" | "fit" | "stretch" | "tile" | "center"
    std::wstring wallpaper_landscape;
    std::wstring wallpaper_portrait;
    std::vector<std::wstring> wallpaper_portrait_history;
    std::wstring lockscreen_landscape;
    std::wstring lockscreen_portrait;
    std::vector<std::wstring> lockscreen_portrait_history;
    std::string fallback_solid_color_hex{"#1E1E2E"};
    ColorRgba fallback_solid_color{ColorRgba::FromHex("#1E1E2E")};
    bool show_shortcut_arrow{true};

    [[nodiscard]] WallpaperMode GetModeEnum() const noexcept {
        return ParseWallpaperMode(mode);
    }

    [[nodiscard]] WallpaperFitMode GetFitModeEnum() const noexcept {
        return ParseWallpaperFitMode(fit_mode);
    }

    bool operator==(const ThemeWallpaperConfig&) const noexcept = default;
};

struct ThemeMaterialsConfig {
    std::string style{"blur"}; // "blur" | "win11"
    float corner_radius_dip{8.0f};

    [[nodiscard]] ShellMaterialStyle GetStyleEnum() const noexcept {
        return ParseShellMaterialStyle(style);
    }

    bool operator==(const ThemeMaterialsConfig&) const noexcept = default;
};

struct ThemeTypographyConfig {
    std::wstring font_family{L"Segoe UI Variable Text"};
    std::wstring cjk_fallback_font{L"Microsoft YaHei UI"};
    std::wstring icon_font_family{L"Segoe Fluent Icons"};
    float base_font_size_dip{14.0f};

    bool operator==(const ThemeTypographyConfig&) const noexcept = default;
};

struct ThemePalette {
    ColorRgba bg_primary;
    ColorRgba bg_surface;
    ColorRgba bg_elevated;
    ColorRgba text_primary;
    ColorRgba text_secondary;
    ColorRgba border_subtle;
    ColorRgba danger_color;
    ColorRgba warning_color;
    ColorRgba success_color;

    [[nodiscard]] static constexpr ThemePalette DefaultDark() noexcept {
        return ThemePalette{
            ColorRgba::FromHex("#1E1E2233"),
            ColorRgba::FromHex("#2A2A2E66"),
            ColorRgba::FromHex("#2C2C3038"),
            ColorRgba::FromHex("#FFFFFF"),
            ColorRgba::FromHex("#B4B4B4"),
            ColorRgba::FromHex("#FFFFFF1E"),
            ColorRgba::FromHex("#FF4D4F"),
            ColorRgba::FromHex("#FAAD14"),
            ColorRgba::FromHex("#52C41A"),
        };
    }

    [[nodiscard]] static constexpr ThemePalette DefaultLight() noexcept {
        return ThemePalette{
            ColorRgba::FromHex("#F3F3F63B"),
            ColorRgba::FromHex("#FFFFFF80"),
            ColorRgba::FromHex("#F9F9FB40"),
            ColorRgba::FromHex("#1A1A1A"),
            ColorRgba::FromHex("#5C5C5C"),
            ColorRgba::FromHex("#00000018"),
            ColorRgba::FromHex("#D9363E"),
            ColorRgba::FromHex("#D48806"),
            ColorRgba::FromHex("#389E0D"),
        };
    }

    bool operator==(const ThemePalette&) const noexcept = default;
};

struct ThemeConfig {
    ThemeModeConfig mode;
    ThemeWallpaperConfig wallpaper;
    ThemeMaterialsConfig materials;
    ThemeTypographyConfig typography;
    ThemePalette dark_palette{ThemePalette::DefaultDark()};
    ThemePalette light_palette{ThemePalette::DefaultLight()};

    bool operator==(const ThemeConfig&) const noexcept = default;
};

// ============================================================================
// 7.3.3 pinned.toml Strongly-Typed Configuration Model
// ============================================================================

struct PinnedAppItem {
    std::string id;              // 16-char lowercase hex hash ID
    std::wstring name;           // Independent display name
    std::string type{"win32_app"}; // "win32_app" | "uwp_app" | "folder" | "uri"
    std::wstring aumid;          // Optional AppUserModelID for Taskbar window grouping
    std::wstring target;         // Normalized executable path, folder path, shell: or URI
    std::wstring args;           // Launch arguments
    std::wstring working_dir;    // Explicit working directory
    std::wstring icon_cache;     // Relative path e.g. L"cache/icons/{id}.png"
    bool run_as_admin{false};

    bool operator==(const PinnedAppItem&) const noexcept = default;
};

struct QuickAccessItem {
    std::string id;
    std::wstring name;
    std::wstring target_path;
    std::string volume_serial; // Optional 16-char lowercase hex NTFS/ReFS VolumeSerialNumber
    std::string file_id;       // Optional 32-char lowercase hex 128-bit FILE_ID_INFO.FileId

    bool operator==(const QuickAccessItem&) const noexcept = default;
};

struct PinnedConfig {
    std::vector<PinnedAppItem> start_menu_items;
    std::vector<PinnedAppItem> taskbar_items;
    std::vector<QuickAccessItem> quick_access_items;
    bool quick_access_initialized{false};

    bool operator==(const PinnedConfig&) const noexcept = default;
};

// ============================================================================
// 7.3.4 hotkeys.toml Strongly-Typed Configuration Model
// ============================================================================

struct HotkeyOptions {
    bool suppress_lone_win_in_fullscreen_game{true};
    bool passthrough_in_fullscreen_remote_vm{true};
    bool enable_taskbar_num_hotkeys{true};

    bool operator==(const HotkeyOptions&) const noexcept = default;
};

struct HotkeyBindings {
    // Core panels & cohesive plugins
    std::string toggle_start_menu{"Win"};
    std::string toggle_launcher{"Win+S"};
    std::string toggle_clipboard{"Win+V"};
    std::string open_file_manager{"Win+E"};
    std::string toggle_quick_settings{"Win+A"};
    std::string toggle_calendar{"Win+N"};
    std::string open_winx_menu{"Win+X"};

    // System tools bridge
    std::string open_run_dialog{"Win+R"};
    std::string open_system_settings{"Win+I"};
    std::string screen_snip{"Win+Shift+S"};
    std::string screen_snip_alt{"PrintScreen"};

    // Desktop & taskbar window batch arrangement
    std::string show_desktop{"Win+D"};
    std::string minimize_all{"Win+M"};
    std::string restore_all{"Win+Shift+M"};
    std::string minimize_others{"Win+Home"};

    // Virtual workspaces (Task View & multi-workspace switching)
    std::string toggle_task_view{"Win+Tab"};
    std::string workspace_prev{"Win+Ctrl+Left"};
    std::string workspace_next{"Win+Ctrl+Right"};
    std::string workspace_create{"Win+Ctrl+D"};
    std::string workspace_close{"Win+Ctrl+F4"};

    // Keyboard window snap & cross-monitor migration
    std::string snap_left{"Win+Left"};
    std::string snap_right{"Win+Right"};
    std::string snap_up_or_maximize{"Win+Up"};
    std::string snap_down_or_minimize{"Win+Down"};
    std::string move_monitor_left{"Win+Shift+Left"};
    std::string move_monitor_right{"Win+Shift+Right"};

    // Watchdog independent rescue hotkeys
    std::string watchdog_restart_host{"Ctrl+Alt+Shift+R"};
    std::string watchdog_fallback_explorer{"Ctrl+Alt+Shift+E"};

    bool operator==(const HotkeyBindings&) const noexcept = default;
};

struct HotkeysConfig {
    HotkeyOptions options;
    HotkeyBindings bindings;
    std::vector<std::string> fullscreen_whitelist{
        "mstsc.exe",
        "msrdc.exe",
        "vmconnect.exe",
        "vmware-vmx.exe",
        "VirtualBoxVM.exe",
    };
    std::unordered_map<std::string, std::string> raw_bindings;

    bool operator==(const HotkeysConfig&) const noexcept = default;
};

// ============================================================================
// ConfigCenter: Modular TOML Loader, Debounced Hot-Reload & Damage Protection
// ============================================================================

class ConfigCenter {
public:
    using ReloadCallback = std::function<void(ConfigReloadDomain)>;

    ConfigCenter();
    ~ConfigCenter();

    ConfigCenter(const ConfigCenter&) = delete;
    ConfigCenter& operator=(const ConfigCenter&) = delete;

    // Resolves portable vs AppData/LocalAppData paths, deploys default TOML files
    // if missing, loads initial configurations, and starts ReadDirectoryChangesW watcher.
    bool Initialize(
        EventBus* event_bus = nullptr,
        const std::filesystem::path& explicit_config_dir = {},
        bool start_hot_reload_watcher = true);

    void Shutdown() noexcept;

    // Registers an additional callback invoked on the main thread when configs reload.
    void SetReloadCallback(ReloadCallback callback);

    // ------------------------------------------------------------------------
    // Resolved Directory & File Paths (7.3 Path Resolution Rules)
    // ------------------------------------------------------------------------

    [[nodiscard]] bool IsPortableMode() const noexcept { return is_portable_mode_; }
    [[nodiscard]] const std::filesystem::path& GetConfigDir() const noexcept { return config_dir_; }
    [[nodiscard]] const std::filesystem::path& GetStateDir() const noexcept { return state_dir_; }
    [[nodiscard]] const std::filesystem::path& GetCacheDir() const noexcept { return cache_dir_; }
    [[nodiscard]] const std::filesystem::path& GetIconsCacheDir() const noexcept { return icons_cache_dir_; }

    [[nodiscard]] std::filesystem::path GetConfigTomlPath() const;
    [[nodiscard]] std::filesystem::path GetThemeTomlPath() const;
    [[nodiscard]] std::filesystem::path GetPinnedTomlPath() const;
    [[nodiscard]] std::filesystem::path GetHotkeysTomlPath() const;

    // ------------------------------------------------------------------------
    // Thread-Safe Configuration Snapshot Accessors
    // ------------------------------------------------------------------------

    [[nodiscard]] AppConfig GetConfig() const;
    [[nodiscard]] ThemeConfig GetThemeConfig() const;
    [[nodiscard]] PinnedConfig GetPinnedConfig() const;
    [[nodiscard]] HotkeysConfig GetHotkeysConfig() const;

    // ------------------------------------------------------------------------
    // Manual Reload & Atomic Write-Back APIs (with Self-Write Loop Suppression)
    // ------------------------------------------------------------------------

    // Forces immediate reload of specified domains (or all 4 domains).
    ConfigReloadDomain ReloadDomains(
        ConfigReloadDomain domains_to_reload =
            ConfigReloadDomain::Config |
            ConfigReloadDomain::Theme |
            ConfigReloadDomain::Pinned |
            ConfigReloadDomain::Hotkeys,
        bool notify_listeners = true);

    // Updates file_manager.show_file_extensions / show_hidden_files / show_super_hidden_files,
    // atomically persists config.toml, and broadcasts ShellViewOptionsChangedEvent.
    bool UpdateShellViewOptions(
        bool show_file_extensions,
        bool show_hidden_files,
        bool show_super_hidden_files);

    // Updates file_manager.show_item_checkboxes, atomically persists config.toml,
    // and broadcasts ItemCheckboxesChangedEvent without triggering directory re-enumeration.
    bool UpdateShowItemCheckboxes(bool show_item_checkboxes);

    // Updates taskbar.visibility_mode and atomically persists config.toml.
    bool UpdateTaskbarVisibilityMode(events::TaskbarVisibilityMode mode);

    // Updates flyouts.quick_settings_tile_order and atomically persists config.toml.
    bool UpdateQuickSettingsTileOrder(std::vector<std::string> tile_order);

    // Atomically saves an updated AppConfig to config/config.toml.
    bool SaveConfig(const AppConfig& new_config, bool notify_listeners = false);

    // Atomically saves an updated ThemeConfig to config/theme.toml.
    bool SaveThemeConfig(const ThemeConfig& new_theme, bool notify_listeners = true);

    // Atomically saves an updated PinnedConfig to config/pinned.toml.
    bool SavePinnedConfig(const PinnedConfig& new_pinned);

    // Restores config.toml, theme.toml, and hotkeys.toml to built-in/deployed defaults
    // while preserving pinned.toml, then reloads and broadcasts changes.
    bool RestoreDefaultConfigs(bool notify_listeners = true);

private:
    [[nodiscard]] std::string LoadDefaultTemplateContent(
        std::wstring_view file_name,
        std::string_view builtin_template) const;
    void ResolveDirectories(const std::filesystem::path& explicit_config_dir);
    void EnsureDefaultConfigFilesDeployed() const;
    void DeploySingleDefaultFile(
        const std::filesystem::path& target_path,
        std::wstring_view file_name,
        std::string_view builtin_template) const;

    bool ParseConfigTomlFile(
        const std::filesystem::path& path,
        AppConfig& out_config,
        bool report_osd_on_error);
    bool ParseThemeTomlFile(
        const std::filesystem::path& path,
        ThemeConfig& out_theme,
        bool report_osd_on_error);
    bool ParsePinnedTomlFile(
        const std::filesystem::path& path,
        PinnedConfig& out_pinned,
        bool report_osd_on_error);
    bool ParseHotkeysTomlFile(
        const std::filesystem::path& path,
        HotkeysConfig& out_hotkeys,
        bool report_osd_on_error);

    bool ReadTomlFileBounded(
        const std::filesystem::path& path,
        std::wstring_view file_name,
        std::string& out_utf8,
        bool report_osd_on_error);

    void ReportConfigIssueOsd(
        events::MiniOsdKind kind,
        std::wstring_view file_name,
        int64_t line_number,
        std::string_view description);

    void ReportSyntaxErrorOsd(
        std::wstring_view file_name,
        int64_t line_number,
        std::string_view description);

    void StartWatcherThread();
    void StopWatcherThread() noexcept;
    void WatcherThreadLoop();

    [[nodiscard]] static ConfigReloadDomain ClassifyChangedFileName(std::wstring_view filename) noexcept;
    void BeginSelfWrite(ConfigReloadDomain domain) noexcept;
    void EndSelfWrite(ConfigReloadDomain domain) noexcept;
    void MarkSelfWriteTimestamp(ConfigReloadDomain domain) noexcept;
    [[nodiscard]] bool IsWithinSelfWriteSuppressionWindow(ConfigReloadDomain domain) const noexcept;

    [[nodiscard]] static std::string SerializeAppConfigToToml(const AppConfig& cfg);
    [[nodiscard]] static std::string SerializeThemeConfigToToml(const ThemeConfig& theme);
    [[nodiscard]] static std::string SerializePinnedConfigToToml(const PinnedConfig& cfg);

    EventBus* event_bus_{nullptr};
    bool is_portable_mode_{false};
    std::filesystem::path config_dir_;
    std::filesystem::path state_dir_;
    std::filesystem::path cache_dir_;
    std::filesystem::path icons_cache_dir_;

    mutable std::shared_mutex data_mutex_;
    AppConfig app_config_;
    ThemeConfig theme_config_;
    PinnedConfig pinned_config_;
    HotkeysConfig hotkeys_config_;
    ReloadCallback reload_callback_;

    mutable std::mutex self_write_mutex_;
    mutable std::mutex pinned_save_mutex_;
    std::array<uint64_t, 4> last_self_write_tick_ms_{0, 0, 0, 0};
    std::array<uint32_t, 4> in_flight_self_writes_{0, 0, 0, 0};

    std::atomic<bool> watcher_running_{false};
    std::atomic<bool> watcher_stop_requested_{false};
    HANDLE watcher_stop_event_{nullptr};
    std::thread watcher_thread_;
};

} // namespace liteshell::core

namespace liteshell {
using core::AppConfig;
using core::ClipboardPluginConfig;
using core::ConfigCenter;
using core::DesktopConfig;
using core::FileManagerConfig;
using core::FlyoutsConfig;
using core::GeneralConfig;
using core::HotkeyBindings;
using core::HotkeyOptions;
using core::HotkeysConfig;
using core::LauncherCustomRoot;
using core::LauncherDefaultScanSource;
using core::LauncherPluginConfig;
using core::ParseQuickSettingsLayoutStyle;
using core::ParseShellMaterialStyle;
using core::ParseThemeColorMode;
using core::ParseWallpaperFitMode;
using core::ParseWallpaperMode;
using core::PinnedAppItem;
using core::PinnedConfig;
using core::QueryDefaultLauncherScanSources;
using core::QuickSettingsLayoutStyle;
using core::ResolveEffectiveLauncherScanRoots;
using core::AreLauncherScanRootsDefault;
using core::QuickAccessItem;
using core::ScreenCapturePluginConfig;
using core::ShellMaterialStyle;
using core::ShellSurfaceKind;
using core::StartMenuConfig;
using core::StartupConfig;
using core::TaskbarConfig;
using core::ThemeColorMode;
using core::ThemeConfig;
using core::ThemeMaterialsConfig;
using core::ThemeModeConfig;
using core::ThemePalette;
using core::ThemeTypographyConfig;
using core::ThemeWallpaperConfig;
using core::WallpaperFitMode;
using core::WallpaperMode;
} // namespace liteshell
