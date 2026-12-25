#include "os/pch.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"

#include <algorithm>
#include <array>
#include <cwctype>
#include <shared_mutex>
#include <shlwapi.h>
#include <unordered_map>
#include <unordered_set>

namespace liteshell::shell_view {

namespace {

constexpr DWORD kSfgaoNonEnumerated = 0x00100000u;
constexpr DWORD kSfgaoFolder        = 0x20000000u;

constexpr std::wstring_view kClsidShellFsFolder   = L"{0E5AAE11-A475-4C5B-AB00-C66DE400274E}";
constexpr std::wstring_view kClsidFolderShortcut  = L"{0AFACED1-E828-11D1-9187-B532F1E9575D}";

// Built-in Windows namespace CLSIDs that are either already represented by LiteShell's
// native roots or belong to legacy system namespaces, never third-party virtual drives.
constexpr std::array<std::wstring_view, 10> kBuiltinSystemClsids = {
    L"{645FF040-5081-101B-9F08-00AA002F954E}", // Recycle Bin
    L"{21EC2020-3AEA-1069-A2DD-08002B30309D}", // All Control Panel Items
    L"{26EE0668-A00A-44D7-9371-BEB064C98683}", // Control Panel
    L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}", // Control Panel (Category)
    L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}", // Network
    L"{B2B4A4D1-2754-4140-A2EB-9A76D9D7CDC6}", // Linux (WSL)
    L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}", // This PC
    L"{59031A47-3F72-44A7-89C5-5595FE6B30EE}", // User's Files
    L"{F874310E-B6B7-47DC-BC84-B9E6B38F5903}", // Home / Quick Access
    L"{E88865EA-0E1C-4E20-9AA6-EDCD0212C87C}", // Gallery
};

struct PendingNamespaceRefreshCallback {
    core::EventBus* event_bus = nullptr;
    std::function<void()> callback;
    bool publish_event_on_change = true;
};

struct GlobalThisPcNamespaceCache {
    std::shared_mutex mutex;
    std::vector<ThisPcNamespaceEntry> entries;
    bool populated = false;
    bool refresh_in_flight = false;
    bool refresh_dirty = false;
    std::vector<PendingNamespaceRefreshCallback> pending_callbacks;
};

GlobalThisPcNamespaceCache& GetGlobalNamespaceCache() {
    static GlobalThisPcNamespaceCache s_cache;
    return s_cache;
}

[[nodiscard]] bool EqualsIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               text.data(),
               static_cast<int>(prefix.size()),
               prefix.data(),
               static_cast<int>(prefix.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool EndsWithIgnoreCaseW(std::wstring_view text, std::wstring_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               text.data() + (text.size() - suffix.size()),
               static_cast<int>(suffix.size()),
               suffix.data(),
               static_cast<int>(suffix.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] std::wstring TrimWhitespaceW(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && (sv[start] == L' ' || sv[start] == L'\t' ||
                                 sv[start] == L'\r' || sv[start] == L'\n')) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && (sv[end - 1] == L' ' || sv[end - 1] == L'\t' ||
                           sv[end - 1] == L'\r' || sv[end - 1] == L'\n')) {
        --end;
    }
    return std::wstring(sv.substr(start, end - start));
}

[[nodiscard]] bool IsBuiltinSystemClsid(std::wstring_view canonical_clsid) noexcept {
    for (const auto& builtin : kBuiltinSystemClsids) {
        if (canonical_clsid == builtin) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring ExtractFileNameW(std::wstring_view path) {
    const size_t sep = path.find_last_of(L"\\/");
    return std::wstring((sep == std::wstring_view::npos) ? path : path.substr(sep + 1));
}

[[nodiscard]] bool IsSystemShellDllPath(std::wstring_view dll_path) {
    const std::wstring name = ExtractFileNameW(TrimWhitespaceW(dll_path));
    return EqualsIgnoreCaseW(name, L"shell32.dll") ||
           EqualsIgnoreCaseW(name, L"windows.storage.dll");
}

[[nodiscard]] bool ReadRegStringValue(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    std::wstring& out_val,
    bool expand_env = true) {
    out_val.clear();
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ, &hkey) != ERROR_SUCCESS || hkey == nullptr) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    LSTATUS st = ::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) ||
        cb < sizeof(wchar_t) || cb > 32768u) {
        ::RegCloseKey(hkey);
        return false;
    }
    std::wstring raw((cb + sizeof(wchar_t) - 1) / sizeof(wchar_t), L'\0');
    st = ::RegQueryValueExW(
        hkey,
        value_name,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(raw.data()),
        &cb);
    ::RegCloseKey(hkey);
    if (st != ERROR_SUCCESS) {
        return false;
    }
    raw.resize(cb / sizeof(wchar_t));
    while (!raw.empty() && raw.back() == L'\0') {
        raw.pop_back();
    }
    if (expand_env && (type == REG_EXPAND_SZ || raw.find(L'%') != std::wstring::npos)) {
        out_val = os::ProcessLauncher::ExpandEnvStrings(raw);
    } else {
        out_val = std::move(raw);
    }
    return !out_val.empty();
}

