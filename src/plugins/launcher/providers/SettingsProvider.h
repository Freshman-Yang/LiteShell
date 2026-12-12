#pragma once

#include "common/I18n.h"
#include "core/render/BrushAndFontCache.h"
#include "core/text/PinyinMatcher.h"
#include "os/services/DefenderSecurityService.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace liteshell::plugins::launcher {

enum class AppItemType : uint8_t {
    Win32 = 0,
    UWP = 1,
    Settings = 2,
    Command = 3,
    Calculator = 4,
};

struct SearchItem {
    std::wstring name;
    std::wstring pinyin;          // CamelCase full pinyin & alphanumeric sequence (e.g. "WeiXin", "KongZhiMianBan")
    std::wstring action_path;     // Win32: .lnk/.exe path, UWP: AUMID, Settings: exe [+ args], Command: internal://...
    std::wstring target_exe_path; // Win32: resolved target .exe, Settings: executable/URI
    std::wstring extra_keywords;  // Dynamically extracted English/CamelCase token (e.g. WeChat, WindowsTerminal)

    // Zero-allocation static constant pointers (Settings, built-in Commands, UWP built-in alias table)
    const wchar_t* alt_name = nullptr;
    const wchar_t* action_args = nullptr;
    const wchar_t* keywords = nullptr;
    const wchar_t* icon_path = nullptr;
    int icon_id = 0;

    AppItemType type = AppItemType::Win32;
    uint8_t source_tag = 0; // 0 = scanned catalog item, 1 = pinned-only supplement, 2 = start-menu-only scanned item (deduped against Settings in Launcher)
    int8_t score_bias = 0;  // Optional static ranking bias (e.g. built-in command priority/safety ordering)
};

using AppItem = SearchItem;

class SettingsProvider {
public:
    static void AppendSettings(std::vector<SearchItem>& out_items) {
#include "providers/GeneratedSettings.inc"

        struct CachedSystemDirs {
            std::wstring sys_dir;
            std::wstring win_dir;
            std::wstring wow64_dir;
        };

        static const CachedSystemDirs s_dirs = []() {
            CachedSystemDirs dirs;
            WCHAR buf[MAX_PATH]{};
            UINT len = ::GetSystemDirectoryW(buf, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                dirs.sys_dir.assign(buf, len);
            }
            len = ::GetWindowsDirectoryW(buf, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                dirs.win_dir.assign(buf, len);
            }
            len = ::GetSystemWow64DirectoryW(buf, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                dirs.wow64_dir.assign(buf, len);
            }
            return dirs;
        }();

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        constexpr size_t kMapSize = sizeof(g_settings_maps) / sizeof(g_settings_maps[0]);
        out_items.reserve(out_items.size() + kMapSize);

        for (size_t i = 0; i < kMapSize; ++i) {
            const auto& m = g_settings_maps[i];
            if (!m.Executable || m.Executable[0] == L'\0') {
                continue;
            }

            const std::wstring_view raw_exe_view(m.Executable);
            const std::wstring_view args_view =
                (m.Arguments != nullptr) ? std::wstring_view(m.Arguments) : std::wstring_view{};

            if (EqualsIgnoreCase(raw_exe_view, L"internal://settings/security") &&
                !os::IsDefenderAvailable()) {
                continue;
            }

            std::wstring resolved_wow64_exe;
            std::wstring_view effective_exe_view = raw_exe_view;

            std::wstring_view wow64_rel;
            if (StartsWithIgnoreCase(raw_exe_view, L"SysWOW64\\") ||
                StartsWithIgnoreCase(raw_exe_view, L"SysWOW64/")) {
                wow64_rel = raw_exe_view.substr(9);
            } else if (StartsWithIgnoreCase(raw_exe_view, L"..\\SysWOW64\\") ||
                       StartsWithIgnoreCase(raw_exe_view, L"../SysWOW64/")) {
                wow64_rel = raw_exe_view.substr(12);
            }

            if (!wow64_rel.empty()) {
                if (s_dirs.wow64_dir.empty()) {
                    continue;
                }
                resolved_wow64_exe.reserve(s_dirs.wow64_dir.size() + 1 + wow64_rel.size());
                resolved_wow64_exe.append(s_dirs.wow64_dir).push_back(L'\\');
                resolved_wow64_exe.append(wow64_rel);
                if (!FileExists(resolved_wow64_exe.c_str())) {
                    continue;
                }
                effective_exe_view = resolved_wow64_exe;
            } else if (raw_exe_view.find_first_of(L":\\/") == std::wstring_view::npos) {
                if (!ExistsInSystemDirs(raw_exe_view, s_dirs.sys_dir, s_dirs.win_dir, L".exe")) {
                    continue;
                }
                if (!args_view.empty() &&
                    !CheckLauncherModuleArgs(
                        raw_exe_view, args_view, s_dirs.sys_dir, s_dirs.win_dir)) {
                    continue;
                }
            }

            SearchItem item;
            if (is_en) {
                item.name = (m.NameEn && m.NameEn[0] != L'\0') ? m.NameEn : m.NameZh;
            } else {
                const wchar_t* base_zh = (m.NameZh && m.NameZh[0] != L'\0') ? m.NameZh : m.NameEn;
                item.name = (base_zh != nullptr) ? std::wstring(ZhUi(base_zh)) : std::wstring{};
            }
            item.alt_name = is_en
                ? ((m.NameZh && m.NameZh[0] != L'\0') ? m.NameZh : nullptr)
                : ((m.NameEn && m.NameEn[0] != L'\0') ? m.NameEn : nullptr);

            if (m.Pinyin && m.Pinyin[0] != L'\0') {
                item.pinyin = m.Pinyin;
            } else {
                item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
            }
            item.keywords = (m.SearchTerms && m.SearchTerms[0] != L'\0') ? m.SearchTerms : nullptr;
            item.type = AppItemType::Settings;

            if (args_view.empty()) {
                item.action_path.assign(effective_exe_view);
            } else {
                item.action_path.reserve(effective_exe_view.size() + 1 + args_view.size());
                item.action_path.append(effective_exe_view).append(L" ").append(args_view);
            }

            item.target_exe_path.assign(effective_exe_view);
            item.action_args = m.Arguments;
            item.icon_path = m.IconPath;
            item.icon_id = m.IconId;

            out_items.push_back(std::move(item));
        }
    }

private:
    [[nodiscard]] static bool StartsWithIgnoreCase(
        std::wstring_view sv, std::wstring_view prefix) noexcept {
        if (sv.size() < prefix.size()) {
            return false;
        }
        return ::FindStringOrdinal(
                   FIND_FROMSTART,
                   sv.data(),
                   static_cast<int>(prefix.size()),
                   prefix.data(),
                   static_cast<int>(prefix.size()),
                   TRUE) == 0;
    }

