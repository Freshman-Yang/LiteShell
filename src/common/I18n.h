#pragma once

#include "Hash.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace liteshell {

// ============================================================================
// Supported UI Languages (7.3.1 [general] language = "zh-CN" | "zh-TW" | "en-US")
// ============================================================================

enum class Language : uint8_t {
    ZhCN = 0,
    EnUS = 1,
    ZhTW = 2,
};

namespace detail {

[[nodiscard]] constexpr char ToLowerAsciiChar(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] constexpr wchar_t ToLowerAsciiWide(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
}

[[nodiscard]] constexpr bool ContainsSubtagAsciiIgnoreCase(
    std::string_view code, std::string_view subtag) noexcept {
    if (subtag.empty() || code.size() < subtag.size()) {
        return false;
    }
    for (size_t i = 0; i + subtag.size() <= code.size(); ++i) {
        const bool left_ok = (i == 0 || code[i - 1] == '-' || code[i - 1] == '_');
        const bool right_ok =
            (i + subtag.size() == code.size() ||
             code[i + subtag.size()] == '-' ||
             code[i + subtag.size()] == '_');
        if (!left_ok || !right_ok) {
            continue;
        }
        bool match = true;
        for (size_t j = 0; j < subtag.size(); ++j) {
            if (ToLowerAsciiChar(code[i + j]) != ToLowerAsciiChar(subtag[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool ContainsSubtagWideIgnoreCase(
    std::wstring_view code, std::wstring_view subtag) noexcept {
    if (subtag.empty() || code.size() < subtag.size()) {
        return false;
    }
    for (size_t i = 0; i + subtag.size() <= code.size(); ++i) {
        const bool left_ok = (i == 0 || code[i - 1] == L'-' || code[i - 1] == L'_');
        const bool right_ok =
            (i + subtag.size() == code.size() ||
             code[i + subtag.size()] == L'-' ||
             code[i + subtag.size()] == L'_');
        if (!left_ok || !right_ok) {
            continue;
        }
        bool match = true;
        for (size_t j = 0; j < subtag.size(); ++j) {
            if (ToLowerAsciiWide(code[i + j]) != ToLowerAsciiWide(subtag[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

} // namespace detail

// Rule: Chinese system/tag -> ZhTW (Traditional) or ZhCN (Simplified); all others -> EnUS.
[[nodiscard]] constexpr Language ParseLanguageCode(std::string_view code) noexcept {
    while (!code.empty() && (code.front() == ' ' || code.front() == '\t')) {
        code.remove_prefix(1);
    }
    while (!code.empty() && (code.back() == ' ' || code.back() == '\t')) {
        code.remove_suffix(1);
    }
    if (code.size() >= 2 &&
        detail::ToLowerAsciiChar(code[0]) == 'z' &&
        detail::ToLowerAsciiChar(code[1]) == 'h' &&
        (code.size() == 2 || code[2] == '-' || code[2] == '_')) {
        if (detail::ContainsSubtagAsciiIgnoreCase(code, "tw") ||
            detail::ContainsSubtagAsciiIgnoreCase(code, "hk") ||
            detail::ContainsSubtagAsciiIgnoreCase(code, "mo") ||
            detail::ContainsSubtagAsciiIgnoreCase(code, "hant") ||
            detail::ContainsSubtagAsciiIgnoreCase(code, "cht")) {
            return Language::ZhTW;
        }
        return Language::ZhCN;
    }
    return Language::EnUS;
}

[[nodiscard]] constexpr Language ParseLanguageCode(std::wstring_view code) noexcept {
    while (!code.empty() && (code.front() == L' ' || code.front() == L'\t')) {
        code.remove_prefix(1);
    }
    while (!code.empty() && (code.back() == L' ' || code.back() == L'\t')) {
        code.remove_suffix(1);
    }
    if (code.size() >= 2 &&
        detail::ToLowerAsciiWide(code[0]) == L'z' &&
        detail::ToLowerAsciiWide(code[1]) == L'h' &&
        (code.size() == 2 || code[2] == L'-' || code[2] == L'_')) {
        if (detail::ContainsSubtagWideIgnoreCase(code, L"tw") ||
            detail::ContainsSubtagWideIgnoreCase(code, L"hk") ||
            detail::ContainsSubtagWideIgnoreCase(code, L"mo") ||
            detail::ContainsSubtagWideIgnoreCase(code, L"hant") ||
            detail::ContainsSubtagWideIgnoreCase(code, L"cht")) {
            return Language::ZhTW;
        }
        return Language::ZhCN;
    }
    return Language::EnUS;
}

[[nodiscard]] constexpr std::string_view ToLanguageCode(Language lang) noexcept {
    switch (lang) {
        case Language::EnUS:
            return "en-US";
        case Language::ZhTW:
            return "zh-TW";
        case Language::ZhCN:
        default:
            return "zh-CN";
    }
}

[[nodiscard]] constexpr const wchar_t* ToWideLocaleName(Language lang) noexcept {
    switch (lang) {
        case Language::EnUS:
            return L"en-US";
        case Language::ZhTW:
            return L"zh-TW";
        case Language::ZhCN:
        default:
            return L"zh-CN";
    }
}

// ============================================================================
// Strongly-Typed Compile-Time String IDs & Keyed Lookup Table
// ============================================================================

enum class StringId : uint16_t {
    // Desktop & Virtual Nodes
    DesktopThisPc = 0,
    DesktopRecycleBin,
    DesktopControlPanel,
    DesktopUserFolder,
    DesktopNetwork,
    DesktopViewMenu,
    DesktopSortByMenu,
    DesktopRefresh,
    DesktopDisplaySettings,
    DesktopPersonalize,

    // Taskbar & Start Menu
    TaskbarStartTooltip,
    TaskbarTaskViewTooltip,
    TaskbarShowDesktopTooltip,
    TaskbarTrayOverflowTooltip,
    TaskbarManager,
    TaskbarSettings,
    StartMenuPinnedTitle,
    StartMenuPower,
    StartMenuPowerPendingUpdate,
    StartMenuLock,
    StartMenuSignOut,
    StartMenuDisconnect,
    StartMenuSleep,
    StartMenuHibernate,
    StartMenuShutdown,
    StartMenuUpdateAndShutdown,
    StartMenuRestart,
    StartMenuUpdateAndRestart,

    // Flyouts & Quick Settings
    QuickSettingsWlan,
    QuickSettingsBluetooth,
    QuickSettingsHotspot,
    QuickSettingsAudioOutput,
    QuickSettingsBrightness,
    QuickSettingsVolume,

    // File Manager
    FileMgrQuickAccess,
    FileMgrThisPc,
    FileMgrRecycleBin,
    FileMgrNewTab,
    FileMgrSearchPlaceholder,
    FileMgrColName,
    FileMgrColStatus,
    FileMgrColLocation,
    FileMgrColDateModified,
    FileMgrColDateAdded,
    FileMgrColType,
    FileMgrColSize,
    FileMgrEmptyRecycleBin,
    FileMgrRestoreSelected,

    // Plugins (Launcher & Clipboard)
    LauncherSearchPlaceholder,
    ClipboardTitle,
    ClipboardClearAll,
    ClipboardEmptyHint,

    // System & OSD Notifications
    OsdConfigReloadError,
    NotificationDefaultApp,
    NotificationMutedToastFmt,
    NotificationCenterEmpty,
    NotificationCenterEmptyDnd,
    NotificationCenterClearAll,
    NotificationCenterDndTooltipOn,
    NotificationCenterDndTooltipOff,
    NotificationCenterBlockAppTooltip,
    NotificationCenterJustNow,
    NotificationCenterMinutesAgoFmt,
    NotificationCenterHoursAgoFmt,

    // Run Dialog (Win+R)
    RunDialogTitle,
    RunDialogAdminTitle,
    RunDialogPlaceholder,
    RunDialogAdminHint,
    RunDialogBrowse,
    RunDialogOk,
    RunDialogCancel,
    RunDialogBrowseFilterPrograms,
    RunDialogBrowseFilterAll,
    RunDialogLaunchNotFoundFmt,

    // Virtual Workspaces & Task View
    WorkspaceDefaultNameFmt,
    WorkspaceNewDesktop,
    WorkspaceMoveTo,
    WorkspaceMoveToNew,
    WorkspacePinAllDesktops,
    WorkspaceEmptyHint,
    WorkspaceCloseTooltip,
    WorkspaceElevatedStickyHint,
    WorkspaceRename,
    WorkspaceMoveLeft,
    WorkspaceMoveRight,
    WorkspaceCloseOtherDesktops,
    WorkspaceCloseRightDesktops,
    Count
};

struct LocalizedEntry {
    std::string_view key;
    uint64_t key_hash;
    std::wstring_view zh_cn;
    std::wstring_view en_us;

    [[nodiscard]] constexpr std::wstring_view GetBase(Language lang) const noexcept {
        return (lang == Language::EnUS) ? en_us : zh_cn;
    }
};

namespace detail {

#define LITESHELL_I18N_ENTRY(key_str, zh_str, en_str) \
    LocalizedEntry { key_str, ::liteshell::HashFnv1a64(key_str), zh_str, en_str }

inline constexpr std::array<LocalizedEntry, static_cast<size_t>(StringId::Count)> kStringTable = {{
    // Desktop & Virtual Nodes
    LITESHELL_I18N_ENTRY("desktop.this_pc", L"此电脑", L"This PC"),
    LITESHELL_I18N_ENTRY("desktop.recycle_bin", L"回收站", L"Recycle Bin"),
    LITESHELL_I18N_ENTRY("desktop.control_panel", L"控制面板", L"Control Panel"),
    LITESHELL_I18N_ENTRY("desktop.user_folder", L"用户的文件", L"User's Files"),
    LITESHELL_I18N_ENTRY("desktop.network", L"网络", L"Network"),
    LITESHELL_I18N_ENTRY("desktop.view", L"查看(V)", L"View"),
    LITESHELL_I18N_ENTRY("desktop.sort_by", L"排序方式(O)", L"Sort by"),
    LITESHELL_I18N_ENTRY("desktop.refresh", L"刷新(E)", L"Refresh"),
    LITESHELL_I18N_ENTRY("desktop.display_settings", L"显示设置(D)", L"Display settings"),
    LITESHELL_I18N_ENTRY("desktop.personalize", L"个性化(R)", L"Personalize"),

    // Taskbar & Start Menu
    LITESHELL_I18N_ENTRY("taskbar.start", L"开始", L"Start"),
    LITESHELL_I18N_ENTRY("taskbar.task_view", L"任务视图", L"Task View"),
    LITESHELL_I18N_ENTRY("taskbar.show_desktop", L"显示桌面", L"Show desktop"),
    LITESHELL_I18N_ENTRY("taskbar.tray_overflow", L"显示隐藏的图标", L"Show hidden icons"),
    LITESHELL_I18N_ENTRY("taskbar.task_manager", L"任务管理器", L"Task Manager"),
    LITESHELL_I18N_ENTRY("taskbar.settings", L"任务栏设置", L"Taskbar settings"),
    LITESHELL_I18N_ENTRY("start.pinned", L"已固定", L"Pinned"),
    LITESHELL_I18N_ENTRY("start.power", L"电源", L"Power"),
    LITESHELL_I18N_ENTRY("start.power_pending_update", L"电源 · 有待完成的 Windows 更新", L"Power · Windows updates pending"),
    LITESHELL_I18N_ENTRY("start.lock", L"锁定", L"Lock"),
    LITESHELL_I18N_ENTRY("start.sign_out", L"注销", L"Sign out"),
    LITESHELL_I18N_ENTRY("start.disconnect", L"断开连接", L"Disconnect"),
    LITESHELL_I18N_ENTRY("start.sleep", L"睡眠", L"Sleep"),
    LITESHELL_I18N_ENTRY("start.hibernate", L"休眠", L"Hibernate"),
    LITESHELL_I18N_ENTRY("start.shutdown", L"关机", L"Shut down"),
    LITESHELL_I18N_ENTRY("start.update_and_shutdown", L"更新并关机", L"Update and shut down"),
    LITESHELL_I18N_ENTRY("start.restart", L"重启", L"Restart"),
    LITESHELL_I18N_ENTRY("start.update_and_restart", L"更新并重启", L"Update and restart"),

    // Flyouts & Quick Settings
    LITESHELL_I18N_ENTRY("flyouts.wlan", L"WLAN", L"Wi-Fi"),
    LITESHELL_I18N_ENTRY("flyouts.bluetooth", L"蓝牙", L"Bluetooth"),
    LITESHELL_I18N_ENTRY("flyouts.hotspot", L"移动热点", L"Mobile hotspot"),
    LITESHELL_I18N_ENTRY("flyouts.audio_output", L"选择音频输出", L"Select a sound output"),
    LITESHELL_I18N_ENTRY("flyouts.brightness", L"亮度", L"Brightness"),
    LITESHELL_I18N_ENTRY("flyouts.volume", L"音量", L"Volume"),

    // File Manager
    LITESHELL_I18N_ENTRY("filemgr.quick_access", L"快速访问", L"Quick access"),
    LITESHELL_I18N_ENTRY("filemgr.this_pc", L"此电脑", L"This PC"),
    LITESHELL_I18N_ENTRY("filemgr.recycle_bin", L"回收站", L"Recycle Bin"),
    LITESHELL_I18N_ENTRY("filemgr.new_tab", L"新建标签页", L"New tab"),
    LITESHELL_I18N_ENTRY("filemgr.search_placeholder", L"搜索", L"Search"),
    LITESHELL_I18N_ENTRY("filemgr.col_name", L"名称", L"Name"),
    LITESHELL_I18N_ENTRY("filemgr.col_status", L"状态", L"Status"),
    LITESHELL_I18N_ENTRY("filemgr.col_location", L"所在文件夹", L"Folder"),
    LITESHELL_I18N_ENTRY("filemgr.col_date_modified", L"修改日期", L"Date modified"),
    LITESHELL_I18N_ENTRY("filemgr.col_date_added", L"添加日期", L"Date added"),
    LITESHELL_I18N_ENTRY("filemgr.col_type", L"类型", L"Type"),
    LITESHELL_I18N_ENTRY("filemgr.col_size", L"大小", L"Size"),
    LITESHELL_I18N_ENTRY("filemgr.empty_recycle_bin", L"清空回收站", L"Empty Recycle Bin"),
    LITESHELL_I18N_ENTRY("filemgr.restore_selected", L"还原选定项", L"Restore the selected items"),

    // Plugins (Launcher & Clipboard)
    LITESHELL_I18N_ENTRY("launcher.search_placeholder", L"输入应用、设置或命令...", L"Type app, setting, or command..."),
    LITESHELL_I18N_ENTRY("clipboard.title", L"剪贴板", L"Clipboard"),
    LITESHELL_I18N_ENTRY("clipboard.clear_all", L"全部清除", L"Clear all"),
    LITESHELL_I18N_ENTRY("clipboard.empty_hint", L"剪贴板为空", L"Your clipboard is empty"),

    // System & OSD Notifications
    LITESHELL_I18N_ENTRY("osd.config_reload_error", L"配置文件语法错误，已保留原配置", L"Configuration syntax error; previous settings kept"),
    LITESHELL_I18N_ENTRY("notif.default_app", L"系统通知", L"Notification"),
    LITESHELL_I18N_ENTRY("notif.muted_toast_fmt", L"已屏蔽“{}”的通知", L"Blocked notifications from '{}'"),
    LITESHELL_I18N_ENTRY("notif.center_empty", L"暂无新通知", L"No new notifications"),
    LITESHELL_I18N_ENTRY("notif.center_empty_dnd", L"勿扰模式已开启", L"Do not disturb is on"),
    LITESHELL_I18N_ENTRY("notif.center_clear_all", L"全部清除", L"Clear all"),
    LITESHELL_I18N_ENTRY("notif.center_dnd_on", L"关闭勿扰模式", L"Turn off Do not disturb"),
    LITESHELL_I18N_ENTRY("notif.center_dnd_off", L"开启勿扰模式", L"Turn on Do not disturb"),
    LITESHELL_I18N_ENTRY("notif.center_block_app", L"屏蔽此应用通知", L"Block notifications from this app"),
    LITESHELL_I18N_ENTRY("notif.just_now", L"刚刚", L"Just now"),
    LITESHELL_I18N_ENTRY("notif.minutes_ago_fmt", L"{}分钟前", L"{}m ago"),
    LITESHELL_I18N_ENTRY("notif.hours_ago_fmt", L"{}小时前", L"{}h ago"),

    // Run Dialog (Win+R)
    LITESHELL_I18N_ENTRY("run.title", L"运行", L"Run"),
    LITESHELL_I18N_ENTRY("run.title_admin", L"运行 (管理员)", L"Run (Administrator)"),
    LITESHELL_I18N_ENTRY("run.placeholder", L"输入程序、文件夹、文档或命令...", L"Type a program, folder, document, or command..."),
    LITESHELL_I18N_ENTRY("run.admin_hint", L"Ctrl+Shift+Enter 以管理员运行", L"Ctrl+Shift+Enter to run as admin"),
    LITESHELL_I18N_ENTRY("run.browse", L"浏览...", L"Browse..."),
    LITESHELL_I18N_ENTRY("run.ok", L"确定", L"OK"),
    LITESHELL_I18N_ENTRY("run.cancel", L"取消", L"Cancel"),
    LITESHELL_I18N_ENTRY("run.browse_programs", L"程序", L"Programs"),
    LITESHELL_I18N_ENTRY("run.browse_all", L"所有文件", L"All Files"),
    LITESHELL_I18N_ENTRY("run.err_not_found", L"找不到“{}”，请检查名称后重试", L"Cannot find '{}'. Check the name and try again"),

    // Virtual Workspaces & Task View
    LITESHELL_I18N_ENTRY("ws.default_name_fmt", L"桌面 {}", L"Desktop {}"),
    LITESHELL_I18N_ENTRY("ws.new_desktop", L"新建桌面", L"New desktop"),
    LITESHELL_I18N_ENTRY("ws.move_to", L"移至工作区", L"Move to"),
    LITESHELL_I18N_ENTRY("ws.move_to_new", L"新建桌面并移入", L"New desktop"),
    LITESHELL_I18N_ENTRY("ws.pin_all_desktops", L"在所有桌面显示", L"Show on all desktops"),
    LITESHELL_I18N_ENTRY("ws.empty_hint", L"当前桌面暂无打开的窗口", L"No open windows on this desktop"),
    LITESHELL_I18N_ENTRY("ws.close_tooltip", L"关闭此桌面", L"Close desktop"),
    LITESHELL_I18N_ENTRY("ws.elevated_sticky", L"管理员窗口自动跨桌面显示", L"Elevated window stays on all desktops"),
    LITESHELL_I18N_ENTRY("ws.rename", L"重命名", L"Rename"),
    LITESHELL_I18N_ENTRY("ws.move_left", L"向左移动", L"Move left"),
    LITESHELL_I18N_ENTRY("ws.move_right", L"向右移动", L"Move right"),
    LITESHELL_I18N_ENTRY("ws.close_others", L"关闭其他桌面", L"Close other desktops"),
    LITESHELL_I18N_ENTRY("ws.close_right", L"关闭右侧桌面", L"Close desktops to the right"),
}};

static_assert(kStringTable[static_cast<size_t>(StringId::RunDialogTitle)].key == "run.title");
static_assert(kStringTable[static_cast<size_t>(StringId::RunDialogLaunchNotFoundFmt)].key == "run.err_not_found");
static_assert(kStringTable[static_cast<size_t>(StringId::WorkspaceDefaultNameFmt)].key == "ws.default_name_fmt");
static_assert(kStringTable[static_cast<size_t>(StringId::WorkspaceMoveRight)].key == "ws.move_right");
static_assert(kStringTable[static_cast<size_t>(StringId::WorkspaceCloseOtherDesktops)].key == "ws.close_others");
static_assert(kStringTable[static_cast<size_t>(StringId::WorkspaceCloseRightDesktops)].key == "ws.close_right");

#undef LITESHELL_I18N_ENTRY

[[nodiscard]] inline Language DetectWindowsSystemUiLanguage() noexcept {
    ULONG num_langs = 0;
    ULONG cch_buf = 0;
    if (::GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &num_langs, nullptr, &cch_buf) != FALSE &&
        cch_buf > 0 && cch_buf <= 512) {
        wchar_t stack_buf[512]{};
        if (::GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &num_langs, stack_buf, &cch_buf) != FALSE &&
            num_langs > 0 && stack_buf[0] != L'\0') {
            return ParseLanguageCode(std::wstring_view(stack_buf));
        }
    }

    const LANGID lang_id = ::GetUserDefaultUILanguage();
    if (PRIMARYLANGID(lang_id) != LANG_CHINESE) {
        return Language::EnUS;
    }
    const USHORT sub_lang = SUBLANGID(lang_id);
    if (sub_lang == SUBLANG_CHINESE_TRADITIONAL ||
        sub_lang == SUBLANG_CHINESE_HONGKONG ||
        sub_lang == SUBLANG_CHINESE_MACAU) {
        return Language::ZhTW;
    }
    return Language::ZhCN;
}

inline std::atomic<Language> g_active_language{DetectWindowsSystemUiLanguage()};

[[nodiscard]] inline std::wstring ConvertSimplifiedToTraditionalUi(std::wstring_view src) {
    if (src.empty()) {
        return {};
    }

    bool has_non_ascii = false;
    for (wchar_t ch : src) {
        if (ch >= 0x80) {
            has_non_ascii = true;
            break;
        }
    }
    if (!has_non_ascii) {
        return std::wstring(src);
    }

    std::wstring out;
    const int src_len = static_cast<int>(src.size());
    const int needed = ::LCMapStringEx(
        L"zh-TW",
        LCMAP_TRADITIONAL_CHINESE,
        src.data(),
        src_len,
        nullptr,
        0,
        nullptr,
        nullptr,
        0);
    if (needed > 0) {
        out.resize(static_cast<size_t>(needed));
        const int written = ::LCMapStringEx(
            L"zh-TW",
            LCMAP_TRADITIONAL_CHINESE,
            src.data(),
            src_len,
            out.data(),
            needed,
            nullptr,
            nullptr,
            0);
        if (written > 0) {
            out.resize(static_cast<size_t>(written));
        } else {
            out.assign(src);
        }
    } else {
        out.assign(src);
    }

    struct TermPair {
        std::wstring_view from;
        std::wstring_view to;
    };
    static constexpr TermPair kShellTerms[] = {
        {L"文件資源管理器", L"檔案總管"},
        {L"任務管理器", L"工作管理員"},
        {L"設備管理器", L"裝置管理員"},
        {L"設備和打印機", L"裝置和印表機"},
        {L"控制面板", L"控制台"},
        {L"此電腦", L"本機"},
        {L"回收站", L"資源回收筒"},
        {L"剪切板", L"剪貼簿"},
        {L"剪貼板", L"剪貼簿"},
        {L"任務欄", L"工作列"},
        {L"開始菜單", L"開始功能表"},
        {L"右鍵菜單", L"右鍵選單"},
        {L"設置", L"設定"},
        {L"默認", L"預設"},
        {L"網絡", L"網路"},
        {L"屏幕", L"螢幕"},
        {L"文件夾", L"資料夾"},
        {L"快捷方式", L"捷徑"},
    };

    for (const auto& [from, to] : kShellTerms) {
        size_t pos = out.find(from);
        while (pos != std::wstring::npos) {
            out.replace(pos, from.size(), to);
            pos = out.find(from, pos + to.size());
        }
    }

    return out;
}

struct ZhTwInternPool {
    static constexpr size_t kMaxInternedEntries = 2048;

    std::shared_mutex mutex;
    std::deque<std::pair<std::wstring, std::wstring>> storage;
    std::unordered_map<std::wstring_view, const std::wstring*> lookup;

    [[nodiscard]] const std::wstring& InternOrScratch(std::wstring_view zh_cn) {
        {
            std::shared_lock read_lock(mutex);
            const auto it = lookup.find(zh_cn);
            if (it != lookup.end()) {
                return *(it->second);
            }
        }

        std::wstring converted = ConvertSimplifiedToTraditionalUi(zh_cn);

        {
            std::unique_lock write_lock(mutex);
            const auto it = lookup.find(zh_cn);
            if (it != lookup.end()) {
                return *(it->second);
            }
            if (storage.size() < kMaxInternedEntries) {
                auto& slot = storage.emplace_back(std::wstring(zh_cn), std::move(converted));
                lookup.emplace(std::wstring_view(slot.first), &slot.second);
                return slot.second;
            }
        }

        thread_local std::array<std::wstring, 16> tls_ring{};
        thread_local size_t tls_idx = 0;
        std::wstring& slot = tls_ring[tls_idx++ & 15u];
        slot = std::move(converted);
        return slot;
    }
};

[[nodiscard]] inline ZhTwInternPool& GetZhTwInternPool() {
    static ZhTwInternPool s_pool;
    return s_pool;
}

} // namespace detail

class I18n {
public:
    [[nodiscard]] static Language DetectSystemLanguage() noexcept {
        return detail::DetectWindowsSystemUiLanguage();
    }

    static void SetLanguage(Language lang) noexcept {
        detail::g_active_language.store(lang, std::memory_order_relaxed);
    }

    static void SetLanguageByCode(std::string_view code) noexcept {
        SetLanguage(ParseLanguageCode(code));
    }

    static void SetLanguageByCode(std::wstring_view code) noexcept {
        SetLanguage(ParseLanguageCode(code));
    }

    [[nodiscard]] static Language GetLanguage() noexcept {
        return detail::g_active_language.load(std::memory_order_relaxed);
    }

    [[nodiscard]] static bool IsEnglish() noexcept {
        return GetLanguage() == Language::EnUS;
    }

    [[nodiscard]] static std::wstring_view InternTraditionalUi(std::wstring_view zh_cn) noexcept {
        if (zh_cn.empty()) {
            return L"";
        }
        try {
            return detail::GetZhTwInternPool().InternOrScratch(zh_cn);
        } catch (...) {
            return zh_cn;
        }
    }

    [[nodiscard]] static const wchar_t* InternTraditionalUiC(const wchar_t* zh_cn) noexcept {
        if (zh_cn == nullptr || *zh_cn == L'\0') {
            return L"";
        }
        try {
            return detail::GetZhTwInternPool().InternOrScratch(zh_cn).c_str();
        } catch (...) {
            return zh_cn;
        }
    }

    [[nodiscard]] static std::wstring ToTraditionalUiString(std::wstring text) {
        if (text.empty()) {
            return text;
        }
        return detail::ConvertSimplifiedToTraditionalUi(text);
    }

    // O(1) indexed lookup by StringId (with transparent ZhTW conversion).
    [[nodiscard]] static std::wstring_view Get(StringId id, Language lang) noexcept {
        const auto index = static_cast<size_t>(id);
        if (index >= detail::kStringTable.size()) {
            return L"";
        }
        if (lang == Language::EnUS) {
            return detail::kStringTable[index].en_us;
        }
        if (lang == Language::ZhTW) {
            return InternTraditionalUi(detail::kStringTable[index].zh_cn);
        }
        return detail::kStringTable[index].zh_cn;
    }

    [[nodiscard]] static std::wstring_view Get(StringId id) noexcept {
        return Get(id, GetLanguage());
    }

    // Lookup by dot-separated string key (e.g. "desktop.this_pc").
    [[nodiscard]] static std::wstring_view GetByKey(
        std::string_view key, Language lang, std::wstring_view fallback = L"") noexcept {
        const uint64_t target_hash = HashFnv1a64(key);
        for (const auto& entry : detail::kStringTable) {
            if (entry.key_hash == target_hash && entry.key == key) {
                if (lang == Language::EnUS) {
                    return entry.en_us;
                }
                if (lang == Language::ZhTW) {
                    return InternTraditionalUi(entry.zh_cn);
                }
                return entry.zh_cn;
            }
        }
        return (lang == Language::ZhTW) ? InternTraditionalUi(fallback) : fallback;
    }

    [[nodiscard]] static std::wstring_view Tr(
        std::string_view key, std::wstring_view fallback = L"") noexcept {
        return GetByKey(key, GetLanguage(), fallback);
    }
};

[[nodiscard]] inline std::wstring_view Tr(StringId id) noexcept {
    return I18n::Get(id);
}

[[nodiscard]] inline std::wstring_view Tr(
    std::string_view key, std::wstring_view fallback = L"") noexcept {
    return I18n::Tr(key, fallback);
}

// Wraps a static Simplified Chinese UI literal: zero-cost passthrough on ZhCN, interned Traditional on ZhTW.
[[nodiscard]] inline std::wstring_view ZhUi(std::wstring_view zh_cn) noexcept {
    return (I18n::GetLanguage() == Language::ZhTW) ? I18n::InternTraditionalUi(zh_cn) : zh_cn;
}

[[nodiscard]] inline const wchar_t* ZhUiC(const wchar_t* zh_cn) noexcept {
    if (zh_cn == nullptr) {
        return L"";
    }
    return (I18n::GetLanguage() == Language::ZhTW) ? I18n::InternTraditionalUiC(zh_cn) : zh_cn;
}

// Wraps a dynamically formatted Chinese std::wstring (e.g. std::format result): zero-copy move on ZhCN, converted on ZhTW.
[[nodiscard]] inline std::wstring ZhUiStr(std::wstring text) {
    if (I18n::GetLanguage() == Language::ZhTW) {
        return I18n::ToTraditionalUiString(std::move(text));
    }
    return text;
}

// Tri-lingual UI selector for (Simplified Chinese, English) pairs -> automatically serves ZhCN / ZhTW / EnUS.
[[nodiscard]] inline std::wstring_view TrZhEn(
    std::wstring_view zh_cn, std::wstring_view en_us) noexcept {
    const Language lang = I18n::GetLanguage();
    if (lang == Language::EnUS) {
        return en_us;
    }
    return (lang == Language::ZhTW) ? I18n::InternTraditionalUi(zh_cn) : zh_cn;
}

[[nodiscard]] inline const wchar_t* TrZhEnC(
    const wchar_t* zh_cn, const wchar_t* en_us) noexcept {
    const Language lang = I18n::GetLanguage();
    if (lang == Language::EnUS) {
        return en_us != nullptr ? en_us : L"";
    }
    return (lang == Language::ZhTW) ? I18n::InternTraditionalUiC(zh_cn) : (zh_cn != nullptr ? zh_cn : L"");
}

} // namespace liteshell