[[nodiscard]] bool ReadRegDwordValue(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD& out_val,
    bool allow_reg_binary_4 = false) {
    out_val = 0;
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ, &hkey) != ERROR_SUCCESS || hkey == nullptr) {
        return false;
    }
    DWORD type = 0;
    DWORD val = 0;
    DWORD cb = sizeof(val);
    const LSTATUS st = ::RegQueryValueExW(
        hkey,
        value_name,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(&val),
        &cb);
    ::RegCloseKey(hkey);
    const bool valid_type = (type == REG_DWORD) || (allow_reg_binary_4 && type == REG_BINARY);
    if (st != ERROR_SUCCESS || !valid_type || cb != sizeof(DWORD)) {
        return false;
    }
    out_val = val;
    return true;
}

[[nodiscard]] bool ReadClsidStringValue(
    std::wstring_view clsid,
    std::wstring_view rel_subkey,
    const wchar_t* value_name,
    std::wstring& out_val,
    bool expand_env = true) {
    std::wstring hkcu_path = L"Software\\Classes\\CLSID\\";
    hkcu_path.append(clsid);
    if (!rel_subkey.empty()) {
        hkcu_path.push_back(L'\\');
        hkcu_path.append(rel_subkey);
    }
    if (ReadRegStringValue(HKEY_CURRENT_USER, hkcu_path.c_str(), value_name, out_val, expand_env)) {
        return true;
    }

    std::wstring hklm_path = L"SOFTWARE\\Classes\\CLSID\\";
    hklm_path.append(clsid);
    if (!rel_subkey.empty()) {
        hklm_path.push_back(L'\\');
        hklm_path.append(rel_subkey);
    }
    return ReadRegStringValue(HKEY_LOCAL_MACHINE, hklm_path.c_str(), value_name, out_val, expand_env);
}

[[nodiscard]] bool ReadClsidDwordValue(
    std::wstring_view clsid,
    std::wstring_view rel_subkey,
    const wchar_t* value_name,
    DWORD& out_val,
    bool allow_reg_binary_4 = false) {
    std::wstring hkcu_path = L"Software\\Classes\\CLSID\\";
    hkcu_path.append(clsid);
    if (!rel_subkey.empty()) {
        hkcu_path.push_back(L'\\');
        hkcu_path.append(rel_subkey);
    }
    if (ReadRegDwordValue(
            HKEY_CURRENT_USER, hkcu_path.c_str(), value_name, out_val, allow_reg_binary_4)) {
        return true;
    }

    std::wstring hklm_path = L"SOFTWARE\\Classes\\CLSID\\";
    hklm_path.append(clsid);
    if (!rel_subkey.empty()) {
        hklm_path.push_back(L'\\');
        hklm_path.append(rel_subkey);
    }
    return ReadRegDwordValue(
        HKEY_LOCAL_MACHINE, hklm_path.c_str(), value_name, out_val, allow_reg_binary_4);
}

[[nodiscard]] std::wstring ResolveIndirectResourceString(std::wstring_view raw) {
    std::wstring trimmed = TrimWhitespaceW(raw);
    if (trimmed.empty()) {
        return {};
    }
    if (trimmed.front() == L'@') {
        wchar_t resolved[512]{};
        if (SUCCEEDED(::SHLoadIndirectString(
                trimmed.c_str(),
                resolved,
                static_cast<UINT>(std::size(resolved)),
                nullptr))) {
            std::wstring out = TrimWhitespaceW(resolved);
            if (!out.empty()) {
                return out;
            }
        }
        return {};
    }
    return trimmed;
}