    [[nodiscard]] static bool EqualsIgnoreCase(
        std::wstring_view a, std::wstring_view b) noexcept {
        return a.size() == b.size() && StartsWithIgnoreCase(a, b);
    }

    [[nodiscard]] static bool FileExists(const wchar_t* path) noexcept {
        if (!path || path[0] == L'\0') {
            return false;
        }
        const DWORD attr = ::GetFileAttributesW(path);
        return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
    }

    [[nodiscard]] static bool ExistsInSystemDirs(
        std::wstring_view rel,
        const std::wstring& sys_dir,
        const std::wstring& win_dir,
        const wchar_t* default_ext) {
        if (rel.empty()) {
            return false;
        }
        if (rel.size() >= 2 && rel[1] == L':') {
            const std::wstring full(rel);
            return FileExists(full.c_str());
        }

        const size_t last_sep = rel.find_last_of(L"\\/");
        const std::wstring_view fname =
            (last_sep == std::wstring_view::npos) ? rel : rel.substr(last_sep + 1);
        const bool has_ext = (fname.find(L'.') != std::wstring_view::npos);

        std::wstring candidate;
        const auto check_dir = [&](const std::wstring& dir) -> bool {
            if (dir.empty()) {
                return false;
            }
            candidate.assign(dir);
            candidate.push_back(L'\\');
            candidate.append(rel);
            if (FileExists(candidate.c_str())) {
                return true;
            }
            if (!has_ext && default_ext != nullptr && default_ext[0] != L'\0') {
                candidate.append(default_ext);
                if (FileExists(candidate.c_str())) {
                    return true;
                }
            }
            return false;
        };

        return check_dir(sys_dir) || check_dir(win_dir);
    }

    [[nodiscard]] static std::wstring ToLowerWide(std::wstring_view sv) {
        std::wstring out;
        out.reserve(sv.size());
        for (wchar_t ch : sv) {
            out.push_back(static_cast<wchar_t>(::towlower(ch)));
        }
        return out;
    }