[[nodiscard]] bool IsHiddenByMyComputerPolicies(std::wstring_view clsid) {
    const std::wstring clsid_str(clsid);

    DWORD hide_val = 0;
    if (ReadRegDwordValue(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideMyComputerIcons",
            clsid_str.c_str(),
            hide_val)) {
        if (hide_val != 0) {
            return true;
        }
    } else if (ReadRegDwordValue(
                   HKEY_LOCAL_MACHINE,
                   L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideMyComputerIcons",
                   clsid_str.c_str(),
                   hide_val)) {
        if (hide_val != 0) {
            return true;
        }
    }

    DWORD non_enum = 0;
    if (ReadRegDwordValue(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\NonEnum",
            clsid_str.c_str(),
            non_enum) &&
        (non_enum & 1u) != 0) {
        return true;
    }
    if (ReadRegDwordValue(
            HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\NonEnum",
            clsid_str.c_str(),
            non_enum) &&
        (non_enum & 1u) != 0) {
        return true;
    }

    return false;
}

[[nodiscard]] bool IsExistingRegularFile(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] bool IsExistingDirectory(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

[[nodiscard]] std::wstring NormalizeFolderPath(std::wstring_view raw_path) {
    std::wstring path = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    path = TrimWhitespaceW(path);
    while (!path.empty() && path.front() == L'"') {
        path.erase(path.begin());
    }
    while (!path.empty() && path.back() == L'"') {
        path.pop_back();
    }
    path = TrimWhitespaceW(path);
    for (wchar_t& ch : path) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    if (path.size() == 2 && path[1] == L':') {
        path.push_back(L'\\');
    }
    return path;
}

[[nodiscard]] bool IsAlreadyMountedDriveRoot(std::wstring_view normalized_path, DWORD logical_drives) noexcept {
    if (normalized_path.size() != 3 || normalized_path[1] != L':' || normalized_path[2] != L'\\') {
        return false;
    }
    const wchar_t upper = static_cast<wchar_t>(std::towupper(normalized_path[0]));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    return (logical_drives & (1u << (upper - L'A'))) != 0;
}

[[nodiscard]] bool IsShellPlaceholderToken(std::wstring_view token) noexcept {
    std::wstring_view unquoted = token;
    if (unquoted.size() >= 2 && unquoted.front() == L'"' && unquoted.back() == L'"') {
        unquoted = unquoted.substr(1, unquoted.size() - 2);
    }
    return EqualsIgnoreCaseW(unquoted, L"%1") ||
           EqualsIgnoreCaseW(unquoted, L"%L") ||
           EqualsIgnoreCaseW(unquoted, L"%V") ||
           EqualsIgnoreCaseW(unquoted, L"%*") ||
           EqualsIgnoreCaseW(unquoted, L"%I") ||
           EqualsIgnoreCaseW(unquoted, L"%W");
}

[[nodiscard]] std::wstring StripShellPlaceholdersFromArgs(std::wstring_view raw_args) {
    std::wstring out;
    size_t i = 0;
    while (i < raw_args.size()) {
        while (i < raw_args.size() && (raw_args[i] == L' ' || raw_args[i] == L'\t')) {
            ++i;
        }
        if (i >= raw_args.size()) {
            break;
        }
        const size_t token_start = i;
        bool in_quotes = false;
        while (i < raw_args.size()) {
            if (raw_args[i] == L'"') {
                in_quotes = !in_quotes;
                ++i;
                continue;
            }
            if (!in_quotes && (raw_args[i] == L' ' || raw_args[i] == L'\t')) {
                break;
            }
            ++i;
        }
        const std::wstring_view token = raw_args.substr(token_start, i - token_start);
        if (IsShellPlaceholderToken(token)) {
            continue;
        }
        if (!out.empty()) {
            out.push_back(L' ');
        }
        out.append(token);
    }
    return out;
}

[[nodiscard]] bool ParseNonExplorerCommand(
    std::wstring_view raw_cmd,
    std::wstring& out_exe_path,
    std::wstring& out_arguments) {
    out_exe_path.clear();
    out_arguments.clear();

    const std::wstring expanded = TrimWhitespaceW(os::ProcessLauncher::ExpandEnvStrings(raw_cmd));
    if (expanded.empty()) {
        return false;
    }

    std::wstring candidate_exe;
    std::wstring rest_args;

    if (expanded.front() == L'"') {
        const size_t close_quote = expanded.find(L'"', 1);
        if (close_quote == std::wstring::npos || close_quote <= 1) {
            return false;
        }
        candidate_exe = TrimWhitespaceW(expanded.substr(1, close_quote - 1));
        rest_args = expanded.substr(close_quote + 1);
    } else {
        if (IsExistingRegularFile(expanded)) {
            candidate_exe = expanded;
        } else {
            // Unquoted command line (e.g. "C:\Users\...\BaiduNetdisk.exe -diskopen" or
            // "C:\Program Files\App\tool.exe -arg"): probe whitespace-delimited prefixes,
            // preferring executable extensions first.
            std::vector<size_t> split_positions;
            for (size_t i = 0; i < expanded.size(); ++i) {
                if (expanded[i] == L' ' || expanded[i] == L'\t') {
                    split_positions.push_back(i);
                }
            }
            auto try_prefix = [&](size_t split_pos, bool require_exe_ext) -> bool {
                std::wstring prefix = TrimWhitespaceW(expanded.substr(0, split_pos));
                if (prefix.empty()) {
                    return false;
                }
                if (require_exe_ext &&
                    !EndsWithIgnoreCaseW(prefix, L".exe") &&
                    !EndsWithIgnoreCaseW(prefix, L".com") &&
                    !EndsWithIgnoreCaseW(prefix, L".bat") &&
                    !EndsWithIgnoreCaseW(prefix, L".cmd")) {
                    return false;
                }
                if (!IsExistingRegularFile(prefix)) {
                    return false;
                }
                candidate_exe = std::move(prefix);
                rest_args = expanded.substr(split_pos);
                return true;
            };

            bool matched = false;
            for (size_t pos : split_positions) {
                if (try_prefix(pos, true)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                for (size_t pos : split_positions) {
                    if (try_prefix(pos, false)) {
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                return false;
            }
        }
    }

    if (!IsExistingRegularFile(candidate_exe)) {
        return false;
    }

    // Strictly reject explorer.exe commands (never launch native Windows Explorer).
    const std::wstring exe_name = ExtractFileNameW(candidate_exe);
    if (EqualsIgnoreCaseW(exe_name, L"explorer.exe")) {
        return false;
    }

    out_exe_path = std::move(candidate_exe);
    out_arguments = StripShellPlaceholdersFromArgs(rest_args);
    return true;
}

[[nodiscard]] bool ReadOpenCommandForClsid(
    std::wstring_view clsid,
    std::wstring& out_exe_path,
    std::wstring& out_arguments) {
    std::wstring raw_cmd;
    if (ReadClsidStringValue(clsid, L"Shell\\Open\\Command", nullptr, raw_cmd, false)) {
        if (ParseNonExplorerCommand(raw_cmd, out_exe_path, out_arguments)) {
            return true;
        }
    }

    std::wstring default_verb;
    if (ReadClsidStringValue(clsid, L"Shell", nullptr, default_verb, false)) {
        default_verb = TrimWhitespaceW(default_verb);
        const bool is_safe_verb = !default_verb.empty() &&
                                  !EqualsIgnoreCaseW(default_verb, L"open") &&
                                  default_verb.find_first_of(L"\\/") == std::wstring::npos;
        if (is_safe_verb) {
            std::wstring subkey = L"Shell\\";
            subkey.append(default_verb);
            subkey.append(L"\\Command");
            if (ReadClsidStringValue(clsid, subkey, nullptr, raw_cmd, false)) {
                if (ParseNonExplorerCommand(raw_cmd, out_exe_path, out_arguments)) {
                    return true;
                }
            }
        }
    }

    return false;
}

void CollectNamespaceSubkeysFromRoot(
    HKEY root,
    const wchar_t* subkey_path,
    std::unordered_map<std::wstring, std::wstring>& out_clsid_to_ns_name) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey_path, 0, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE, &hkey) !=
            ERROR_SUCCESS ||
        hkey == nullptr) {
        return;
    }
    for (DWORD idx = 0;; ++idx) {
        wchar_t name_buf[260]{};
        DWORD name_len = static_cast<DWORD>(std::size(name_buf));
        const LSTATUS rc = ::RegEnumKeyExW(
            hkey, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_MORE_DATA) {
            continue;
        }
        if (rc != ERROR_SUCCESS) {
            break;
        }
        std::wstring canonical = ThisPcNamespaceManager::CanonicalizeClsid(
            std::wstring_view(name_buf, name_len));
        if (canonical.empty()) {
            continue;
        }

        std::wstring ns_default_name;
        std::wstring full_sub = subkey_path;
        full_sub.push_back(L'\\');
        full_sub.append(name_buf, name_len);
        (void)ReadRegStringValue(root, full_sub.c_str(), nullptr, ns_default_name, false);

        // First-writer-wins (HKCU is scanned before HKLM so HKCU overrides HKLM).
        if (out_clsid_to_ns_name.find(canonical) == out_clsid_to_ns_name.end()) {
            out_clsid_to_ns_name.emplace(std::move(canonical), std::move(ns_default_name));
        } else if (out_clsid_to_ns_name[canonical].empty() && !ns_default_name.empty()) {
            out_clsid_to_ns_name[canonical] = std::move(ns_default_name);
        }
    }
    ::RegCloseKey(hkey);
}

void ComputeChangedClsids(
    const std::vector<ThisPcNamespaceEntry>& old_entries,
    const std::vector<ThisPcNamespaceEntry>& new_entries,
    std::vector<std::wstring>& out_changed_clsids) {
    std::unordered_map<std::wstring, const ThisPcNamespaceEntry*> old_map;
    old_map.reserve(old_entries.size());
    for (const auto& e : old_entries) {
        old_map.emplace(e.clsid, &e);
    }

    std::unordered_set<std::wstring> new_seen;
    new_seen.reserve(new_entries.size());
    for (const auto& e : new_entries) {
        new_seen.insert(e.clsid);
        const auto it = old_map.find(e.clsid);
        if (it == old_map.end() || *(it->second) != e) {
            out_changed_clsids.push_back(e.clsid);
        }
    }
    for (const auto& e : old_entries) {
        if (new_seen.find(e.clsid) == new_seen.end()) {
            out_changed_clsids.push_back(e.clsid);
        }
    }
}

} // namespace

std::wstring ThisPcNamespaceManager::CanonicalizeClsid(std::wstring_view raw_clsid) {
    const std::wstring trimmed = TrimWhitespaceW(raw_clsid);
    // Expected: "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" (38 chars)
    if (trimmed.size() != 38 || trimmed.front() != L'{' || trimmed.back() != L'}') {
        return {};
    }
    std::wstring out;
    out.resize(38);
    for (size_t i = 0; i < 38; ++i) {
        const wchar_t ch = trimmed[i];
        if (i == 0 || i == 37) {
            out[i] = ch;
        } else if (i == 9 || i == 14 || i == 19 || i == 24) {
            if (ch != L'-') {
                return {};
            }
            out[i] = L'-';
        } else {
            if (!std::iswxdigit(ch)) {
                return {};
            }
            out[i] = static_cast<wchar_t>(std::towupper(ch));
        }
    }
    return out;
}

std::wstring ThisPcNamespaceManager::BuildIconRequestPath(std::wstring_view clsid) {
    const std::wstring canonical = CanonicalizeClsid(clsid);
    if (canonical.empty()) {
        return {};
    }
    std::wstring out;
    out.reserve(kIconRequestPrefix.size() + canonical.size());
    out.append(kIconRequestPrefix);
    out.append(canonical);
    return out;
}