    [[nodiscard]] static bool IsWindowsHomeEdition() noexcept {
        static const bool s_is_home = []() noexcept -> bool {
            HKEY hkey = nullptr;
            if (::RegOpenKeyExW(
                    HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                    0,
                    KEY_QUERY_VALUE,
                    &hkey) != ERROR_SUCCESS) {
                return false;
            }
            wchar_t buf[128]{};
            DWORD cb = sizeof(buf);
            DWORD type = 0;
            const LONG rc = ::RegQueryValueExW(
                hkey, L"EditionID", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb);
            ::RegCloseKey(hkey);
            if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
                return false;
            }
            buf[std::size(buf) - 1] = L'\0';
            return StartsWithIgnoreCase(std::wstring_view(buf), L"Core");
        }();
        return s_is_home;
    }

    [[nodiscard]] static bool IsControlPanelCanonicalRegistered(std::wstring_view canonical_name) {
        if (canonical_name.empty()) {
            return true;
        }
        // Intercepted directly by LauncherFlyoutWindow into LiteShell FileManager.
        if (EqualsIgnoreCase(canonical_name, L"Microsoft.AdministrativeTools") ||
            EqualsIgnoreCase(canonical_name, L"Microsoft.Fonts")) {
            return true;
        }
        // BitLocker Control Panel silently exits with no UI on Windows Home/Core editions.
        if (EqualsIgnoreCase(canonical_name, L"Microsoft.BitLockerDriveEncryption") &&
            IsWindowsHomeEdition()) {
            return false;
        }

        static const std::unordered_set<std::wstring> s_registered = []() {
            std::unordered_set<std::wstring> names;
            HKEY ns_key = nullptr;
            if (::RegOpenKeyExW(
                    HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ControlPanel\\NameSpace",
                    0,
                    KEY_ENUMERATE_SUB_KEYS,
                    &ns_key) != ERROR_SUCCESS) {
                return names;
            }
            for (DWORD idx = 0;; ++idx) {
                wchar_t subkey_name[128]{};
                DWORD subkey_len = static_cast<DWORD>(std::size(subkey_name));
                const LONG enum_rc = ::RegEnumKeyExW(
                    ns_key, idx, subkey_name, &subkey_len, nullptr, nullptr, nullptr, nullptr);
                if (enum_rc != ERROR_SUCCESS) {
                    break;
                }
                if (subkey_len == 0 || subkey_name[0] != L'{') {
                    continue;
                }
                std::wstring clsid_path;
                clsid_path.reserve(6 + subkey_len);
                clsid_path.append(L"CLSID\\").append(subkey_name, subkey_len);
                HKEY clsid_key = nullptr;
                if (::RegOpenKeyExW(
                        HKEY_CLASSES_ROOT,
                        clsid_path.c_str(),
                        0,
                        KEY_QUERY_VALUE,
                        &clsid_key) != ERROR_SUCCESS) {
                    continue;
                }
                wchar_t app_name[256]{};
                DWORD cb = sizeof(app_name);
                DWORD type = 0;
                if (::RegQueryValueExW(
                        clsid_key,
                        L"System.ApplicationName",
                        nullptr,
                        &type,
                        reinterpret_cast<LPBYTE>(app_name),
                        &cb) == ERROR_SUCCESS &&
                    (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof(wchar_t)) {
                    app_name[std::size(app_name) - 1] = L'\0';
                    std::wstring lowered = ToLowerWide(app_name);
                    if (!lowered.empty()) {
                        names.insert(std::move(lowered));
                    }
                }
                ::RegCloseKey(clsid_key);
            }
            ::RegCloseKey(ns_key);
            return names;
        }();

        if (s_registered.empty()) {
            return true;
        }
        return s_registered.find(ToLowerWide(canonical_name)) != s_registered.end();
    }

    [[nodiscard]] static bool CheckLauncherModuleArgs(
        std::wstring_view exe_view,
        std::wstring_view args_view,
        const std::wstring& sys_dir,
        const std::wstring& win_dir) {
        while (!args_view.empty() && args_view.front() == L' ') {
            args_view.remove_prefix(1);
        }
        if (args_view.empty()) {
            return true;
        }

        if (EqualsIgnoreCase(exe_view, L"explorer.exe") || EqualsIgnoreCase(exe_view, L"explorer")) {
            if (EqualsIgnoreCase(args_view, L"shell:::{D9EF8727-CAC2-4e60-809E-86F80A666C91}")) {
                return !IsWindowsHomeEdition() &&
                       ExistsInSystemDirs(L"fvecpl.dll", sys_dir, win_dir, nullptr);
            }
            return true;
        }

        if (EqualsIgnoreCase(exe_view, L"control.exe") || EqualsIgnoreCase(exe_view, L"control")) {
            constexpr std::wstring_view kNamePrefix = L"/name";
            if (StartsWithIgnoreCase(args_view, kNamePrefix) &&
                args_view.size() > kNamePrefix.size() &&
                args_view[kNamePrefix.size()] == L' ') {
                std::wstring_view rest = args_view.substr(kNamePrefix.size() + 1);
                while (!rest.empty() && rest.front() == L' ') {
                    rest.remove_prefix(1);
                }
                std::wstring_view canonical;
                if (!rest.empty() && rest.front() == L'"') {
                    rest.remove_prefix(1);
                    const size_t end_q = rest.find(L'"');
                    canonical = (end_q == std::wstring_view::npos) ? rest : rest.substr(0, end_q);
                } else {
                    const size_t end_sp = rest.find(L' ');
                    canonical =
                        (end_sp == std::wstring_view::npos) ? rest : rest.substr(0, end_sp);
                }
                return canonical.empty() || IsControlPanelCanonicalRegistered(canonical);
            }
            if (args_view.front() != L'/') {
                std::wstring_view cpl_token;
                if (args_view.front() == L'"') {
                    args_view.remove_prefix(1);
                    const size_t end_q = args_view.find(L'"');
                    cpl_token =
                        (end_q == std::wstring_view::npos) ? args_view : args_view.substr(0, end_q);
                } else {
                    const size_t end_delim = args_view.find_first_of(L", ");
                    cpl_token = (end_delim == std::wstring_view::npos)
                        ? args_view
                        : args_view.substr(0, end_delim);
                }
                return cpl_token.empty() ||
                       ExistsInSystemDirs(cpl_token, sys_dir, win_dir, L".cpl");
            }
            return true;
        }

        if (EqualsIgnoreCase(exe_view, L"mmc.exe") || EqualsIgnoreCase(exe_view, L"mmc")) {
            if (args_view.front() == L'/') {
                return true;
            }
            std::wstring_view token;
            if (args_view.front() == L'"') {
                args_view.remove_prefix(1);
                const size_t end_q = args_view.find(L'"');
                token = (end_q == std::wstring_view::npos) ? args_view : args_view.substr(0, end_q);
            } else {
                const size_t end_sp = args_view.find(L' ');
                token = (end_sp == std::wstring_view::npos) ? args_view : args_view.substr(0, end_sp);
            }
            return token.empty() || ExistsInSystemDirs(token, sys_dir, win_dir, L".msc");
        }

        if (EqualsIgnoreCase(exe_view, L"rundll32.exe") || EqualsIgnoreCase(exe_view, L"rundll32")) {
            constexpr std::wstring_view kControlPrefix = L"shell32.dll,Control_RunDLL";
            if (StartsWithIgnoreCase(args_view, kControlPrefix) &&
                args_view.size() > kControlPrefix.size() &&
                args_view[kControlPrefix.size()] == L' ') {
                std::wstring_view rest = args_view.substr(kControlPrefix.size() + 1);
                while (!rest.empty() && rest.front() == L' ') {
                    rest.remove_prefix(1);
                }
                if (rest.empty() || rest.front() == L'@') {
                    return true;
                }
                std::wstring_view cpl_token;
                if (rest.front() == L'"') {
                    rest.remove_prefix(1);
                    const size_t end_q = rest.find(L'"');
                    cpl_token = (end_q == std::wstring_view::npos) ? rest : rest.substr(0, end_q);
                } else {
                    const size_t end_delim = rest.find_first_of(L", ");
                    cpl_token =
                        (end_delim == std::wstring_view::npos) ? rest : rest.substr(0, end_delim);
                }
                return cpl_token.empty() ||
                       ExistsInSystemDirs(cpl_token, sys_dir, win_dir, L".cpl");
            }

            std::wstring_view dll_token;
            if (args_view.front() == L'"') {
                args_view.remove_prefix(1);
                const size_t end_q = args_view.find(L'"');
                dll_token =
                    (end_q == std::wstring_view::npos) ? args_view : args_view.substr(0, end_q);
            } else {
                const size_t end_delim = args_view.find_first_of(L", ");
                dll_token = (end_delim == std::wstring_view::npos)
                    ? args_view
                    : args_view.substr(0, end_delim);
            }
            return dll_token.empty() || ExistsInSystemDirs(dll_token, sys_dir, win_dir, L".dll");
        }

        return true;
    }
};

} // namespace liteshell::plugins::launcher