bool ThisPcNamespaceManager::TryParseIconRequestPath(
    std::wstring_view path,
    std::wstring& out_clsid) {
    out_clsid.clear();
    if (!StartsWithIgnoreCaseW(path, kIconRequestPrefix)) {
        return false;
    }
    std::wstring canonical = CanonicalizeClsid(path.substr(kIconRequestPrefix.size()));
    if (canonical.empty()) {
        return false;
    }
    out_clsid = std::move(canonical);
    return true;
}

std::vector<ThisPcNamespaceEntry> ThisPcNamespaceManager::EnumerateEntries() {
    std::unordered_map<std::wstring, std::wstring> clsid_to_ns_name;
    CollectNamespaceSubkeysFromRoot(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer\\NameSpace",
        clsid_to_ns_name);
    CollectNamespaceSubkeysFromRoot(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer\\NameSpace",
        clsid_to_ns_name);

    if (clsid_to_ns_name.empty()) {
        return {};
    }

    const DWORD logical_drives = ::GetLogicalDrives();
    std::vector<ThisPcNamespaceEntry> results;
    results.reserve(clsid_to_ns_name.size());

    for (const auto& [clsid, ns_default_name] : clsid_to_ns_name) {
        if (IsBuiltinSystemClsid(clsid)) {
            continue;
        }
        if (IsHiddenByMyComputerPolicies(clsid)) {
            continue;
        }

        // Skip built-in Windows CLSID_ThisPC*RegFolder entries (e.g. Desktop/Documents/Music/etc.)
        // which bind TargetKnownFolder through shell32.dll / windows.storage.dll.
        std::wstring target_known_folder;
        std::wstring inproc_server;
        const bool has_target_known_folder = ReadClsidStringValue(
            clsid, L"Instance\\InitPropertyBag", L"TargetKnownFolder", target_known_folder, false);
        const bool has_inproc_server = ReadClsidStringValue(
            clsid, L"InProcServer32", nullptr, inproc_server, true);
        if (has_target_known_folder && has_inproc_server && IsSystemShellDllPath(inproc_server)) {
            continue;
        }

        DWORD sf_attrs = 0;
        const bool has_sf_attrs =
            ReadClsidDwordValue(clsid, L"ShellFolder", L"Attributes", sf_attrs, true);
        if (has_sf_attrs && (sf_attrs & kSfgaoNonEnumerated) != 0) {
            continue;
        }

        // Classify entry safely without ever loading third-party COM IShellFolder DLLs.
        const bool has_folder_flag = has_sf_attrs && ((sf_attrs & kSfgaoFolder) != 0);

        std::wstring instance_clsid_raw;
        std::wstring instance_clsid;
        if (ReadClsidStringValue(clsid, L"Instance", L"CLSID", instance_clsid_raw, false)) {
            instance_clsid = CanonicalizeClsid(instance_clsid_raw);
        }
        const bool is_standard_fs_instance =
            (instance_clsid == kClsidShellFsFolder || instance_clsid == kClsidFolderShortcut);

        std::wstring target_folder_raw;
        std::wstring target_folder;
        if (is_standard_fs_instance) {
            if (!ReadClsidStringValue(
                    clsid, L"Instance\\InitPropertyBag", L"TargetFolderPath", target_folder_raw, true)) {
                (void)ReadClsidStringValue(
                    clsid, L"Instance\\InitPropertyBag", L"Target", target_folder_raw, true);
            }
            if (!target_folder_raw.empty()) {
                std::wstring norm = NormalizeFolderPath(target_folder_raw);
                if (!norm.empty() &&
                    !IsAlreadyMountedDriveRoot(norm, logical_drives) &&
                    IsExistingDirectory(norm)) {
                    target_folder = std::move(norm);
                }
            }
        }
        const bool has_valid_target_folder = !target_folder.empty();

        std::wstring open_exe_path;
        std::wstring open_arguments;
        const bool has_non_explorer_open_cmd =
            ReadOpenCommandForClsid(clsid, open_exe_path, open_arguments);

        ThisPcNamespaceKind kind = ThisPcNamespaceKind::CommandLaunch;
        if (has_non_explorer_open_cmd) {
            kind = ThisPcNamespaceKind::CommandLaunch;
        } else if (has_folder_flag && is_standard_fs_instance && has_valid_target_folder) {
            kind = ThisPcNamespaceKind::FolderBacked;
        } else {
            // Pure third-party COM IShellFolder NSE without standard FS target or launch command:
            // deliberately skipped.
            continue;
        }

        // Resolve display name: LocalizedString -> CLSID (Default) -> NameSpace (Default)
        std::wstring display_name;
        std::wstring raw_localized;
        if (ReadClsidStringValue(clsid, L"", L"LocalizedString", raw_localized, true)) {
            display_name = ResolveIndirectResourceString(raw_localized);
        }
        if (display_name.empty()) {
            std::wstring raw_default;
            if (ReadClsidStringValue(clsid, L"", nullptr, raw_default, false)) {
                display_name = ResolveIndirectResourceString(raw_default);
            }
        }
        if (display_name.empty()) {
            display_name = ResolveIndirectResourceString(ns_default_name);
        }
        if (display_name.empty()) {
            continue;
        }

        // Resolve subtitle: InfoTip -> System.ItemAuthors -> target_folder (FolderBacked only)
        std::wstring subtitle_text;
        std::wstring raw_infotip;
        if (ReadClsidStringValue(clsid, L"", L"InfoTip", raw_infotip, true)) {
            std::wstring resolved = ResolveIndirectResourceString(raw_infotip);
            if (!resolved.empty() && !StartsWithIgnoreCaseW(resolved, L"prop:")) {
                subtitle_text = std::move(resolved);
            }
        }
        if (subtitle_text.empty()) {
            std::wstring raw_authors;
            if (ReadClsidStringValue(clsid, L"", L"System.ItemAuthors", raw_authors, true)) {
                std::wstring resolved = ResolveIndirectResourceString(raw_authors);
                if (!resolved.empty() && !StartsWithIgnoreCaseW(resolved, L"prop:")) {
                    subtitle_text = std::move(resolved);
                }
            }
        }
        if (subtitle_text.empty() && kind == ThisPcNamespaceKind::FolderBacked) {
            subtitle_text = target_folder;
        }

        // Resolve DefaultIcon resource string (kept raw for CloudSyncRootManager::ParseIconResourceLocation).
        std::wstring icon_resource;
        (void)ReadClsidStringValue(clsid, L"DefaultIcon", nullptr, icon_resource, true);

        DWORD sort_order = 0xFFFFFFFFu;
        (void)ReadClsidDwordValue(clsid, L"ShellFolder", L"SortOrderIndex", sort_order);

        ThisPcNamespaceEntry entry{};
        entry.clsid = clsid;
        entry.kind = kind;
        entry.display_name = std::move(display_name);
        entry.subtitle_text = std::move(subtitle_text);
        entry.icon_resource = std::move(icon_resource);
        if (kind == ThisPcNamespaceKind::FolderBacked) {
            entry.target_folder_path = std::move(target_folder);
        } else {
            entry.open_exe_path = std::move(open_exe_path);
            entry.open_arguments = std::move(open_arguments);
        }
        entry.sort_order = sort_order;
        results.push_back(std::move(entry));
    }

    std::sort(
        results.begin(),
        results.end(),
        [](const ThisPcNamespaceEntry& a, const ThisPcNamespaceEntry& b) {
            if (a.sort_order != b.sort_order) {
                return a.sort_order < b.sort_order;
            }
            const int cmp = ::StrCmpLogicalW(a.display_name.c_str(), b.display_name.c_str());
            if (cmp != 0) {
                return cmp < 0;
            }
            return a.clsid < b.clsid;
        });

    return results;
}

std::vector<ThisPcNamespaceEntry> ThisPcNamespaceManager::GetCachedEntries() {
    auto& cache = GetGlobalNamespaceCache();
    std::shared_lock lock(cache.mutex);
    return cache.entries;
}

std::optional<ThisPcNamespaceEntry> ThisPcNamespaceManager::FindCachedByClsid(
    std::wstring_view clsid) {
    const std::wstring canonical = CanonicalizeClsid(clsid);
    if (canonical.empty()) {
        return std::nullopt;
    }
    auto& cache = GetGlobalNamespaceCache();
    std::shared_lock lock(cache.mutex);
    for (const auto& entry : cache.entries) {
        if (entry.clsid == canonical) {
            return entry;
        }
    }
    return std::nullopt;
}

bool ThisPcNamespaceManager::RefreshSyncAndDetectChanges(
    std::vector<std::wstring>* out_changed_clsids) {
    std::vector<ThisPcNamespaceEntry> fresh = EnumerateEntries();
    bool changed = false;
    std::vector<std::wstring> changed_clsids;
    {
        auto& cache = GetGlobalNamespaceCache();
        std::unique_lock lock(cache.mutex);
        changed = !cache.populated || (cache.entries != fresh);
        if (changed) {
            ComputeChangedClsids(cache.entries, fresh, changed_clsids);
            cache.entries = std::move(fresh);
            cache.populated = true;
        }
    }
    if (out_changed_clsids != nullptr) {
        *out_changed_clsids = std::move(changed_clsids);
    }
    return changed;
}

void ThisPcNamespaceManager::RefreshAsync(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    std::function<void()> on_updated,
    bool publish_event_on_change) {
    if (thread_pool == nullptr || !thread_pool->IsRunning()) {
        return;
    }

    auto& cache = GetGlobalNamespaceCache();
    {
        std::unique_lock lock(cache.mutex);
        if (on_updated || (publish_event_on_change && event_bus != nullptr)) {
            cache.pending_callbacks.push_back(PendingNamespaceRefreshCallback{
                event_bus,
                std::move(on_updated),
                publish_event_on_change});
        }
        if (cache.refresh_in_flight) {
            cache.refresh_dirty = true;
            return;
        }
        cache.refresh_in_flight = true;
        cache.refresh_dirty = false;
    }

    thread_pool->SubmitMta([thread_pool]() {
        bool any_changed = false;
        std::vector<std::wstring> accumulated_changed_clsids;
        std::unordered_set<std::wstring> seen_changed;

        for (;;) {
            std::vector<ThisPcNamespaceEntry> fresh = EnumerateEntries();
            std::vector<PendingNamespaceRefreshCallback> callbacks;
            bool run_again = false;
            {
                auto& c = GetGlobalNamespaceCache();
                std::unique_lock lock(c.mutex);
                const bool changed = !c.populated || (c.entries != fresh);
                if (changed) {
                    std::vector<std::wstring> step_changed;
                    ComputeChangedClsids(c.entries, fresh, step_changed);
                    for (auto& id : step_changed) {
                        if (seen_changed.insert(id).second) {
                            accumulated_changed_clsids.push_back(std::move(id));
                        }
                    }
                    c.entries = std::move(fresh);
                    c.populated = true;
                    any_changed = true;
                }
                if (c.refresh_dirty) {
                    c.refresh_dirty = false;
                    run_again = true;
                } else {
                    c.refresh_in_flight = false;
                    callbacks.swap(c.pending_callbacks);
                }
            }
            if (run_again) {
                continue;
            }

            if (any_changed) {
                std::unordered_set<core::EventBus*> published_buses;
                for (auto& item : callbacks) {
                    if (item.publish_event_on_change && item.event_bus != nullptr &&
                        published_buses.insert(item.event_bus).second) {
                        auto changed_copy = accumulated_changed_clsids;
                        core::EventBus* bus = item.event_bus;
                        bus->PostCallbackToMainThread(
                            [bus, clsids = std::move(changed_copy)]() mutable {
                                bus->Publish(
                                    events::ShellThisPcNamespaceChangedEvent{std::move(clsids)});
                            });
                    }
                }
            }

            for (auto& item : callbacks) {
                if (!item.callback) {
                    continue;
                }
                if (item.event_bus != nullptr) {
                    item.event_bus->PostCallbackToMainThread(std::move(item.callback));
                } else {
                    item.callback();
                }
            }
            (void)thread_pool;
            break;
        }
    });
}

void ThisPcNamespaceManager::LaunchCommandEntryAsync(const ThisPcNamespaceEntry& entry) {
    if (entry.kind != ThisPcNamespaceKind::CommandLaunch || entry.open_exe_path.empty()) {
        return;
    }
    LaunchCommandAsync(entry.open_exe_path, entry.open_arguments);
}

void ThisPcNamespaceManager::LaunchCommandAsync(
    std::wstring open_exe_path,
    std::wstring open_arguments) {
    if (open_exe_path.empty()) {
        return;
    }
    os::LaunchRequest req{};
    req.target = std::move(open_exe_path);
    req.arguments = std::move(open_arguments);
    req.kind = os::LaunchTargetKind::Win32App;
    req.show_cmd = SW_SHOWNORMAL;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

} // namespace liteshell::shell_view
